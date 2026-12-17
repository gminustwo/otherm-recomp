#include "updater.h"

#include "aurora_events.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "standalone_save_state.h"

#include <SDL3/SDL_filesystem.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif
#if defined(__ANDROID__)
#include "android_bridge.h"
#endif

namespace fs = std::filesystem;

namespace Updater {
namespace {
// OTHERM_UPDATE_TEST_URL=http://127.0.0.1:port: a local stand-in for GitHub (latest.json, <tag>/<asset>) in tests.
const char* const kTestUrl = std::getenv("OTHERM_UPDATE_TEST_URL");
const std::string kApi = kTestUrl ? std::string(kTestUrl) + "/latest.json"
                                  : "https://api.github.com/repos/gminustwo/otherm-recomp/releases/latest";
const std::string kDownload = kTestUrl ? std::string(kTestUrl) + "/"
                                       : "https://github.com/gminustwo/otherm-recomp/releases/download/";

// The release's download for this system, named by its tag (tools/package-windows.ps1, package-linux.sh,
// package-macos.sh).
std::string AssetFor(const std::string& tag) {
#if defined(_WIN32)
    return "OtherMRecompiled-" + tag + "-windows-x64.zip";
#elif defined(__ANDROID__)
    return "OtherMRecompiled-" + tag + "-android-arm64.apk";  // tools/build-android.ps1
#elif defined(__APPLE__) && defined(__aarch64__)
    return "OtherMRecompiled-" + tag + "-macos-arm64.zip";
#elif defined(__APPLE__)
    return "OtherMRecompiled-" + tag + "-macos-x86_64.zip";
#else
    return "OtherMRecompiled-" + tag + "-x86_64.AppImage";
#endif
}

std::atomic<State> g_state{State::Off};
#if defined(__ANDROID__)
// The downloaded APK, in the app's data folder until the next start deletes it.
constexpr const char* kAndroidPackage = "update.apk";
#endif
std::mutex g_mutex;
std::string g_current, g_latest;
// The latest release's state fingerprint, from the "save-states: <hex>" line of its notes; empty when they have none.
std::string g_latestStates;
std::once_flag g_started;

fs::path EngineDir() {
#if defined(__ANDROID__)
    // The runtime files the app unpacked (version.txt among them): there is no program folder.
    if (const auto dir = RuntimeConfigFile::ExecutableDirectory()) return *dir;
#endif
    const char* base = SDL_GetBasePath();
    fs::path dir = base ? fs::u8path(base) : fs::current_path();
    if (!dir.has_filename()) dir = dir.parent_path();  // SDL's base path ends in a separator
    return dir;
}

// Runs a program without a console window and waits for it. Returns its exit code (-1 if it could not start).
int RunHidden(const std::string& commandLine) {
#if defined(_WIN32)
    std::wstring cmd(commandLine.size() + 1, L'\0');
    cmd.resize(MultiByteToWideChar(CP_UTF8, 0, commandLine.c_str(), -1, cmd.data(), int(cmd.size())) - 1);
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return int(code);
#else
    const int status = std::system(commandLine.c_str());
    return status == -1 ? -1 : WEXITSTATUS(status);
#endif
}

std::string Quote(const fs::path& p) { return "\"" + RuntimeConfigFile::PathToUtf8(p) + "\""; }

// "v1.2.3" -> {1,2,3}; anything unparsable compares as 0.
std::vector<int> Parts(const std::string& tag) {
    std::vector<int> parts;
    std::stringstream in(tag.substr(tag.find_first_of("0123456789") == std::string::npos ? tag.size() : tag.find_first_of("0123456789")));
    for (std::string part; std::getline(in, part, '.');) parts.push_back(std::atoi(part.c_str()));
    return parts;
}

bool Newer(const std::string& latest, const std::string& current) {
    const auto a = Parts(latest), b = Parts(current);
    for (size_t i = 0; i < std::max(a.size(), b.size()); ++i) {
        const int x = i < a.size() ? a[i] : 0, y = i < b.size() ? b[i] : 0;
        if (x != y) return x > y;
    }
    return false;
}

void Download();

// "save-states: 0123456789abcdef" anywhere in the release's JSON (its notes carry it in an HTML comment, which GitHub
// does not show): the fingerprint of the states that release loads, lowercase; empty when there is none.
std::string StatesLine(const std::string& json) {
    static const std::string kKey = "save-states:";
    for (size_t at = json.find(kKey); at != std::string::npos; at = json.find(kKey, at + 1)) {
        size_t i = at + kKey.size();
        while (i < json.size() && json[i] == ' ') ++i;
        std::string hex;
        while (i < json.size() && hex.size() < 16 && std::isxdigit(static_cast<unsigned char>(json[i])))
            hex += static_cast<char>(std::tolower(static_cast<unsigned char>(json[i++])));
        if (hex.size() == 16) return hex;
    }
    return {};
}

void Check() {
#if defined(__ANDROID__)
    // No curl there: Java's HTTPS.
    std::string body;
    const int status = AndroidBridge::HttpGet(kApi, "application/vnd.github+json", body);
    const int code = status == 200 ? 0 : status;
#else
    // UserData, not the program's folder: an AppImage's program folder is its read-only mount.
    const fs::path json = RuntimeConfigFile::ApplicationDataDirectory() / "update_check.json";
    std::error_code ec;
    fs::create_directories(json.parent_path(), ec);
    const int code = RunHidden("curl -sfL -m 20 -H \"Accept: application/vnd.github+json\" -o " + Quote(json) + " " + kApi);
    std::ifstream in(json);
    const std::string body((std::istreambuf_iterator<char>(in)), {});
    in.close();
    fs::remove(json, ec);
#endif
    const size_t key = body.find("\"tag_name\"");
    const size_t open = key == std::string::npos ? key : body.find('"', body.find(':', key) + 1);
    const size_t close = open == std::string::npos ? open : body.find('"', open + 1);
    if (code != 0 || close == std::string::npos) {
        RT_LOGF(RT_TAG_RUNTIME, "update check failed (curl %d)\n", code);
        g_state = State::Failed;
        return;
    }
    const std::string tag = body.substr(open + 1, close - open - 1);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_latest = tag;
    g_latestStates = StatesLine(body);
    g_state = Newer(tag, g_current) ? State::Available : State::UpToDate;
    const std::string ours = StandaloneState::FingerprintText();
    const char* states = g_latestStates.empty() ? "its notes don't say" : g_latestStates == ours ? "the same" : "different";
    RT_LOGF(RT_TAG_RUNTIME, "update check: running %s, latest %s; save states: %s (this build %s, the latest %s)\n",
            g_current.c_str(), tag.c_str(), states, ours.c_str(), g_latestStates.empty() ? "-" : g_latestStates.c_str());
    if (kTestUrl && std::getenv("OTHERM_UPDATE_TEST_INSTALL") && g_state == State::Available) {  // tests: as if chosen in Options
        g_state = State::Downloading;
        std::thread(Download).detach();
    }
}

void Download() {
    std::string tag;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        tag = g_latest;
    }
#if defined(__ANDROID__)
    // Android's package installer replaces the app (the same signing key): it asks the player, then ends this process.
    // The player may say no: the update stays on offer.
    {
        const fs::path apk = RuntimeConfigFile::ApplicationDataDirectory() / kAndroidPackage;
        std::error_code ec;
        fs::remove(apk, ec);
        const std::string path = RuntimeConfigFile::PathToUtf8(apk);
        if (!AndroidBridge::Download(kDownload + tag + "/" + AssetFor(tag), path) || !AndroidBridge::InstallPackage(path)) {
            RT_LOGF(RT_TAG_RUNTIME, "update download failed (%s)\n", AssetFor(tag).c_str());
            fs::remove(apk, ec);
            g_state = State::Failed;
            return;
        }
        RT_LOGF(RT_TAG_RUNTIME, "update %s downloaded; Android's installer asks to install it\n", tag.c_str());
        g_state = State::Available;
        return;
    }
#endif
#if !defined(_WIN32)
    // An AppImage replaces itself: the new image is downloaded beside it and renamed over it (the running one keeps
    // its open copy), so a Steam shortcut to the file keeps working; then it starts again.
    if (const char* running = std::getenv("APPIMAGE"); running != nullptr && RuntimeConfigFile::AppImageDirectory()) {
        const fs::path image = fs::u8path(running);
        const fs::path fresh = fs::u8path(std::string(running) + ".new");
        std::error_code ec;
        fs::remove(fresh, ec);
        bool ok = RunHidden("curl -sfL -m 1800 -o " + Quote(fresh) + " " + kDownload + tag + "/" + AssetFor(tag)) == 0;
        char magic[4] = {};
        {
            std::ifstream in(fresh, std::ios::binary);
            ok = ok && in.read(magic, 4) && std::memcmp(magic, "\x7f" "ELF", 4) == 0 && fs::file_size(fresh, ec) > (1u << 20);
        }
        if (ok) {
            fs::permissions(fresh, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                                       fs::perms::others_read | fs::perms::others_exec, ec);
            fs::rename(fresh, image, ec);
            ok = !ec;
        }
        if (!ok) {
            RT_LOGF(RT_TAG_RUNTIME, "update download failed (%s)\n", AssetFor(tag).c_str());
            fs::remove(fresh, ec);
            g_state = State::Failed;
            return;
        }
        const fs::path script = RuntimeConfigFile::ApplicationDataDirectory() / "update.sh";
        std::ofstream out(script);
        out << "#!/bin/sh\n"
            << "while kill -0 " << getpid() << " 2>/dev/null; do sleep 1; done\n"
            << "rm -f " << Quote(script) << "\n"
            << "cd " << Quote(image.parent_path()) << " && exec " << Quote(image) << "\n";
        out.close();
        if (std::system(("sh " + Quote(script) + " >/dev/null 2>&1 &").c_str()) != 0) {
            g_state = State::Failed;
            return;
        }
        RT_LOGF(RT_TAG_RUNTIME, "update %s installed over %s; quitting to start it\n", tag.c_str(),
                RuntimeConfigFile::PathToUtf8(image.filename()).c_str());
        ExitForAuroraWindowClose();
        return;
    }
#endif
#if defined(__APPLE__)
    // A macOS .app is replaced whole: the download (one .app in a zip, tools/package-macos.sh) is unpacked in the app
    // data folder and, once this program has quit, moved over the running .app, which then opens again. The player's
    // files are in the app data folder, not in the .app, so none of them is touched.
    {
        const fs::path app = EngineDir().parent_path().parent_path();  // <name>.app/Contents/Resources
        const std::string appText = RuntimeConfigFile::PathToUtf8(app);
        if (app.extension() != ".app" || appText.find("/AppTranslocation/") != std::string::npos) {
            // A development build, or a downloaded app macOS runs from a read-only copy until it is moved.
            RT_LOGF(RT_TAG_RUNTIME, "update: %s can't be replaced in place (move the app to another folder first)\n",
                    appText.c_str());
            g_state = State::Failed;
            return;
        }
        const fs::path work = RuntimeConfigFile::ApplicationDataDirectory() / "_update";
        std::error_code ec;
        fs::remove_all(work, ec);
        fs::create_directories(work / "files", ec);
        const fs::path archive = work / AssetFor(tag);
        bool ok = RunHidden("curl -sfL -m 1800 -o " + Quote(archive) + " " + kDownload + tag + "/" + AssetFor(tag)) == 0 &&
                  RunHidden("ditto -x -k " + Quote(archive) + " " + Quote(work / "files")) == 0;
        fs::path fresh;
        for (const auto& entry : fs::directory_iterator(work / "files", ec))
            if (entry.path().extension() == ".app" && fs::exists(entry.path() / "Contents" / "MacOS" / "MetroidOtherM", ec))
                fresh = entry.path();
        if (!ok || fresh.empty()) {
            RT_LOGF(RT_TAG_RUNTIME, "update download failed (%s)\n", AssetFor(tag).c_str());
            fs::remove_all(work, ec);
            g_state = State::Failed;
            return;
        }
        // The old .app is moved aside first and put back if the new one can't take its place.
        const fs::path previous = work / "previous.app";
        const fs::path script = work / "update.sh";
        std::ofstream out(script);
        out << "#!/bin/sh\n"
            << "while kill -0 " << getpid() << " 2>/dev/null; do sleep 1; done\n"
            << "if mv " << Quote(app) << " " << Quote(previous) << "; then\n"
            << "  mv " << Quote(fresh) << " " << Quote(app) << " || mv " << Quote(previous) << " " << Quote(app) << "\n"
            << "fi\n"
            << "open " << Quote(app) << "\n"
            << "rm -rf " << Quote(work) << "\n";
        out.close();
        if (std::system(("sh " + Quote(script) + " >/dev/null 2>&1 &").c_str()) != 0) {
            g_state = State::Failed;
            return;
        }
        RT_LOGF(RT_TAG_RUNTIME, "update %s downloaded; quitting so it can replace %s\n", tag.c_str(), appText.c_str());
        ExitForAuroraWindowClose();
        return;
    }
#endif
    // The game folder: the program's own (the release zip's layout: MetroidOtherM.exe, the engine module and their
    // files side by side), or the folder above an engine/ folder.
    const fs::path engine = EngineDir();
    const fs::path root = engine.filename() == "engine" ? engine.parent_path() : engine;
    const fs::path work = root / "_update";
    std::error_code ec;
    fs::remove_all(work, ec);
    fs::create_directories(work / "files", ec);
    const fs::path archive = work / AssetFor(tag);
    bool ok = RunHidden("curl -sfL -m 1800 -o " + Quote(archive) + " " + kDownload + tag + "/" + AssetFor(tag)) == 0;
#if defined(_WIN32)
    ok = ok && RunHidden("tar -xf " + Quote(archive) + " -C " + Quote(work / "files")) == 0;  // Windows' bsdtar reads zips
#else
    ok = ok && RunHidden("tar -xzf " + Quote(archive) + " -C " + Quote(work / "files")) == 0;
#endif
    // The archive holds one folder with the program in it (tools/package-windows.ps1); it is copied over the game
    // folder, which keeps everything of the player's that the archive doesn't have (UserData, Disc, Metroid.ini).
#if defined(_WIN32)
    const char* const program = "MetroidOtherM.exe";
#else
    const char* const program = "MetroidOtherM";
#endif
    fs::path unpacked;
    for (const auto& entry : fs::directory_iterator(work / "files", ec))
        if (entry.is_directory() && (fs::exists(entry.path() / program) || fs::exists(entry.path() / "engine")))
            unpacked = entry.path();
    if (!ok || unpacked.empty()) {
        RT_LOGF(RT_TAG_RUNTIME, "update download failed\n");
        fs::remove_all(work, ec);
        g_state = State::Failed;
        return;
    }
#if defined(_WIN32)
    // PowerShell, not a .cmd: started without a console, cmd's `tasklist | find` wait loop hung forever (find.exe
    // never returned), so the copy never happened.
    const fs::path script = work / "update.ps1";
    const auto psQuote = [](const fs::path& p) {
        std::string s = RuntimeConfigFile::PathToUtf8(p), q = "'";
        for (const char c : s) q += c == '\'' ? std::string("''") : std::string(1, c);
        return q + "'";
    };
    // Tests (OTHERM_UPDATE_TEST_URL with OTHERM_TEST_NO_RESTART): the copy without starting the game again.
    const bool restart = !(kTestUrl && std::getenv("OTHERM_TEST_NO_RESTART"));
    std::ofstream out(script, std::ios::binary);
    out << "\xEF\xBB\xBF"  // UTF-8 BOM: Windows PowerShell reads the paths as UTF-8 then
        << "Wait-Process -Id " << GetCurrentProcessId() << " -ErrorAction SilentlyContinue\r\n"
        << "robocopy " << psQuote(unpacked) << " " << psQuote(root) << " /E /R:30 /W:1 | Out-Null\r\n"
        << (restart ? "Start-Process -FilePath " + psQuote(root / "MetroidOtherM.exe") + " -WorkingDirectory " +
                          psQuote(root) + "\r\n"
                    : std::string())
        << "Set-Location -LiteralPath " << psQuote(root) << "\r\n"
        << "Remove-Item -LiteralPath " << psQuote(work) << " -Recurse -Force -ErrorAction SilentlyContinue\r\n";
    out.close();
    std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" +
                       script.wstring() + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB, nullptr,
                        nullptr, &si, &pi) &&
        !CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        g_state = State::Failed;
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
#else
    const fs::path script = work / "update.sh";
    std::ofstream out(script);
    out << "#!/bin/sh\n"
        << "while kill -0 " << getpid() << " 2>/dev/null; do sleep 1; done\n"
        << "cp -a " << Quote(unpacked) << "/. " << Quote(root) << "/\n"
        << "cd " << Quote(root) << " && rm -rf " << Quote(work) << "\n"
        << "exec " << Quote(root / "MetroidOtherM") << "\n";
    out.close();
    if (std::system(("sh " + Quote(script) + " >/dev/null 2>&1 &").c_str()) != 0) {
        g_state = State::Failed;
        return;
    }
#endif
    RT_LOGF(RT_TAG_RUNTIME, "update %s downloaded; quitting so it can be copied in\n", tag.c_str());
    ExitForAuroraWindowClose();
}
} // namespace

void Start() {
    std::call_once(g_started, [] {
#if defined(__ANDROID__)
        std::error_code ec;
        fs::remove(RuntimeConfigFile::ApplicationDataDirectory() / kAndroidPackage, ec);  // installed (or not) by now
#endif
        std::ifstream in(EngineDir() / "version.txt");
        std::getline(in, g_current);
        while (!g_current.empty() && (g_current.back() == '\r' || g_current.back() == ' ')) g_current.pop_back();
        // A development build, a launcher that updates the game, or checks turned off.
        if (g_current.empty() || FromLauncher() || !CheckEnabled()) return;
        g_state = State::Checking;
        std::thread(Check).detach();
    });
}

State GetState() { return g_state.load(); }

std::string Current() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_current;
}

std::string Latest() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_latest;
}

StatesAfterUpdate LatestStates() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_latestStates.empty()) return StatesAfterUpdate::Unknown;
    return g_latestStates == StandaloneState::FingerprintText() ? StatesAfterUpdate::Load : StatesAfterUpdate::DontLoad;
}

void Install() {
    if (FromLauncher()) return;
    State expected = State::Available;
    if (!g_state.compare_exchange_strong(expected, State::Downloading)) {
        expected = State::Failed;  // a failed download or check: try again
        if (!g_state.compare_exchange_strong(expected, State::Checking)) return;
        std::thread(Check).detach();
        return;
    }
    std::thread(Download).detach();
}

bool CheckEnabled() { return RuntimeConfigFile::CheckUpdates(true); }

void SetCheckEnabled(bool on) {
    RuntimeConfigFile::SetCheckUpdates(on);
    if (on && g_state == State::Off && !Current().empty() && !FromLauncher()) {
        g_state = State::Checking;
        std::thread(Check).detach();
    }
}

bool FromLauncher() {
    const char* launcher = std::getenv("RECOMPLAUNCHER");
    return launcher != nullptr && std::strcmp(launcher, "1") == 0;
}
} // namespace Updater
