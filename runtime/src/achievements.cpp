// RetroAchievements through rcheevos' rc_client (third_party/rcheevos, MIT), softcore only: save states, cheats and the
// port's options stay usable, and nothing is reported as hardcore.
//
// The game's memory as RetroAchievements sees a Wii (rcheevos consoleinfo.c): 0x00000000-0x017FFFFF are MEM1 and
// 0x10000000-0x13FFFFFF MEM2, big-endian bytes as stored: here at guest 0x80000000 and 0x90000000, as on the console and in
// Dolphin, whose sets these are. game.rel sits where it does there too (otherm_rel_pin.cpp). Checked in the Brug Mass
// fight against the set's public memory notes: region, energy, missiles, area, the boss's health and the fight's flags.
//
// Which game it is: RetroAchievements' hash of a Wii disc covers its first 32 MB as encrypted on the disc, which this port
// never sees (it carries no console key and keeps the files Setup extracted). So the hashes of the two USA discs, made once
// from the images themselves, are listed here beside the SHA-256 of each one's game code (main.dol is the same on both and
// checked when the game starts, game_image.cpp; game.rel differs), and the player's own file says which it is. A mod that
// replaces game.rel (Other M Redux) is another game to RetroAchievements: none is loaded then, and Options says why.
//
// Threads: everything rc_client does runs on the game's thread: the retrace (vi.cpp) hands it the server's replies and calls
// rc_client_do_frame, Options (settings_overlay.cpp) logs in and lists. HTTP requests run on worker threads (http.cpp),
// badges are decoded there (libpng) and become ImGui textures on the game's thread.
#include "achievements.h"
#include "achievements_internal.h"

#include "dolphin_import.h"
#include "hle_stubs.h"
#include "http.h"
#include "memory.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "updater.h"

#include <aurora/imgui.h>
#include <cryptopp/sha.h>
#include <png.h>
#include <rc_client.h>
#include <rc_consoles.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace Achievements {

void Log(const char* format, ...) {
    char text[1600];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    RT_LOGF(RT_TAG_RUNTIME, "[ra] %s\n", text);
}

bool EnvFlag(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}

namespace {

struct KnownDisc {
    const char* name;
    const char* gameRelSha256;
    const char* hash;  // RetroAchievements' (both are its game 254)
};
constexpr KnownDisc kDiscs[] = {
    {"USA, revision 1", "48c4854b41643d6e1439cfb9e5a4bace7b2b65c4ed5b6445daba279e053c11bc", "fdf13885a6d492e2709cc6e351d3ee0d"},
    {"USA, revision 0", "f3fcbbae4355e4e7431c90483e9819985a4cf307d523cc5289449ccef8e0423c", "7f35eaa0226f5d4538d6242463ed9ed5"},
};

rc_client_t* g_client = nullptr;
std::string g_userAgent;
std::string g_hash;  // the disc's, once known; empty after g_identified: not one RetroAchievements knows
std::atomic<bool> g_identified{false};
bool g_identifying = false;
bool g_loginStarted = false, g_gameStarted = false;
bool g_busy = false;
std::string g_message;
std::vector<Popup> g_popups;
std::optional<std::vector<uint8_t>> g_loadedProgress;  // StateLoaded: for the next Frame

void ShowPopup(const std::string& title, const std::string& text, const std::string& badge = {}) {
    if (!RuntimeConfigFile::AchievementPopups()) return;
    if (g_popups.size() >= 6) g_popups.erase(g_popups.begin());
    g_popups.push_back({title, text, badge, -1.0});
}

// ---- The login: UserData/RetroAchievements.ini, as Dolphin writes its own (a file apart from Config.toml, which players
// attach to bug reports). The password is never kept, only the token the server answers a login with.
struct SavedLogin {
    std::string user, token;
};

std::filesystem::path LoginFile() { return RuntimeConfigFile::ApplicationDataDirectory() / "RetroAchievements.ini"; }

SavedLogin ReadLogin(const std::filesystem::path& path) {
    SavedLogin login;
    std::ifstream in(path, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const auto trim = [](std::string text) {
            const size_t first = text.find_first_not_of(" \t\r");
            if (first == std::string::npos) return std::string();
            return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
        };
        const std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
        if (key == "Username") login.user = value;
        if (key == "ApiToken") login.token = value;
    }
    return login;
}

SavedLogin& Saved() {
    static SavedLogin login = ReadLogin(LoginFile());
    return login;
}

void SaveLogin(const std::string& user, const std::string& token) {
    Saved() = {user, token};
    std::error_code ec;
    std::filesystem::create_directories(LoginFile().parent_path(), ec);
    std::ofstream out(LoginFile(), std::ios::binary | std::ios::trunc);
    out << "[Achievements]\nUsername = " << user << "\nApiToken = " << token << "\n";
    if (!out) Log("the login could not be saved");
}

// ---- Requests: one worker for the API (unlocks, pings, logins: small and in order) and one for images, so a slow badge
// never holds up an unlock.
struct Job {
    std::string url, post, type;
    std::function<void(Http::Response)> done;  // on the worker
};
struct Queue {
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Job> jobs;
    bool started = false;
};
// Never destroyed: their threads run until the process ends.
Queue& ApiQueue() {
    static Queue* queue = new Queue;
    return *queue;
}
Queue& ImageQueue() {
    static Queue* queue = new Queue;
    return *queue;
}
std::mutex g_repliesMutex;
std::vector<std::function<void()>> g_replies;  // run on the game's thread

void Enqueue(Queue& queue, Job job) {
    {
        std::lock_guard lock(queue.mutex);
        queue.jobs.push_back(std::move(job));
        if (!queue.started) {
            queue.started = true;
            std::thread([&queue] {
                for (;;) {
                    Job next;
                    {
                        std::unique_lock wait(queue.mutex);
                        queue.wake.wait(wait, [&queue] { return !queue.jobs.empty(); });
                        next = std::move(queue.jobs.front());
                        queue.jobs.pop_front();
                    }
                    Http::Request request;
                    request.url = next.url;
                    request.post = next.post;
                    request.contentType = next.type;
                    request.userAgent = g_userAgent;
                    next.done(Http::Fetch(request));
                }
            }).detach();
        }
    }
    queue.wake.notify_one();
}

void RC_CCONV ServerCall(const rc_api_request_t* request, rc_client_server_callback_t callback, void* data, rc_client_t*) {
    Job job;
    job.url = request->url;
    job.post = request->post_data != nullptr ? request->post_data : "";
    job.type = request->content_type != nullptr ? request->content_type : "";
    job.done = [callback, data](Http::Response response) {
        auto reply = [callback, data, response = std::move(response)] {
            rc_api_server_response_t answer{};
            answer.body = response.body.data();
            answer.body_length = response.body.size();
            // No answer at all (no network): rc_client tries those again.
            answer.http_status_code = response.ok ? response.status : RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
            callback(&answer, data);
        };
        std::lock_guard lock(g_repliesMutex);
        g_replies.push_back(std::move(reply));
    };
    Enqueue(ApiQueue(), std::move(job));
}

void RunReplies() {
    std::vector<std::function<void()>> replies;
    {
        std::lock_guard lock(g_repliesMutex);
        replies.swap(g_replies);
    }
    for (auto& reply : replies) reply();
}

// ---- Badges
struct Badge {
    enum State { Loading, Decoded, Ready, Failed } state = Loading;
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;
    ImTextureID texture{};
};
std::mutex g_badgesMutex;
std::map<std::string, std::shared_ptr<Badge>> g_badges;

bool DecodePng(const std::string& data, Badge& badge) {
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, data.data(), data.size())) return false;
    if (image.width == 0 || image.height == 0 || image.width > 1024 || image.height > 1024) {
        png_image_free(&image);
        return false;
    }
    image.format = PNG_FORMAT_RGBA;
    badge.rgba.resize(PNG_IMAGE_SIZE(image));
    if (!png_image_finish_read(&image, nullptr, badge.rgba.data(), 0, nullptr)) {
        png_image_free(&image);
        return false;
    }
    badge.width = image.width;
    badge.height = image.height;
    return true;
}

// ---- Which game: the SHA-256 of the game.rel the game is served (the player's, or a mod's in its place)
void Identify() {
    if (g_identifying || g_identified.load(std::memory_order_acquire)) return;
    const std::string path = DVD_HLE_HostPath("/rel/Release/game.rel");
    if (path.empty()) return;  // the game's files are not indexed yet
    g_identifying = true;
    std::thread([path] {
        std::string sha;
        if (std::ifstream in(RuntimeConfigFile::PathFromUtf8(path), std::ios::binary); in) {
            const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), {});
            std::array<uint8_t, CryptoPP::SHA256::DIGESTSIZE> digest{};
            CryptoPP::SHA256().CalculateDigest(digest.data(), bytes.data(), bytes.size());
            char hex[3];
            for (const uint8_t byte : digest) {
                std::snprintf(hex, sizeof hex, "%02x", byte);
                sha += hex;
            }
        }
        for (const KnownDisc& disc : kDiscs) {
            if (sha != disc.gameRelSha256) continue;
            g_hash = disc.hash;
            Log("the game is the %s (RetroAchievements' hash %s)", disc.name, disc.hash);
        }
        if (g_hash.empty()) Log("game.rel is not the disc's (a mod changes it): no achievements");
        g_identified.store(true, std::memory_order_release);
    }).detach();
}

// ---- rc_client
uint32_t RC_CCONV ReadMemory(uint32_t address, uint8_t* buffer, uint32_t count, rc_client_t*) {
    constexpr uint32_t kMem1Bytes = 0x01800000u, kMem2At = 0x10000000u, kMem2Bytes = 0x04000000u;
    uint32_t guest = 0, left = 0;
    if (address < kMem1Bytes) {
        guest = 0x80000000u + address;
        left = kMem1Bytes - address;
    } else if (address >= kMem2At && address < kMem2At + kMem2Bytes) {
        guest = 0x90000000u + (address - kMem2At);
        left = kMem2At + kMem2Bytes - address;
    } else {
        return 0;
    }
    count = std::min(count, left);
    if (!Memory::Contains(guest, count)) return 0;
    std::memcpy(buffer, Memory::GetPointer(guest, count), count);
    return count;
}

// rcheevos' messages. The log is meant to be attached to bug reports as it is, so it names no account: "Attempting to log
// in <user> (with password|token)", "<name> logged in successfully" and "Logging <name> out" lose the name.
void RC_CCONV LogMessage(const char* message, const rc_client_t*) {
    const std::string text = message;
    const auto startsWith = [&text](const char* head) { return text.rfind(head, 0) == 0; };
    const auto endsWith = [&text](const std::string& tail) {
        return text.size() >= tail.size() && text.compare(text.size() - tail.size(), tail.size(), tail) == 0;
    };
    if (startsWith("Attempting to log in ")) {
        const size_t with = text.find(" (with ");
        Log("Attempting to log in%s", with != std::string::npos ? text.c_str() + with : "");
    } else if (endsWith(" logged in successfully")) {
        Log("logged in successfully");
    } else if (startsWith("Logging ") && endsWith(" out")) {
        Log("Logging out");
    } else {
        Log("%s", message);
    }
}

std::string BadgeUrl(const rc_client_achievement_t* achievement) {
    if (achievement->badge_url != nullptr) return achievement->badge_url;
    char url[256];
    return rc_client_achievement_get_image_url(achievement, RC_CLIENT_ACHIEVEMENT_STATE_UNLOCKED, url, sizeof url) == RC_OK ? url : "";
}

void RC_CCONV OnEvent(const rc_client_event_t* event, rc_client_t* client) {
    switch (event->type) {
    case RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED: {
        const rc_client_achievement_t* achievement = event->achievement;
        Log("achievement unlocked: %s (%u points)", achievement->title, achievement->points);
        ShowPopup("ACHIEVEMENT UNLOCKED  -  " + std::to_string(achievement->points) + " POINTS",
                  std::string(achievement->title) + "\n" + achievement->description, BadgeUrl(achievement));
        break;
    }
    case RC_CLIENT_EVENT_LEADERBOARD_STARTED: ShowPopup("LEADERBOARD ATTEMPT STARTED", event->leaderboard->title); break;
    case RC_CLIENT_EVENT_LEADERBOARD_FAILED: ShowPopup("LEADERBOARD ATTEMPT FAILED", event->leaderboard->title); break;
    case RC_CLIENT_EVENT_LEADERBOARD_SUBMITTED:
        ShowPopup("LEADERBOARD SUBMITTED", std::string(event->leaderboard->title) + ": " + event->leaderboard->tracker_value);
        break;
    case RC_CLIENT_EVENT_GAME_COMPLETED: {
        const rc_client_game_t* game = rc_client_get_game_info(client);
        ShowPopup("SET COMPLETE", std::string("Every achievement of ") + (game != nullptr ? game->title : "the game") + " unlocked.");
        break;
    }
    case RC_CLIENT_EVENT_SERVER_ERROR: Log("server error (%s): %s", event->server_error->api, event->server_error->error_message); break;
    case RC_CLIENT_EVENT_DISCONNECTED: ShowPopup("RETROACHIEVEMENTS", "No connection to the server: unlocks are kept and sent later."); break;
    case RC_CLIENT_EVENT_RECONNECTED: ShowPopup("RETROACHIEVEMENTS", "Connected again: every unlock has been sent."); break;
    default: break;
    }
}

void RC_CCONV OnGameLoaded(int result, const char* error, rc_client_t* client, void*) {
    g_busy = false;
    if (result != RC_OK) {
        g_message = result == RC_NO_GAME_LOADED ? std::string("RetroAchievements does not know this disc.")
                                                : std::string("Couldn't load the achievements: ") + (error != nullptr ? error : "?");
        Log("%s", g_message.c_str());
        return;
    }
    const rc_client_game_t* game = rc_client_get_game_info(client);
    rc_client_user_game_summary_t sum{};
    rc_client_get_user_game_summary(client, &sum);
    char text[160];
    std::snprintf(text, sizeof text, "%u of %u achievements unlocked, %u of %u points.", sum.num_unlocked_achievements,
                  sum.num_core_achievements, sum.points_unlocked, sum.points_core);
    g_message.clear();
    Log("game %u \"%s\": %s", game != nullptr ? game->id : 0, game != nullptr ? game->title : "?", text);
    char icon[256] = {};
    if (game != nullptr) rc_client_game_get_image_url(game, icon, sizeof icon);
    ShowPopup(game != nullptr ? game->title : "RetroAchievements", text, icon);
}

// Once both the login and the game are known.
void StartGame() {
    if (g_gameStarted || !g_identified.load(std::memory_order_acquire) || rc_client_get_user_info(g_client) == nullptr) return;
    g_gameStarted = true;
    if (g_hash.empty()) {
        g_message = "A mod changes the game's code, and RetroAchievements knows only the original game: turn the mod off to earn "
                    "achievements.";
        return;
    }
    g_busy = true;
    rc_client_set_encore_mode_enabled(g_client, RuntimeConfigFile::AchievementEncore());
    rc_client_begin_load_game(g_client, g_hash.c_str(), OnGameLoaded, nullptr);
}

void RC_CCONV OnLogin(int result, const char* error, rc_client_t* client, void*) {
    g_busy = false;
    const rc_client_user_t* user = rc_client_get_user_info(client);
    if (result != RC_OK || user == nullptr) {
        g_message = std::string("Login failed: ") + (error != nullptr ? error : "?");  // rc_client logs it
        WebLoginResult(false, g_message);
        PhoneLoginResult(false, g_message);
        if (result == RC_INVALID_CREDENTIALS || result == RC_EXPIRED_TOKEN) SaveLogin(Saved().user, "");  // log in again
        g_loginStarted = false;
        return;
    }
    if (Saved().user != user->username || Saved().token != user->token) SaveLogin(user->username, user->token);
    g_message.clear();
    Log("logged in (%u softcore points)", user->score_softcore);  // no account name in the log
    ShowPopup("RETROACHIEVEMENTS", std::string("Logged in as ") + user->display_name + " (" + std::to_string(user->score_softcore) + " points).");
    WebLoginResult(true, std::string("Signed in as ") + user->display_name + ". You can close this tab and go back to the game.");
    PhoneLoginResult(true, "");
    StartGame();
}

void EnsureClient() {
    if (g_client != nullptr) return;
    g_client = rc_client_create(ReadMemory, ServerCall);
    rc_client_enable_logging(g_client, RC_CLIENT_LOG_LEVEL_INFO, LogMessage);
    rc_client_set_event_handler(g_client, OnEvent);
    rc_client_set_hardcore_enabled(g_client, 0);  // softcore only
    rc_client_set_unofficial_enabled(g_client, 0);
    // The port under its own name and version: "OtherMRecompiled/1.0.6 (Windows) rcheevos/12.5".
    std::string version = Updater::Current();
    if (!version.empty() && version[0] == 'v') version.erase(0, 1);
    char clause[64] = {};
    rc_client_get_user_agent_clause(g_client, clause, sizeof clause);
#if defined(_WIN32)
    const char* const system = "Windows";
#elif defined(__ANDROID__)
    const char* const system = "Android";
#elif defined(__APPLE__)
    const char* const system = "macOS";
#else
    const char* const system = "Linux";
#endif
    g_userAgent = "OtherMRecompiled/" + (version.empty() ? std::string("1.0") : version) + " (" + system + ") " + clause;
    // OTHERM_TEST_RA_HOST=http://127.0.0.1:<port> (tests): a stand-in server; nothing reaches RetroAchievements.
    if (const char* host = std::getenv("OTHERM_TEST_RA_HOST"); host != nullptr && host[0] != '\0') {
        rc_client_set_host(g_client, host);
        Log("test server %s", host);
    }
}

void StartLogin() {
    if (g_loginStarted || Saved().user.empty() || Saved().token.empty()) return;
    g_loginStarted = true;
    g_busy = true;
    rc_client_begin_login_with_token(g_client, Saved().user.c_str(), Saved().token.c_str(), OnLogin, nullptr);
}

SavedLogin DolphinLogin() {
    for (const DolphinImport::Install& install : DolphinImport::Installs()) {
        if (install.user.empty()) continue;
        const SavedLogin login = ReadLogin(install.user / "Config" / "RetroAchievements.ini");
        if (!login.user.empty() && !login.token.empty()) return login;
    }
    return {};
}

// The set's rich presence (built from the game's memory, like its achievements) in the log when it changes, at most once
// every 10 s: whether the memory the set reads holds what it expects is the first thing to know when nothing unlocks.
void LogRichPresence() {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point last{};
    static std::string shown;
    static int lines = 0;
    const auto now = Clock::now();
    if (lines >= 300 || now - last < std::chrono::seconds(10)) return;
    last = now;
    char text[256];
    if (rc_client_get_rich_presence_message(g_client, text, sizeof text) == 0 || shown == text) return;
    shown = text;
    ++lines;
    Log("rich presence: %s", text);
}

// The first call of a session: the saved login, when achievements are on.
void Begin() {
    static bool begun = false;
    if (begun) return;
    begun = true;
    if (!Enabled()) return;
    EnsureClient();
    StartLogin();
}

// Whether the game's own code and data are in place. While game.rel loads (some two seconds at the start) its raw file lies
// over the flags and counters the achievements read: a boss read as beaten then, and a test achievement unlocked by itself.
// __OSModuleInfoList is set once it is linked and its data cleared; half a second more lets the game set up its own.
bool GameInPlace() {
    static int linked = 0;
    uint32_t modules = 0;
    linked = Memory::TryRead32(0x800030C8u, modules) && modules != 0 ? std::min(linked + 1, 30) : 0;
    return linked >= 30;
}

void ApplyLoadedProgress() {
    if (!g_loadedProgress) return;
    const std::vector<uint8_t> progress = std::move(*g_loadedProgress);
    g_loadedProgress.reset();
    if (g_client == nullptr || !rc_client_is_game_loaded(g_client)) return;
    // A state without progress (an older one, or made before logging in): every achievement starts over.
    const bool ok = !progress.empty() && rc_client_deserialize_progress_sized(g_client, progress.data(), progress.size()) == RC_OK;
    if (!ok) rc_client_deserialize_progress_sized(g_client, nullptr, 0);
    Log("state loaded: the achievements' progress %s", ok ? "came with it" : "starts over");
}

constexpr char kProgressMagic[8] = {'O', 'T', 'H', 'R', 'M', 'R', 'A', '1'};

std::mutex g_savingMutex;
std::map<std::filesystem::path::string_type, std::vector<uint8_t>> g_saving;  // StateSaving to StateSaved

std::filesystem::path ProgressFile(std::filesystem::path state) {
    state += ".ra";
    return state;
}

}  // namespace

void Frame() {
    Begin();
    if (g_client == nullptr) return;
    RunReplies();
    WebLoginPoll();
    PhoneLoginPoll();
    if (!Enabled()) return;
    Identify();
    StartGame();
    const bool inPlace = GameInPlace();
    if (inPlace) ApplyLoadedProgress();
    if (inPlace && rc_client_is_game_loaded(g_client)) {
        rc_client_do_frame(g_client);
        LogRichPresence();
    } else {
        rc_client_idle(g_client);
    }
}

void Idle() {
    Begin();
    if (g_client == nullptr) return;
    RunReplies();
    WebLoginPoll();
    PhoneLoginPoll();
    if (!Enabled()) return;
    StartGame();
    rc_client_idle(g_client);
}

// ---- Save states
void StateSaving(const std::filesystem::path& state) {
    std::vector<uint8_t> progress;
    if (g_client != nullptr && rc_client_is_game_loaded(g_client)) {
        progress.resize(rc_client_progress_size(g_client));
        if (rc_client_serialize_progress_sized(g_client, progress.data(), progress.size()) != RC_OK) progress.clear();
    }
    std::lock_guard lock(g_savingMutex);
    g_saving[state.native()] = std::move(progress);
}

// The file begins with the size of the state it belongs to, and its time is compared with the state's: one left behind by
// another state of the same name (written by a version without achievements, or copied over) is not taken for this one's.
void StateSaved(const std::filesystem::path& state) {
    std::vector<uint8_t> progress;
    {
        std::lock_guard lock(g_savingMutex);
        const auto it = g_saving.find(state.native());
        if (it == g_saving.end()) return;
        progress = std::move(it->second);
        g_saving.erase(it);
    }
    std::error_code ec;
    if (progress.empty()) {
        std::filesystem::remove(ProgressFile(state), ec);
        return;
    }
    const uint64_t size = std::filesystem::file_size(state, ec);
    std::ofstream out(ProgressFile(state), std::ios::binary | std::ios::trunc);
    out.write(kProgressMagic, sizeof kProgressMagic);
    out.write(reinterpret_cast<const char*>(&size), sizeof size);
    out.write(reinterpret_cast<const char*>(progress.data()), static_cast<std::streamsize>(progress.size()));
}

void StateLoaded(const std::filesystem::path& state) {
    g_loadedProgress.emplace();
    std::error_code ec, progressEc;
    const auto stateTime = std::filesystem::last_write_time(state, ec);
    const auto progressTime = std::filesystem::last_write_time(ProgressFile(state), progressEc);
    if (ec || progressEc || progressTime + std::chrono::seconds(2) < stateTime || progressTime > stateTime + std::chrono::seconds(60)) return;
    std::ifstream in(ProgressFile(state), std::ios::binary);
    char magic[sizeof kProgressMagic] = {};
    uint64_t size = 0;
    if (!in.read(magic, sizeof magic) || std::memcmp(magic, kProgressMagic, sizeof magic) != 0 ||
        !in.read(reinterpret_cast<char*>(&size), sizeof size) || size != std::filesystem::file_size(state, ec)) {
        return;
    }
    g_loadedProgress->assign(std::istreambuf_iterator<char>(in), {});
}

// ---- Options
bool Enabled() { return RuntimeConfigFile::AchievementsOn(); }

void SetEnabled(bool on) {
    RuntimeConfigFile::SetAchievementsOn(on);
    EnsureClient();
    if (on) {
        StartLogin();
        return;
    }
    if (rc_client_is_game_loaded(g_client)) rc_client_unload_game(g_client);
    g_gameStarted = false;
    g_message.clear();
}

void Login(const std::string& user, const std::string& password) {
    EnsureClient();
    g_loginStarted = true;
    g_busy = true;
    g_message.clear();
    rc_client_begin_login_with_password(g_client, user.c_str(), password.c_str(), OnLogin, nullptr);
}

void Logout() {
    if (g_client == nullptr) return;
    if (rc_client_is_game_loaded(g_client)) rc_client_unload_game(g_client);
    rc_client_logout(g_client);
    g_loginStarted = g_gameStarted = false;
    SaveLogin(Saved().user, "");
    g_message = "Logged out.";
}

bool DolphinLoginAvailable() { return !DolphinLogin().token.empty(); }

bool ImportDolphinLogin(std::string& message) {
    const SavedLogin login = DolphinLogin();
    if (login.token.empty()) {
        message = "Dolphin has no RetroAchievements login on this computer.";
        return false;
    }
    EnsureClient();
    if (rc_client_get_user_info(g_client) != nullptr) Logout();
    SaveLogin(login.user, login.token);
    g_loginStarted = g_gameStarted = false;
    RuntimeConfigFile::SetAchievementsOn(true);
    StartLogin();
    message = "Logging in with Dolphin's login...";
    return true;
}

Status Current() {
    Status status;
    status.enabled = Enabled();
    status.busy = g_busy;
    status.message = g_message;
    if (g_client == nullptr) return status;
    if (const rc_client_user_t* user = rc_client_get_user_info(g_client)) {
        status.loggedIn = true;
        status.user = user->display_name;
        status.score = user->score_softcore;
    }
    if (rc_client_is_game_loaded(g_client)) {
        status.gameLoaded = true;
        if (const rc_client_game_t* game = rc_client_get_game_info(g_client)) status.game = game->title;
        rc_client_user_game_summary_t sum{};
        rc_client_get_user_game_summary(g_client, &sum);
        status.unlocked = sum.num_unlocked_achievements;
        status.total = sum.num_core_achievements;
        status.points = sum.points_unlocked;
        status.pointsTotal = sum.points_core;
    }
    return status;
}

std::vector<Achievement> List() {
    std::vector<Achievement> out;
    if (g_client == nullptr || !rc_client_is_game_loaded(g_client)) return out;
    rc_client_achievement_list_t* list = rc_client_create_achievement_list(g_client, RC_CLIENT_ACHIEVEMENT_CATEGORY_CORE,
                                                                           RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
    if (list == nullptr) return out;
    for (uint32_t b = 0; b < list->num_buckets; ++b) {
        for (uint32_t i = 0; i < list->buckets[b].num_achievements; ++i) {
            const rc_client_achievement_t* from = list->buckets[b].achievements[i];
            Achievement to;
            to.id = from->id;
            to.title = from->title;
            to.description = from->description;
            to.points = from->points;
            to.unlocked = from->unlocked != RC_CLIENT_ACHIEVEMENT_UNLOCKED_NONE;
            to.progress = from->measured_progress;
            to.badgeUrl = to.unlocked || from->badge_locked_url == nullptr ? BadgeUrl(from) : from->badge_locked_url;
            out.push_back(std::move(to));
        }
    }
    rc_client_destroy_achievement_list(list);
    return out;
}

std::vector<Popup>& Popups() { return g_popups; }

uint64_t Image(const std::string& url) {
    if (url.empty()) return 0;
    std::shared_ptr<Badge> badge;
    std::lock_guard lock(g_badgesMutex);
    auto& slot = g_badges[url];
    if (!slot) {
        slot = std::make_shared<Badge>();
        Job job;
        job.url = url;
        job.done = [weak = std::weak_ptr<Badge>(slot)](Http::Response response) {
            const auto target = weak.lock();
            if (!target) return;
            Badge decoded;
            const bool good = response.ok && response.status == 200 && DecodePng(response.body, decoded);
            std::lock_guard inner(g_badgesMutex);
            if (good) {
                target->width = decoded.width;
                target->height = decoded.height;
                target->rgba = std::move(decoded.rgba);
            }
            target->state = good ? Badge::Decoded : Badge::Failed;
        };
        Enqueue(ImageQueue(), std::move(job));
    }
    badge = slot;
    if (badge->state == Badge::Decoded) {
        badge->texture = aurora_imgui_add_texture(badge->width, badge->height, badge->rgba.data());
        badge->rgba = {};
        badge->state = Badge::Ready;
    }
    return badge->state == Badge::Ready ? static_cast<uint64_t>(badge->texture) : 0;
}

}  // namespace Achievements
