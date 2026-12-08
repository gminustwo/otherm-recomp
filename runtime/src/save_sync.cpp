// Save sync with the player's own save server (save_sync.h): the port's side of the recomp-saves engine
// (save_sync/recomp_saves_sync.h, which documents each call).
#include "save_sync.h"

#include "det_clock.h"
#include "dolphin_import.h"
#include "game_folder.h"
#include "nand_path.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "updater.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
extern char** environ;
#endif

const char* OthermAreaRegionNow();  // hle/otherm_area.cpp

namespace SaveSync {
namespace {

namespace fs = std::filesystem;

// The server's name for the game, and its save set.
constexpr const char* kGame = "otherm";
// Not the game's save: the NAND layer's scratch copies (nand_async.cpp SafeTempPathFor, nand_api.cpp NANDMove's
// cross-mount folder), and banner.bin, which the game writes again at every boot, the same on every device.
const std::vector<std::string> kSkip = {"*.nandsafe.tmp", "*.nandmove-*", "banner.bin"};

std::atomic<bool> g_on{false};
std::string g_saveDirKey;  // the save folder as IsSaveFile compares it; set before g_on
bool g_started = false;

// A path for comparing: generic separators, and on Windows in lower case (its paths are not case sensitive).
std::string Key(const fs::path& path) {
    const auto generic = path.lexically_normal().generic_u8string();
    std::string text(generic.begin(), generic.end());
#if defined(_WIN32)
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return char(std::tolower(c)); });
#endif
    return text;
}

// Test runs keep sync off: deterministic runs, scripted input, test switches and state drivers
// (RECOMP_SAVES_OFF=0 turns it on in one, to test sync itself).
std::string TestSwitch() {
    if (DetClock::Enabled()) return "OTHERM_DETERMINISTIC";
    std::vector<std::string> names;
#if defined(_WIN32)
    if (LPCH block = ::GetEnvironmentStringsA()) {
        for (LPCH entry = block; *entry != '\0'; entry += std::strlen(entry) + 1) {
            const char* eq = std::strchr(entry + 1, '=');  // (entries such as "=C:=C:\..." start with '=')
            names.emplace_back(entry, eq != nullptr ? size_t(eq - entry) : std::strlen(entry));
        }
        ::FreeEnvironmentStringsA(block);
    }
#else
    for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
        const char* eq = std::strchr(*entry, '=');
        names.emplace_back(*entry, eq != nullptr ? size_t(eq - *entry) : std::strlen(*entry));
    }
#endif
    for (const std::string& name : names) {
        const bool script = name.rfind("OTHERM_", 0) == 0 && name.size() > 6 && name.compare(name.size() - 6, 6, "SCRIPT") == 0;
        if (name.rfind("OTHERM_TEST_", 0) == 0 || script || name == "OTHERM_SELFTEST" || name == "OTHERM_UPDATE_TEST_URL" ||
            name == "OTHERM_STATE_AT" || name == "OTHERM_STATE_FILE")
            return name;
    }
    return {};
}

}  // namespace

void Start() {
    if (g_started || !GameFolder::Ready()) return;
    g_started = true;
    const fs::path user = RuntimeConfigFile::ApplicationDataDirectory();
    std::error_code ec;
    if (!fs::exists(user / "save_server.json", ec)) return;  // off: nothing of it anywhere
    if (const std::string test = TestSwitch(); !test.empty()) {
        const char* off = std::getenv("RECOMP_SAVES_OFF");
        if (off == nullptr || std::strcmp(off, "0") != 0) {
            RT_LOGF(RT_TAG_RUNTIME, "[sync] off in a test run (%s)\n", test.c_str());
            return;
        }
    }
    const fs::path saveDir = RuntimeNandPath::DiscoverNandRootPath() / "title" / "00010000" / DolphinImport::TitleFolder() / "data";
    recomp_saves::SyncSetup setup;
    setup.game = kGame;
    setup.set = "saves";
    setup.userDir = RuntimeConfigFile::PathToUtf8(user);
    setup.saveDir = RuntimeConfigFile::PathToUtf8(saveDir);
    setup.skip = kSkip;
    const std::string version = Updater::Current();
    setup.portVersion = "Other M Recompiled " + (version.empty() ? std::string("dev") : version);
    setup.note = [] { return std::string(OthermAreaRegionNow()); };
    setup.log = [](const std::string& line) { RT_LOGF(RT_TAG_RUNTIME, "[sync] %s\n", line.c_str()); };
    g_saveDirKey = Key(saveDir) + "/";
    if (recomp_saves::start(setup)) g_on.store(true, std::memory_order_release);
}

void BeforeBoot() {
    Start();  // (the start screen set the game up just now)
    recomp_saves::beforeBoot();
}

void Finish() { recomp_saves::finish(); }

bool IsSaveFile(const fs::path& hostPath) {
    if (!g_on.load(std::memory_order_acquire) || hostPath.empty()) return false;
    const std::string path = Key(hostPath);
    if (path.size() <= g_saveDirKey.size() || path.compare(0, g_saveDirKey.size(), g_saveDirKey) != 0) return false;
    const std::string relative = path.substr(g_saveDirKey.size());
    return std::none_of(kSkip.begin(), kSkip.end(), [&](const std::string& pattern) { return recomp_saves::wildcardMatch(pattern, relative); });
}

WriteScope::WriteScope(bool saveFile) : m_on(saveFile) {
    if (m_on) recomp_saves::writeBegin();
}

WriteScope::~WriteScope() {
    if (m_on) recomp_saves::writeEnd();
}

recomp_saves::SyncStatus Status() { return recomp_saves::status(); }
void KeepLocal() { recomp_saves::keepLocal(); }
void UseServer() { recomp_saves::useServer(); }
void Retry() { recomp_saves::retry(); }

} // namespace SaveSync
