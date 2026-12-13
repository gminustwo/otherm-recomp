#include "cpu_speed.h"

#include "runtime_config.h"
#include "runtime_log.h"

#if defined(__linux__) && !defined(__ANDROID__)
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

// Measured on a Steam Deck OLED: under the default "powersave" governor with the energy preference
// "balance_performance" a busy core ran at 2.41 GHz, under "performance" at 3.48 GHz.
//
// The kernel keeps the energy preference at "performance" after the governor goes back to "powersave", until the next
// boot; putting that back takes root, so it is not done.
namespace CpuSpeed {

#if defined(__linux__) && !defined(__ANDROID__)
namespace {

constexpr const char* kSteamosctl = "/usr/bin/steamosctl";
constexpr const char* kRestoreVariable = "OTHERM_CPU_GOVERNOR_RESTORE";

std::mutex s_mutex;
std::string s_original;  // the governor to put back, while ours is set
std::string s_status = "As SteamOS sets it";

std::string ReadLine(const char* path) {
    std::string line;
    if (FILE* file = std::fopen(path, "r")) {
        char buffer[128];
        if (std::fgets(buffer, sizeof(buffer), file)) line = buffer;
        std::fclose(file);
    }
    while (!line.empty() && (line.back() == '\n' || line.back() == ' ')) line.pop_back();
    return line;
}

std::string Governor() { return ReadLine("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"); }
std::string EnergyPreference() { return ReadLine("/sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference"); }

// steamos-manager sets it for every core. The tool runs without the AppImage's library path.
bool SetGovernor(const std::string& governor) {
    std::vector<char*> environment;
    for (char** entry = environ; *entry; ++entry)
        if (std::strncmp(*entry, "LD_LIBRARY_PATH=", 16) != 0 && std::strncmp(*entry, "LD_PRELOAD=", 11) != 0) environment.push_back(*entry);
    environment.push_back(nullptr);
    const char* arguments[] = {kSteamosctl, "set-cpu-scaling-governor", governor.c_str(), nullptr};
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
    pid_t pid = 0;
    const int error = posix_spawn(&pid, kSteamosctl, &actions, nullptr, const_cast<char* const*>(arguments), environment.data());
    posix_spawn_file_actions_destroy(&actions);
    if (error != 0) {
        RT_LOGF(RT_TAG_RUNTIME, "CPU speed: steamosctl did not start (%s)\n", std::strerror(error));
        return false;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    const bool ok = Governor() == governor;
    if (!ok) RT_LOGF(RT_TAG_RUNTIME, "CPU speed: steamosctl could not set %s (status %d, the governor is %s)\n", governor.c_str(), status, Governor().c_str());
    return ok;
}

void Apply(bool on) {
    const std::string governor = Governor();
    if (on) {
        if (governor == "performance") {
            s_status = s_original.empty() ? "Already at full speed" : "Full speed";
        } else if (SetGovernor("performance")) {
            if (s_original.empty()) s_original = governor;
            s_status = "Full speed";
            RT_LOGF(RT_TAG_RUNTIME, "CPU speed: governor %s -> performance while the game runs (Full CPU speed)\n", governor.c_str());
        } else {
            s_status = "Couldn't change it";
        }
        return;
    }
    if (!s_original.empty() && SetGovernor(s_original)) {
        RT_LOGF(RT_TAG_RUNTIME, "CPU speed: governor back to %s\n", s_original.c_str());
        s_original.clear();
    }
    s_status = "As SteamOS sets it";
}

} // namespace

bool Available() {
    static const bool available = access(kSteamosctl, X_OK) == 0 && !Governor().empty();
    return available;
}

void Start() {
    const std::string governor = Governor(), preference = EnergyPreference();
    if (!governor.empty()) {
        RT_LOGF(RT_TAG_RUNTIME, "CPU policy: governor %s, energy preference %s%s\n", governor.c_str(),
                preference.empty() ? "-" : preference.c_str(), Available() ? " (SteamOS)" : "");
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    if (const char* handed = std::getenv(kRestoreVariable); handed != nullptr && *handed != '\0') {
        s_original = handed;  // from before a restart
        unsetenv(kRestoreVariable);
    }
    if (!Available()) return;
    std::atexit([] { Restore(); });
    Apply(RuntimeConfigFile::FullCpuSpeed());
}

void SetEnabled(bool on) {
    RuntimeConfigFile::SetFullCpuSpeed(on);
    if (!Available()) return;
    std::lock_guard<std::mutex> lock(s_mutex);
    Apply(on);
}

void Restore(bool forRestart) {
    // A crash handler may run while Options holds the lock: give up then rather than hang.
    std::unique_lock<std::mutex> lock(s_mutex, std::try_to_lock);
    if (!lock.owns_lock() || s_original.empty()) return;
    if (forRestart) {
        setenv(kRestoreVariable, s_original.c_str(), 1);
        return;
    }
    SetGovernor(s_original);
    s_original.clear();
}

std::string Status() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_status;
}
#else
bool Available() { return false; }
void Start() {}
void SetEnabled(bool on) { RuntimeConfigFile::SetFullCpuSpeed(on); }
void Restore(bool) {}
std::string Status() { return {}; }
#endif

} // namespace CpuSpeed
