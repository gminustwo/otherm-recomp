#include "game_folder.h"

#include "runtime_config.h"
#include "runtime_log.h"
#include "rvz_image.h"
#if defined(__ANDROID__)
#include "android_bridge.h"
#endif

#include <SDL3/SDL_filesystem.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace GameFolder {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr const char* kGameId = "R3OE01";
// Disc/DATA holds about 7.1 GiB of the disc's files; a little more is asked for.
constexpr uintmax_t kSpaceNeeded = 7'800'000'000ull;

bool IsExtractedDisc(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path / "files", ec) && fs::is_regular_file(path / "sys" / "fst.bin", ec);
}

std::string Lower(std::string text) {
    for (char& c : text) c = char(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// The folder the program is in, and the download's top folder (the program sits in its engine/ folder).
fs::path EngineDirectory() {
    const char* base = SDL_GetBasePath();
    fs::path dir = base ? fs::u8path(base) : fs::current_path();
    if (!dir.has_filename()) dir = dir.parent_path();
    return dir;
}

// Remembers the game at `root`, relative to UserData/Config.toml (one level below the game folder) so the folder can move.
void SaveDvdRoot(const fs::path& root) {
    std::error_code ec;
    const fs::path rel = fs::relative(root, RuntimeConfigFile::ResolveConfigPath().parent_path(), ec);
    RuntimeConfigFile::SetDvdRoot(ec || rel.empty() ? root : rel);
}

#if defined(__ANDROID__)
// The app reads an .rvz itself (rvz_image.cpp) and carries no console key, so other images need a PC.
std::string AndroidSetUpText() {
    return "Pick your disc image as an .rvz, Dolphin's format (in Dolphin on a PC: right-click the game > Convert "
           "File > RVZ). Or extract the game with Dolphin on a PC (right-click the game > Properties > Filesystem > "
           "right-click the disc > Extract Entire Disc) and copy its DATA folder over USB to "
           "Android/data/io.github.gminustwo.otherm/files/Disc/DATA on this device, then start the app again.";
}
#endif

std::string GigabytesText(uintmax_t bytes) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f GB", double(bytes) / 1e9);
    return text;
}

// ---- the player's own Dolphin: its DolphinTool reads the other disc images ----
//
// The port carries no console key. An .rvz keeps the game's data decrypted, so the port reads it itself
// (rvz_image.cpp); other Wii disc images (.iso, .wbfs, .ciso, .gcz, .wia) are encrypted, and the player's own Dolphin
// reads them: `DolphinTool header` names the game and its revision, `DolphinTool extract -g` unpacks the game
// partition. Without DolphinTool, a folder Dolphin's "Extract Entire Disc" made works as before.

struct ImageInfo {
    std::string id, title;
    int revision = -1;
};

// How to run DolphinTool: the program, and arguments before DolphinTool's own (the Linux flatpak's "run ...").
struct DolphinTool {
    fs::path exe;
    std::vector<std::string> prefix;
    std::string shown;  // for the log and messages
};

#if defined(_WIN32)
constexpr const char* kDolphinToolName = "DolphinTool.exe";
#elif defined(__APPLE__)
constexpr const char* kDolphinToolName = "dolphin-tool";
#else
constexpr const char* kDolphinToolName = "dolphin-tool";
#endif

// DolphinTool in `folder`, or in the Dolphin app or folder there (macOS: Dolphin.app/Contents/MacOS).
fs::path DolphinToolIn(const fs::path& folder) {
    std::error_code ec;
    if (folder.empty()) return {};
    for (const fs::path& candidate : {folder / kDolphinToolName, folder / "DolphinTool.exe", folder / "dolphin-tool",
                                      folder / "Dolphin.app" / "Contents" / "MacOS" / "dolphin-tool",
                                      folder / "Contents" / "MacOS" / "dolphin-tool"})
        if (fs::is_regular_file(candidate, ec)) return candidate;
    return {};
}

std::optional<DolphinTool> FindDolphinTool() {
    std::vector<fs::path> folders;
    // The Dolphin folder the player picked (the start screen, or Options > Saves), and DOLPHIN_DIR.
    if (const std::string picked = RuntimeConfigFile::DolphinFolder(); !picked.empty()) {
        const fs::path folder = RuntimeConfigFile::PathFromUtf8(picked);
        folders.push_back(folder);
        folders.push_back(folder.parent_path());  // a portable Dolphin's User folder was picked
    }
    if (const char* dir = std::getenv("DOLPHIN_DIR"); dir != nullptr && *dir) folders.push_back(fs::u8path(dir));
    // On PATH.
    if (const char* path = std::getenv("PATH"); path != nullptr) {
#if defined(_WIN32)
        constexpr char kSeparator = ';';
#else
        constexpr char kSeparator = ':';
#endif
        std::string list = path;
        for (size_t at = 0; at <= list.size();) {
            size_t end = list.find(kSeparator, at);
            if (end == std::string::npos) end = list.size();
            if (end > at) folders.push_back(fs::u8path(list.substr(at, end - at)));
            at = end + 1;
        }
    }
#if defined(_WIN32)
    for (const char* var : {"ProgramFiles", "ProgramW6432", "ProgramFiles(x86)", "LOCALAPPDATA"}) {
        if (const char* base = std::getenv(var); base != nullptr && *base) {
            for (const char* name : {"Dolphin", "Dolphin-x64", "Dolphin Emulator"}) folders.push_back(fs::u8path(base) / name);
            folders.push_back(fs::u8path(base) / "Programs" / "Dolphin");
        }
    }
#elif defined(__APPLE__)
    folders.push_back("/Applications");
    if (const char* home = std::getenv("HOME")) folders.push_back(fs::path(home) / "Applications");
#else
    folders.push_back("/usr/bin");
    folders.push_back("/usr/local/bin");
    folders.push_back("/usr/games");
#endif
    for (const fs::path& folder : folders)
        if (const fs::path exe = DolphinToolIn(folder); !exe.empty())
            return DolphinTool{exe, {}, RuntimeConfigFile::PathToUtf8(exe)};
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)
    // Dolphin from Flathub (what EmuDeck installs on a Steam Deck): its dolphin-tool, through flatpak.
    std::error_code ec;
    const char* home = std::getenv("HOME");
    const bool flatpak = fs::is_directory("/var/lib/flatpak/app/org.DolphinEmu.dolphin-emu", ec) ||
                         (home != nullptr && fs::is_directory(fs::path(home) / ".local/share/flatpak/app/org.DolphinEmu.dolphin-emu", ec));
    for (const char* bin : {"/usr/bin/flatpak", "/bin/flatpak"})
        if (flatpak && fs::is_regular_file(bin, ec))
            return DolphinTool{bin, {"run", "--command=dolphin-tool", "--filesystem=host", "org.DolphinEmu.dolphin-emu"},
                               "Dolphin (flatpak)"};
#endif
    return std::nullopt;
}

std::string NoDolphinToolText() {
    return "Setting up from this kind of disc image uses Dolphin's DolphinTool, which wasn't found. Install Dolphin "
           "from dolphin-emu.org and pick its folder here (the one with " + std::string(kDolphinToolName) +
           "). Or, in Dolphin, convert the image to .rvz (right-click the game > Convert File), which the port reads "
           "itself, or extract the game (right-click the game > Properties > Filesystem > right-click the disc > "
           "Extract Entire Disc) and pick that folder.";
}

// Runs `exe` with `args` (UTF-8) and no window; `output` gets what it writes (stdout and stderr). Its exit code, or
// -1 when it could not start.
int RunTool(const fs::path& exe, const std::vector<std::string>& args, std::string& output) {
#if defined(_WIN32)
    std::wstring command = L"\"" + exe.wstring() + L"\"";
    for (const std::string& arg : args) command += L" \"" + RuntimeConfigFile::PathFromUtf8(arg).wstring() + L"\"";
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE readEnd = nullptr, writeEnd = nullptr;
    if (!CreatePipe(&readEnd, &writeEnd, &inherit, 0)) return -1;
    SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = writeEnd;
    si.hStdError = writeEnd;
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(exe.wstring().c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                        nullptr, nullptr, &si, &pi);
    CloseHandle(writeEnd);
    if (!started) {
        CloseHandle(readEnd);
        return -1;
    }
    char buffer[4096];
    DWORD n = 0;
    while (ReadFile(readEnd, buffer, sizeof(buffer), &n, nullptr) && n > 0) output.append(buffer, n);
    CloseHandle(readEnd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return int(code);
#else
    const auto quote = [](const std::string& s) {
        std::string q = "'";
        for (const char c : s) q += c == '\'' ? std::string("'\\''") : std::string(1, c);
        return q + "'";
    };
    std::string command = quote(RuntimeConfigFile::PathToUtf8(exe));
    for (const std::string& arg : args) command += " " + quote(arg);
    FILE* pipe = popen((command + " 2>&1").c_str(), "r");
    if (pipe == nullptr) return -1;
    char buffer[4096];
    for (size_t n; (n = std::fread(buffer, 1, sizeof(buffer), pipe)) > 0;) output.append(buffer, n);
    const int status = pclose(pipe);
    return status == -1 ? -1 : WEXITSTATUS(status);
#endif
}

// The rest of the line after `prefix` in `text` (the first line that starts with it), or "".
std::string LineAfter(const std::string& text, const std::string& prefix) {
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(prefix, 0) == 0) return line.substr(prefix.size());
        at = end + 1;
    }
    return {};
}

// `DolphinTool header -i <image>`: "Game ID: R3OE01", "Revision: 1", "Internal Name: Metroid: Other M".
bool DolphinProbe(const DolphinTool& tool, const fs::path& image, ImageInfo& info, std::string& error) {
    std::vector<std::string> args = tool.prefix;
    for (const char* a : {"header", "-i"}) args.push_back(a);
    args.push_back(RuntimeConfigFile::PathToUtf8(image));
    std::string text;
    const int code = RunTool(tool.exe, args, text);
    info.id = LineAfter(text, "Game ID: ");
    info.title = LineAfter(text, "Internal Name: ");
    const std::string revision = LineAfter(text, "Revision: ");
    info.revision = revision.empty() ? -1 : std::atoi(revision.c_str());
    if (code != 0 || info.id.empty()) {
        error = tool.shown + " could not read it (exit " + std::to_string(code) + "): " + text.substr(0, 400);
        return false;
    }
    return true;
}

// `DolphinTool extract -g` writes the game partition as <folder>/DATA, with sys/ and files/ inside.
bool DolphinExtract(const DolphinTool& tool, const fs::path& image, const fs::path& folder, std::string& error) {
    std::vector<std::string> args = tool.prefix;
    for (const char* a : {"extract", "-i"}) args.push_back(a);
    args.push_back(RuntimeConfigFile::PathToUtf8(image));
    args.push_back("-o");
    args.push_back(RuntimeConfigFile::PathToUtf8(folder));
    args.push_back("-g");
    args.push_back("-q");
    std::string text;
    const int code = RunTool(tool.exe, args, text);
    if (code != 0 || !IsExtractedDisc(folder / "DATA")) {
        error = tool.shown + " could not extract it (exit " + std::to_string(code) + "): " + text.substr(0, 400);
        return false;
    }
    return true;
}

// The bytes of every file the disc's file table (sys/fst.bin) lists: what Disc/DATA/files holds when it is done.
uintmax_t FstFileBytes(const fs::path& fst) {
    std::ifstream in(fst, std::ios::binary);
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), {});
    const auto be = [&](size_t o) {
        return o + 4 <= d.size() ? (uint32_t(d[o]) << 24) | (uint32_t(d[o + 1]) << 16) | (uint32_t(d[o + 2]) << 8) | d[o + 3]
                                 : 0u;
    };
    const size_t entries = be(8);
    if (d.size() < 12 || entries * 12 > d.size()) return 0;
    uintmax_t total = 0;
    for (size_t i = 1; i < entries; ++i)
        if (d[i * 12] == 0) total += be(i * 12 + 8);  // a file entry: flags 0, offset, size
    return total;
}

uintmax_t FolderBytes(const fs::path& folder) {
    uintmax_t total = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec)) total += it->file_size(ec);
    return total;
}

// ---- the set-up on its worker thread ----

std::mutex g_mutex;
SetUpStatus g_status;            // guarded by g_mutex
fs::path g_finishedRoot;         // the game folder to save, once finished ok (saved on the start screen's thread)
fs::path g_staging;              // DolphinTool's output while it runs (its progress is measured from what it wrote)
std::atomic<float> g_fraction{-1.0f};
Clock::time_point g_started;
Clock::time_point g_nextMeasure;
uintmax_t g_expectedBytes = 0;

void Finish(bool ok, const std::string& message, const fs::path& root) {
    std::lock_guard lock(g_mutex);
    g_status.running = false;
    g_status.finished = true;
    g_status.ok = ok;
    g_status.message = message;
    g_status.seconds = std::chrono::duration<double>(Clock::now() - g_started).count();
    g_finishedRoot = ok ? root : fs::path();
    g_staging.clear();
    RT_LOGF(RT_TAG_RUNTIME, "[launcher] set-up %s after %.0f s: %s\n", ok ? "done" : "failed", g_status.seconds, message.c_str());
}

void ShowProgress(int done, int total) {
    if (total > 0) g_fraction = float(done) / float(total);
}

// Unpacks a disc image into <game folder>/Disc/DATA. "" on success, else why not. `probe` and `extract` read the image
// (`name` in messages, `from` in the log) through the player's DolphinTool.
std::string SetUpFrom(const std::string& name, const std::string& from,
                      const std::function<bool(ImageInfo&, std::string&)>& probe,
                      const std::function<bool(const fs::path&, std::string&)>& extract) {
    ImageInfo info;
    std::string error;
    if (!probe(info, error)) return name + ": " + error;
    if (info.id != kGameId)
        return "That is " + info.id + " (" + info.title + "), not Metroid: Other M for the USA (R3OE01).";
    // Revisions 0 and 1 share main.dol and game.rel's code; game.rel's data, which the game reads from the disc as it
    // runs, differs in one 540-byte table (NOTES.md 2026-12-16 "rev 0").
    if (info.revision != 0 && info.revision != 1)
        return "That is Metroid: Other M USA revision " + std::to_string(info.revision) + "; revisions 0 and 1 work.";
    const fs::path disc = GameRoot() / "Disc";
    const fs::path target = disc / "DATA";
    const fs::path staging = disc / "DATA.new";
    std::error_code ec;
    fs::remove_all(staging, ec);
    fs::create_directories(disc, ec);
    if (const fs::space_info space = fs::space(disc, ec); !ec && space.available < kSpaceNeeded)
        return "Setting up needs about " + GigabytesText(kSpaceNeeded) + " free in " + RuntimeConfigFile::PathToUtf8(disc) +
               "; there is " + GigabytesText(space.available) + ".";
    RT_LOGF(RT_TAG_RUNTIME, "[launcher] setting up %s revision %d from %s into %s\n", info.id.c_str(), info.revision,
            from.c_str(), RuntimeConfigFile::PathToUtf8(target).c_str());
    if (!extract(staging, error)) {
        fs::remove_all(staging, ec);
        return "The disc could not be set up: " + error;
    }
    fs::remove_all(target, ec);
    fs::rename(staging, target, ec);
    if (ec) return "The disc could not be set up: " + ec.message();
    return {};
}

// An .rvz, read by the port itself.
std::string SetUpFromRvz(const RvzImage::Source& source, const std::string& name, const std::string& from) {
    RT_LOGF(RT_TAG_RUNTIME, "[launcher] reading the .rvz itself (its game data is stored decrypted)\n");
    return SetUpFrom(
        name, from,
        [&](ImageInfo& info, std::string& error) {
            RvzImage::Info rvz;
            if (RvzImage::Check(source, rvz, error) != RvzImage::Kind::Readable) {
                if (error.empty()) error = "it isn't an .rvz";
                return false;
            }
            info.id = rvz.id;
            info.title = rvz.title;
            info.revision = rvz.revision;
            return true;
        },
        [&](const fs::path& staging, std::string& error) {
            error = RvzImage::Extract(source, staging, [](uint64_t done, uint64_t total) {
                if (total > 0) g_fraction = float(double(done) / double(total));
            });
            return error.empty();
        });
}

std::string SetUpFromImage(const fs::path& image) {
    const RvzImage::Source source{image};
    RvzImage::Info rvz;
    std::string why;
    const RvzImage::Kind kind = RvzImage::Check(source, rvz, why);
    if (kind == RvzImage::Kind::Readable)
        return SetUpFromRvz(source, RuntimeConfigFile::PathToUtf8(image.filename()), RuntimeConfigFile::PathToUtf8(image));
    if (kind == RvzImage::Kind::Unsupported)
        RT_LOGF(RT_TAG_RUNTIME, "[launcher] %s is %s: through DolphinTool\n",
                RuntimeConfigFile::PathToUtf8(image.filename()).c_str(), why.c_str());
    const std::optional<DolphinTool> tool = FindDolphinTool();
    if (!tool) return kind == RvzImage::Kind::Unsupported ? "That image is " + why + ". " + NoDolphinToolText() : NoDolphinToolText();
    RT_LOGF(RT_TAG_RUNTIME, "[launcher] reading the disc image with %s\n", tool->shown.c_str());
    return SetUpFrom(
        RuntimeConfigFile::PathToUtf8(image.filename()), RuntimeConfigFile::PathToUtf8(image),
        [&](ImageInfo& info, std::string& error) { return DolphinProbe(*tool, image, info, error); },
        [&](const fs::path& staging, std::string& error) {
            // DolphinTool writes <folder>/DATA: into a folder beside the staging one, then moved into its place.
            const fs::path work = staging.parent_path() / "DATA.dolphin";
            std::error_code ec;
            fs::remove_all(work, ec);
            fs::create_directories(work, ec);
            {
                std::lock_guard lock(g_mutex);
                g_staging = work / "DATA";
            }
            const bool ok = DolphinExtract(*tool, image, work, error);
            if (ok) {
                fs::rename(work / "DATA", staging, ec);
                if (ec) error = "could not move the extracted files into place: " + ec.message();
            }
            fs::remove_all(work, ec);
            return ok && !ec;
        });
}

} // namespace

fs::path Find(const fs::path& path) {
    if (path.empty()) {
        return {};
    }
    if (IsExtractedDisc(path)) {
        return path;
    }
    if (IsExtractedDisc(path / "DATA")) {
        return path / "DATA";
    }
    return {};
}

std::string Problem(const fs::path& root) {
    if (!IsExtractedDisc(root)) {
        return "That folder isn't an extracted game: it needs the files and sys folders Dolphin's Extract "
               "Entire Disc makes.";
    }
    std::ifstream boot(root / "sys" / "boot.bin", std::ios::binary);
    char header[8] = {};
    if (!boot.read(header, sizeof(header))) {
        return "That folder has no sys/boot.bin, so the game can't be identified.";
    }
    // The disc header carries the revision; the DATA partition's own sys/boot.bin says 0 on this disc, so only the
    // game is checked here (recomp.yml pins main.dol's hash, which is what really matters).
    const std::string id(header, 6);
    if (id != kGameId) {
        return "That is " + id + ", not Metroid: Other M " + kGameId + ". This engine runs only that disc.";
    }
    return {};
}

fs::path GameRoot() {
#if defined(__ANDROID__) || defined(__APPLE__)
    // The app data folder, where its saves and settings are too: on Android the app's own folder on shared storage
    // (Android/data/<app>/files); on macOS ~/Library/Application Support/OtherMRecompiled, not the .app, which can
    // run from a read-only copy (App Translocation) and which an update replaces whole.
    return RuntimeConfigFile::ApplicationDataDirectory();
#else
    // Linux under RecompLauncher: its data folder, kept across updates (runtime_config.h LauncherDataDirectory).
    if (const auto& launcher = RuntimeConfigFile::LauncherDataDirectory()) return *launcher;
    // An AppImage's program runs from its read-only mount: the game folder is the one holding the .AppImage file.
    if (const auto& appImage = RuntimeConfigFile::AppImageDirectory()) return *appImage;
    const fs::path engine = EngineDirectory();
    return engine.filename() == "engine" ? engine.parent_path() : engine;
#endif
}

bool Ready() {
#if defined(_WIN32)
    // A "game" folder next to the program needs no questions, and wins over the saved folder.
    if (const fs::path beside = Find(EngineDirectory() / "game"); !beside.empty() && Problem(beside).empty()) {
        if (RuntimeConfigFile::DvdRoot().empty()) {
            RuntimeConfigFile::SetDvdRoot(beside);
        } else {
            RuntimeConfigFile::UseDvdRootForThisRun(beside);
        }
        return true;
    }
#endif
    fs::path configured = Find(RuntimeConfigFile::ResolvedDvdRoot());
    if (configured.empty()) {
        // The download's own Disc/DATA (set up earlier).
        if (const fs::path own = Find(GameRoot() / "Disc" / "DATA"); !own.empty() && Problem(own).empty()) {
            SaveDvdRoot(own);
            configured = own;
        }
    }
    return !configured.empty() && Problem(configured).empty();
}

std::string Describe() {
    const fs::path configured = Find(RuntimeConfigFile::ResolvedDvdRoot());
    if (!configured.empty()) {
        const std::string problem = Problem(configured);
        if (problem.empty()) return "Metroid: Other M (R3OE01) in " + RuntimeConfigFile::PathToUtf8(configured) + ".";
        return RuntimeConfigFile::PathToUtf8(configured) + ": " + problem;
    }
#if defined(__ANDROID__)
    return AndroidSetUpText();
#else
    return "Not set up yet: choose the folder that holds your disc image (USA, R3OE01, revision 0 or 1). An .rvz is "
           "read directly; an .iso, .wia, .gcz, .ciso or .wbfs through Dolphin's DolphinTool, once. Or a folder "
           "Dolphin's Extract Entire Disc made.";
#endif
}

bool IsImage(const fs::path& p) {
    const std::string ext = Lower(RuntimeConfigFile::PathToUtf8(p.extension()));
    return ext == ".iso" || ext == ".ciso" || ext == ".wbfs" || ext == ".rvz" || ext == ".wia" || ext == ".gcz";
}

bool HasDolphinTool() { return FindDolphinTool().has_value(); }

bool ReadsItself(const fs::path& image) {
    RvzImage::Info info;
    std::string why;
    return RvzImage::Check(RvzImage::Source{image}, info, why) == RvzImage::Kind::Readable;
}

FolderContents Scan(const fs::path& folder) {
    FolderContents out;
    out.extracted = Find(folder);
    out.dolphinTool = DolphinToolIn(folder);
    std::error_code ec;
    std::vector<std::pair<uintmax_t, fs::path>> images;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entryEc;
        if (it->is_regular_file(entryEc) && IsImage(it->path())) images.emplace_back(it->file_size(entryEc), it->path());
    }
    std::sort(images.begin(), images.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (auto& [size, path] : images) {
        out.readsItself.push_back(ReadsItself(path));
        out.images.push_back(std::move(path));
    }
    return out;
}

void StartSetUp(const fs::path& source) {
    {
        std::lock_guard lock(g_mutex);
        if (g_status.running) return;
        g_status = SetUpStatus{};
        g_status.running = true;
        g_status.source = RuntimeConfigFile::PathToUtf8(source.filename().empty() ? source.parent_path().filename()
                                                                                    : source.filename());
        g_finishedRoot.clear();
        g_staging.clear();
        g_fraction = -1.0f;
        g_expectedBytes = 0;
        g_started = Clock::now();
        g_nextMeasure = g_started;
    }
    std::error_code ec;
    if (fs::is_directory(source, ec)) {
        // An extracted game: used where it is.
        const fs::path found = Find(source);
        const std::string problem = found.empty() ? Problem(source) : Problem(found);
        if (problem.empty()) Finish(true, "The game's files in " + RuntimeConfigFile::PathToUtf8(found) + " are used.", found);
        else Finish(false, problem, {});
        return;
    }
    std::thread([source] {
        const std::string problem = SetUpFromImage(source);
        if (problem.empty()) {
            Finish(true, "Set up from " + RuntimeConfigFile::PathToUtf8(source.filename()) + ". You can delete the image now.",
                   GameRoot() / "Disc" / "DATA");
        } else {
            Finish(false, problem, {});
        }
    }).detach();
}

#if defined(__ANDROID__)
void StartSetUpFromDocument(const std::string& uri, const std::string& name) {
    const std::string shown = name.empty() ? std::string("the picked file") : name;
    {
        std::lock_guard lock(g_mutex);
        if (g_status.running) return;
        g_status = SetUpStatus{};
        g_status.running = true;
        g_status.source = shown;
        g_finishedRoot.clear();
        g_staging.clear();
        g_fraction = -1.0f;
        g_expectedBytes = 0;
        g_started = Clock::now();
        g_nextMeasure = g_started;
    }
    // Opened here, on the start screen's thread (Java's), and read on the worker. Only an .rvz: the app carries no
    // console key for the other (encrypted) formats.
    const int fd = AndroidBridge::OpenDocument(uri);
    if (fd < 0) {
        Finish(false, shown + " could not be opened.", {});
        return;
    }
    RvzImage::Info info;
    std::string why;
    if (RvzImage::Check(RvzImage::Source{{}, fd}, info, why) != RvzImage::Kind::Readable) {
        close(fd);
        Finish(false, shown + (why.empty() ? std::string(" isn't an .rvz") : " is " + why) + ". " + AndroidSetUpText(), {});
        return;
    }
    std::thread([fd, shown] {
        const std::string problem = SetUpFromRvz(RvzImage::Source{{}, fd}, shown, "the picked file " + shown);
        close(fd);
        if (problem.empty()) Finish(true, "Set up from " + shown + ". You can delete the image now.", GameRoot() / "Disc" / "DATA");
        else Finish(false, problem, {});
    }).detach();
}
#endif

SetUpStatus Progress() {
    std::lock_guard lock(g_mutex);
    if (g_status.finished && !g_finishedRoot.empty()) {
        SaveDvdRoot(g_finishedRoot);
        g_finishedRoot.clear();
    }
    if (g_status.running) {
        g_status.seconds = std::chrono::duration<double>(Clock::now() - g_started).count();
        // DolphinTool says nothing while it works (-q): what it wrote so far against what the disc's file table lists,
        // measured twice a second.
        if (!g_staging.empty() && Clock::now() >= g_nextMeasure) {
            g_nextMeasure = Clock::now() + std::chrono::milliseconds(500);
            if (g_expectedBytes == 0) g_expectedBytes = FstFileBytes(g_staging / "sys" / "fst.bin");
            if (g_expectedBytes > 0)
                g_fraction = std::min(1.0f, float(double(FolderBytes(g_staging / "files")) / double(g_expectedBytes)));
        }
        g_status.fraction = g_fraction.load();
    }
    return g_status;
}

void TakeFinished() {
    std::lock_guard lock(g_mutex);
    g_status.finished = false;
}

std::vector<std::pair<std::string, fs::path>> Places() {
    std::vector<std::pair<std::string, fs::path>> places;
    std::error_code ec;
    const auto add = [&](const std::string& name, const fs::path& path) {
        if (!path.empty() && fs::is_directory(path, ec)) places.emplace_back(name, path);
    };
    add("This game's folder", GameRoot());
    // The system's own user folders (moved ones too: OneDrive's Desktop on Windows, XDG's on Linux).
    const auto user = [&](const char* name, SDL_Folder folder) {
        if (const char* path = SDL_GetUserFolder(folder); path != nullptr && *path) {
            fs::path dir = RuntimeConfigFile::PathFromUtf8(path);
            if (!dir.has_filename()) dir = dir.parent_path();
            add(name, dir);
        }
    };
#if !defined(_WIN32)
    user("Home", SDL_FOLDER_HOME);
#endif
    user("Downloads", SDL_FOLDER_DOWNLOADS);
    user("Desktop", SDL_FOLDER_DESKTOP);
    user("Documents", SDL_FOLDER_DOCUMENTS);
#if defined(_WIN32)
    const DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((drives & (1u << i)) == 0) continue;
        const std::string root = std::string(1, char('A' + i)) + ":\\";
        add("Drive " + root, fs::path(root));
    }
#else
    if (const char* homeText = std::getenv("HOME"); homeText != nullptr && *homeText)
        add("Emulation: Wii games (EmuDeck)", fs::path(homeText) / "Emulation" / "roms" / "wii");
    // SD cards and USB drives: /run/media/<card> (older SteamOS), /run/media/<user>/<card> (newer and desktops).
    for (const char* mounts : {"/run/media", "/media"}) {
        const char* user = std::getenv("USER");
        for (fs::directory_iterator it(mounts, ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_directory(ec)) continue;
            if (user != nullptr && it->path().filename() == user) {
                std::error_code inner;
                for (fs::directory_iterator card(it->path(), inner), cardEnd; !inner && card != cardEnd; card.increment(inner))
                    if (card->is_directory(inner)) add("Drive: " + RuntimeConfigFile::PathToUtf8(card->path().filename()), card->path());
            } else {
                add("Drive: " + RuntimeConfigFile::PathToUtf8(it->path().filename()), it->path());
            }
        }
        ec.clear();
    }
    add("The whole system (/)", fs::path("/"));
#endif
    return places;
}

} // namespace GameFolder
