#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <array>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <mutex>
#include <unordered_map>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <crtdbg.h>
#include <windows.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <dbghelp.h>
#else
#include <signal.h>
#if defined(__x86_64__)
// Only the x86 POSIX fault path inspects ucontext_t to recover the page-fault
// write bit. macOS exposes the signal-handler context through sys/ucontext.h;
// avoid ucontext.h itself because its deprecated user-context APIs require
// _XOPEN_SOURCE. The arm64 handler does not inspect a host context at all.
#if defined(__APPLE__)
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#endif
#include <unistd.h>
#endif
#if defined(__ANDROID__)
#include <android/log.h>
#include <sys/system_properties.h>
#include <SDL3/SDL_hints.h>
#include "android_bridge.h"
#endif

#include "frame_input.h"
#include "det_clock.h"
#include "game_folder.h"
#include "log_privacy.h"
#include "memory_report.h"
#include "mod_runtime.h"
#include "mod_install.h"
#include "hd_movie.h"
#include "disc_image.h"
#include "abi_bridge.h"
#include "guest_flat_memory.h"
#include "gx_guest_write.h"
#include "memory.h"
#include "system_bridge.h"
#include "ppc_runtime.h"
#include "aurora_events.h"
#include "display_settings.h"
#include "dolphin_import.h"
#include "graphics_info.h"
#include "vulkan_probe.h"
#include "cpu_speed.h"
#include "tray_icon.h"
#include "discord_presence.h"
#include "button_icons.h"
#include "wii_remote_input.h"
#include "fiber_manager.h"
#include "hle_stubs.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "save_sync.h"
#include "platform/host_platform.h"
#include "runtime_product.h"
#include "recomp_mod_loader.h"
#include <aurora/aurora.h>
#include <aurora/gfx.h>
#include <dolphin/gx/GXAurora.h>
#include <dolphin/vi.h>

// Defined in `runtime/src/hle/vi.cpp` (used by GX/VI HLE).
extern std::atomic_bool g_auroraFrameActive;
extern std::atomic_bool g_gamePausedForMenu;  // vi.cpp RunPausedFrames: Options holds the game
extern "C" int g_gxFrameCount;
extern "C" void InitializeDataSections();  // game_image.cpp
extern "C" bool IsDataSectionsInitialized();
extern "C" const char* GameImageProblem();
extern "C" const char* DVDResolveHostPathForTest(const char* dvdPath);
bool OS_HLE_InterruptsEnabled() noexcept;
void OthermBloomApply();  // hle/otherm_bloom.cpp: Options > Display > Bloom's code tap
void OthermLanguageApply();  // hle/otherm_language.cpp: the language taps, before the game loads its fonts
bool OthermLanguageSelfCheck();

namespace {

// Defined below, beside the fatal-log machinery.
std::string FormatHostStackTrace(unsigned framesToSkip = 0);

void ServiceGuestTimingDuringAuroraFrameWait() {
    // Aurora can block inside FIFO drains before control returns to GX HLE, for as long as a
    // whole display period. Keep VI retraces, alarms and audio moving at wall-clock cadence here
    // while still suppressing guest rescheduling and recursive Aurora work. Not while Options pauses the game.
    if (g_gamePausedForMenu.load(std::memory_order_acquire)) return;
    VI_HLE_ProcessRetracesDeferred(8);
    OS_HLE_ProcessAlarmsDeferred(8);
    Audio_HLE_PollDeferred();
}

#if defined(_WIN32)
int __cdecl WindowsCrtReportHook(int reportType, char* message, int* returnValue) {
    if (returnValue) {
        *returnValue = 0;
    }

    RT_LOG(RT_TAG_RUNTIME) << "CRT report type=" << reportType;
    if (message) {
        std::cerr << ": " << message;
    } else {
        std::cerr << '\n';
    }

    RT_LOG(RT_TAG_RUNTIME) << "CRT report stack:\n" << FormatHostStackTrace(1);
    std::cerr.flush();
    return TRUE;
}

void ConfigureWindowsFatalDialogBehavior() {
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportHook(WindowsCrtReportHook);
}

// A busy PC (browsers, launchers, sync and antivirus tools) delays the game's threads when they wake
// for a frame, which shows as dropped frames at 60. Run above normal priority, and opt out of
// Windows' power throttling (EcoQoS), which can slow the process down and coarsen its timers.
std::string g_cpuSetNote;
void RaiseWindowsProcessPriority() {
    if (!::SetPriorityClass(::GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS)) {
        RT_LOG(RT_TAG_RUNTIME) << "SetPriorityClass failed: " << ::GetLastError() << std::endl;
    }
    struct PowerThrottlingState {
        ULONG Version;
        ULONG ControlMask;
        ULONG StateMask;
    };
    constexpr int kProcessPowerThrottling = 4;  // PROCESS_INFORMATION_CLASS::ProcessPowerThrottling
    constexpr ULONG kExecutionSpeed = 0x1, kIgnoreTimerResolution = 0x4;
    using SetProcessInformationFn = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
    const auto setInfo = reinterpret_cast<SetProcessInformationFn>(
        reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation")));
    if (setInfo != nullptr) {
        PowerThrottlingState state{1, kExecutionSpeed | kIgnoreTimerResolution, 0};
        if (!setInfo(::GetCurrentProcess(), kProcessPowerThrottling, &state, sizeof(state))) {
            state.ControlMask = kExecutionSpeed;  // before Windows 11 the timer flag is unknown
            setInfo(::GetCurrentProcess(), kProcessPowerThrottling, &state, sizeof(state));
        }
    }
    // Hybrid CPUs (Intel 12th gen and later): keep the game on its performance cores. On an i5-13400F the
    // game thread now and then landed on an efficiency core, where a frame's GX work took 9-12 ms instead of
    // 3, enough to miss frames at 60 and most inserted frames at 120-240 FPS.
    using GetCpuSetsFn = BOOL(WINAPI*)(PSYSTEM_CPU_SET_INFORMATION, ULONG, PULONG, HANDLE, ULONG);
    using SetDefaultCpuSetsFn = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);
    HMODULE kernel = ::GetModuleHandleW(L"kernel32.dll");
    const auto getCpuSets = reinterpret_cast<GetCpuSetsFn>(reinterpret_cast<void*>(::GetProcAddress(kernel, "GetSystemCpuSetInformation")));
    const auto setDefaultCpuSets =
        reinterpret_cast<SetDefaultCpuSetsFn>(reinterpret_cast<void*>(::GetProcAddress(kernel, "SetProcessDefaultCpuSets")));
    ULONG length = 0;
    if (getCpuSets && setDefaultCpuSets) getCpuSets(nullptr, 0, &length, ::GetCurrentProcess(), 0);
    std::vector<uint8_t> buffer(length);
    if (length && getCpuSets(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), length, &length,
                             ::GetCurrentProcess(), 0)) {
        std::vector<std::pair<ULONG, BYTE>> sets;  // id, efficiency class (higher = faster)
        for (size_t at = 0; at + sizeof(SYSTEM_CPU_SET_INFORMATION) <= length;) {
            const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + at);
            if (info->Size == 0) break;
            if (info->Type == CpuSetInformation) sets.emplace_back(info->CpuSet.Id, info->CpuSet.EfficiencyClass);
            at += info->Size;
        }
        BYTE fastest = 0;
        for (const auto& [id, cls] : sets) fastest = std::max(fastest, cls);
        std::vector<ULONG> fast;
        for (const auto& [id, cls] : sets)
            if (cls == fastest) fast.push_back(id);
        if (!fast.empty() && fast.size() < sets.size() && fast.size() >= 4 &&
            setDefaultCpuSets(::GetCurrentProcess(), fast.data(), static_cast<ULONG>(fast.size()))) {
            g_cpuSetNote = "hybrid CPU: the game runs on its " + std::to_string(fast.size()) + " performance threads (of " +
                           std::to_string(sets.size()) + ")";  // logged once logging is up
        }
    }
}

class WindowsTimerResolutionGuard {
public:
    WindowsTimerResolutionGuard() {
        RaiseWindowsProcessPriority();
        const MMRESULT result = ::timeBeginPeriod(1);
        if (result == TIMERR_NOERROR) {
            armed_ = true;
        } else {
            RT_LOG(RT_TAG_RUNTIME) << "timeBeginPeriod(1) failed: " << result << std::endl;
        }
    }

    ~WindowsTimerResolutionGuard() {
        if (armed_) {
            ::timeEndPeriod(1);
        }
    }

    WindowsTimerResolutionGuard(const WindowsTimerResolutionGuard&) = delete;
    WindowsTimerResolutionGuard& operator=(const WindowsTimerResolutionGuard&) = delete;

private:
    bool armed_ = false;
};
#endif
} // namespace

namespace {

std::string g_lastEntryLabel;
std::atomic_bool g_auroraInitialized{false};
std::atomic_flag g_abortSignalHandled = ATOMIC_FLAG_INIT;
std::atomic_bool g_fatalErrorReported{false};
std::atomic_bool g_fatalPopupShown{false};
std::atomic<int> g_lastExitCode{0};
std::atomic_bool g_exitCodeSet{false};

// Every line of the session log starts with the clock time and the seconds since the start ("17:35:30.123 +12.345"),
// to line it up with a screen recording or "at 3:15" in a report.
const auto g_sessionStart = std::chrono::steady_clock::now();

double SessionSeconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_sessionStart).count();
}

std::string SessionLinePrefix() {
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    char text[48];
    std::snprintf(text, sizeof(text), "%02d:%02d:%02d.%03d +%.3f ", local.tm_hour, local.tm_min, local.tm_sec,
                  static_cast<int>(ms), SessionSeconds());
    return text;
}

// Waiting until the writers have written everything (at exit, in a crash handler): a numbered mark line goes down
// both pipes and each writer notes it instead of writing it. Never ask whether a pipe is empty: on Windows,
// PeekNamedPipe waits behind the writer's pending read and the program hangs at exit.
constexpr std::string_view kMarkPrefix = "\x1E" "log-mark ";
std::mutex g_markMutex;
std::condition_variable g_markSeen;
uint64_t g_marksSeen[2] = {0, 0};  // stdout's writer, stderr's
std::atomic<uint64_t> g_nextMark{0};

struct ProcessTranscriptState {
    bool enabled = false;
    std::filesystem::path path;
    std::ofstream file;
    std::mutex fileMutex;
    std::atomic_bool initialized{false};
    int savedStdoutFd = -1;
    int savedStderrFd = -1;
    int stdoutPipeReadFd = -1;
    int stdoutPipeWriteFd = -1;
    int stderrPipeReadFd = -1;
    int stderrPipeWriteFd = -1;
    std::thread stdoutThread;
    std::thread stderrThread;
};

std::filesystem::path GetDefaultRuntimeLogDirectory() {
    return RuntimeConfigFile::ApplicationDataDirectory() / "Logs";
}

// The newest 9 run folders stay (this run's makes 10), so a later start never removes the log of the session with
// the problem until nine more have come; anything else in the Logs root (files from older schemes) goes once it is
// older than four days.
void PruneOldRunLogs(const std::filesystem::path& logRoot) {
    constexpr auto kRetention = std::chrono::hours(24 * 4);
    constexpr size_t kKeepRuns = 9;

    std::error_code ec;
    const auto now = std::filesystem::file_time_type::clock::now();
    std::vector<std::pair<unsigned long long, std::filesystem::path>> runs;
    for (const auto& entry : std::filesystem::directory_iterator(logRoot, ec)) {
        std::error_code entryEc;
        const std::string name = entry.path().filename().string();
        if (entry.is_directory(entryEc) && name.rfind("base_", 0) == 0) {
            runs.emplace_back(std::strtoull(name.c_str() + 5, nullptr, 10), entry.path());
            continue;
        }
        const auto writeTime = std::filesystem::last_write_time(entry.path(), entryEc);
        if (entryEc) {
            continue;
        }
        if (now - writeTime > kRetention) {
            std::filesystem::remove_all(entry.path(), entryEc);
        }
    }
    std::sort(runs.begin(), runs.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = kKeepRuns; i < runs.size(); ++i) {
        std::error_code entryEc;
        std::filesystem::remove_all(runs[i].second, entryEc);
    }
}

// Logs/<product>_<epochSeconds>_pid<pid>/ - one folder per run. The console
// transcript and every crash artifact for the run land in here, so "zip this
// folder" is a complete diagnostic. Created lazily so even a crash before
// transcript setup still has somewhere to write.
const std::filesystem::path& GetRunLogDirectory() {
    static const std::filesystem::path runDirectory = [] {
        const std::filesystem::path logRoot = GetDefaultRuntimeLogDirectory();

        std::error_code ec;
        std::filesystem::create_directories(logRoot, ec);
        PruneOldRunLogs(logRoot);

#if defined(_WIN32)
        const unsigned long pid = ::GetCurrentProcessId();
#else
        const auto pid = static_cast<unsigned long>(::getpid());
#endif
        const auto now = std::chrono::system_clock::now();
        const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();

        std::ostringstream name;
        name << "base_" << secs << "_pid" << pid;  // the README and the bug report form name this folder
        const std::filesystem::path directory = logRoot / name.str();
        std::filesystem::create_directories(directory, ec);
        return directory;
    }();
    return runDirectory;
}

ProcessTranscriptState& GetProcessTranscriptState() {
    static ProcessTranscriptState state;
    return state;
}

// Past kLogCap the file takes only the lines that matter most (GitHub's attachment limit is 25 MB): errors, crashes,
// freezes and the last line, after one line that says so.
constexpr uint64_t kLogCap = 10ull << 20;
uint64_t g_logBytes = 0;  // under the state's fileMutex

bool KeptPastCap(std::string_view line) {
    static constexpr std::string_view kKeep[] = {"rror", "ERROR", "rash", "atal", "FATAL", "xception", "freeze",
                                                 "stall ", "session ended", "previous run", "WARNING", "ailed", "lost"};
    for (const std::string_view key : kKeep) {
        if (line.find(key) != std::string_view::npos) return true;
    }
    return false;
}

void WriteProcessTranscriptChunk(ProcessTranscriptState& state, const char* data, size_t size) {
    if (!state.enabled || !state.file || size == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(state.fileMutex);
    if (g_logBytes < kLogCap) {
        g_logBytes += size;
        state.file.write(data, static_cast<std::streamsize>(size));
        if (g_logBytes >= kLogCap) {
            const std::string note = SessionLinePrefix() +
                                     "[runtime] the log reached 10 MB: from here on only errors, crashes, freezes and its "
                                     "last line are written\n";
            state.file.write(note.data(), static_cast<std::streamsize>(note.size()));
        }
    } else {
        const std::string_view text(data, size);
        for (size_t start = 0, end; start < text.size(); start = end + 1) {
            end = text.find('\n', start);
            if (end == std::string_view::npos) end = text.size();
            const std::string_view line = text.substr(start, end - start);
            if (!KeptPastCap(line)) continue;
            state.file.write(line.data(), static_cast<std::streamsize>(line.size()));
            state.file.put('\n');
        }
    }
    state.file.flush();
}

// One writer per pipe (index 0 stdout, 1 stderr). Whole lines only, so the two pipes never split each other's lines;
// each gets the time prefix in the file and goes unchanged to wherever the stream went before (test scripts,
// RecompLauncher). Mark lines are noted, not written.
void PumpTranscriptPipe(ProcessTranscriptState& state, int readFd, int mirrorFd, int index) {
    std::array<char, 4096> buffer{};
    // The home folder never reaches the log, nor wherever stderr went before (log_privacy.h).
    LogPrivacy::StreamFilter privacy;
    std::string pending;  // the start of a line whose end has not come yet
    const auto mirror = [mirrorFd](std::string_view text) {
        if (mirrorFd < 0) return;
        size_t offset = 0;
        while (offset < text.size()) {
#if defined(_WIN32)
            const int written = _write(mirrorFd, text.data() + offset, static_cast<unsigned int>(text.size() - offset));
#else
            const ssize_t written = ::write(mirrorFd, text.data() + offset, text.size() - offset);
#endif
            if (written <= 0) {
                break;
            }
            offset += static_cast<size_t>(written);
        }
    };
    const auto pass = [&](const std::string& text, bool flushPartial) {
        pending.append(text);
        std::string file, plain;
        size_t start = 0;
        for (size_t end; (end = pending.find('\n', start)) != std::string::npos || (flushPartial && start < pending.size());
             start = end + 1) {
            if (end == std::string::npos) end = pending.size();
            const std::string_view line(pending.data() + start, end - start);
            if (line.substr(0, kMarkPrefix.size()) == kMarkPrefix) {
                const uint64_t mark = std::strtoull(std::string(line.substr(kMarkPrefix.size())).c_str(), nullptr, 10);
                {
                    std::lock_guard<std::mutex> lock(g_markMutex);
                    g_marksSeen[index] = std::max(g_marksSeen[index], mark);
                }
                g_markSeen.notify_all();
                continue;
            }
            file += SessionLinePrefix();
            file.append(line);
            file += '\n';
            plain.append(line);
            plain += '\n';
#if defined(__ANDROID__)
            // Android sends stderr nowhere: the lines go to logcat too (adb logcat -s OtherM).
            __android_log_write(ANDROID_LOG_INFO, "OtherM", std::string(line).c_str());
#endif
        }
        pending.erase(0, std::min(start, pending.size()));
        mirror(plain);
        WriteProcessTranscriptChunk(state, file.data(), file.size());
    };
    for (;;) {
#if defined(_WIN32)
        const int bytesRead = _read(readFd, buffer.data(), static_cast<unsigned int>(buffer.size()));
#else
        const ssize_t bytesRead = ::read(readFd, buffer.data(), buffer.size());
#endif
        if (bytesRead <= 0) {
            break;
        }
        pass(privacy.Feed(std::string_view(buffer.data(), static_cast<size_t>(bytesRead))), false);
    }
    pass(privacy.Finish(), true);
}

#if defined(_WIN32)
int GetFileDescriptor(FILE* file) {
    return _fileno(file);
}

int DuplicateFileDescriptor(int fd) {
    return _dup(fd);
}

int DuplicateFileDescriptorTo(int sourceFd, int targetFd) {
    return _dup2(sourceFd, targetFd);
}

void CloseFileDescriptor(int fd) {
    _close(fd);
}
#else
int GetFileDescriptor(FILE* file) {
    return fileno(file);
}

int DuplicateFileDescriptor(int fd) {
    return ::dup(fd);
}

int DuplicateFileDescriptorTo(int sourceFd, int targetFd) {
    return ::dup2(sourceFd, targetFd);
}

void CloseFileDescriptor(int fd) {
    ::close(fd);
}
#endif

bool InstallTranscriptPipe(int& outReadFd, int& outWriteFd, int targetFd) {
#if defined(_WIN32)
    int pipeFds[2]{-1, -1};
    if (_pipe(pipeFds, 8192, _O_BINARY) != 0) {
        return false;
    }
#else
    int pipeFds[2]{-1, -1};
    if (::pipe(pipeFds) != 0) {
        return false;
    }
#endif

    outReadFd = pipeFds[0];
    outWriteFd = pipeFds[1];
    if (targetFd == GetFileDescriptor(stdout)) {
        std::fflush(stdout);
    } else if (targetFd == GetFileDescriptor(stderr)) {
        std::fflush(stderr);
    }

    if (DuplicateFileDescriptorTo(outWriteFd, targetFd) < 0) {
        CloseFileDescriptor(outReadFd);
        CloseFileDescriptor(outWriteFd);
        outReadFd = -1;
        outWriteFd = -1;
        return false;
    }
    return true;
}

#if defined(_WIN32)
void AttachParentConsoleForDiagnostics() {
    // GUI-subsystem products get no console and no bound stdout/stderr unless a parent already
    // redirected them (pipe/file: leave alone) or has a console to attach to (bind only the
    // streams still unbound). With no parent console, fall back to NUL rather than leaving
    // _fileno(stdout) == -2, which would stop InitializeProcessTranscript from redirecting into
    // the log file at all.
    const HANDLE outHandle = ::GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE errHandle = ::GetStdHandle(STD_ERROR_HANDLE);
    const bool haveOut = outHandle != nullptr && outHandle != INVALID_HANDLE_VALUE;
    const bool haveErr = errHandle != nullptr && errHandle != INVALID_HANDLE_VALUE;
    if (haveOut && haveErr) {
        return;
    }

    const bool attached =
        ::GetConsoleWindow() != nullptr || ::AttachConsole(ATTACH_PARENT_PROCESS) != 0;
    const char* const sink = attached ? "CONOUT$" : "NUL";
    if (!haveOut) {
        (void)std::freopen(sink, "w", stdout);
    }
    if (!haveErr) {
        (void)std::freopen(sink, "w", stderr);
    }
    std::cout.clear();
    std::cerr.clear();
}
#else
void AttachParentConsoleForDiagnostics() {}
#endif

// The setup writes build-fingerprint.json beside every product executable; its SetupVersion is
// the only version identity the runtime has (products are compiled locally, so nothing is baked
// into the binary). Surface it at the top of the transcript so every attached log self-identifies.
std::string ReadInstalledSetupVersion() {
    const auto directory = RuntimeConfigFile::ExecutableDirectory();
    if (!directory) {
        return {};
    }
    std::ifstream file(*directory / "build-fingerprint.json", std::ios::binary);
    if (!file) {
        return {};
    }
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    constexpr std::string_view kKey = "\"SetupVersion\"";
    const auto keyPos = text.find(kKey);
    if (keyPos == std::string::npos) {
        return {};
    }
    const auto colon = text.find(':', keyPos + kKey.size());
    const auto open = colon == std::string::npos ? std::string::npos : text.find('"', colon + 1);
    const auto close = open == std::string::npos ? std::string::npos : text.find('"', open + 1);
    if (close == std::string::npos) {
        return {};
    }
    return text.substr(open + 1, close - open - 1);
}

void InitializeProcessTranscript(int argc, char** argv) {
    auto& state = GetProcessTranscriptState();
    if (state.initialized.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    const std::filesystem::path path = GetRunLogDirectory() / "console.log";
    state.file.open(path, std::ios::out | std::ios::trunc | std::ios::binary);
    if (!state.file) {
        return;
    }

    state.enabled = true;
    state.path = path;

#if defined(_WIN32)
    const unsigned long pid = ::GetCurrentProcessId();
#else
    const auto pid = static_cast<unsigned long>(::getpid());
#endif

    const std::string setupVersion = ReadInstalledSetupVersion();

    {
        std::lock_guard<std::mutex> lock(state.fileMutex);
        state.file << SessionLinePrefix() << "[runtime] Other M Recompiled "
                   << (setupVersion.empty() ? "version unknown" : setupVersion) << "\n";
        state.file << SessionLinePrefix() << "[runtime] process transcript started\n";
        state.file << SessionLinePrefix() << "[runtime] pid=" << pid << "\n";
        state.file << SessionLinePrefix() << "[runtime] argv=";
        for (int i = 0; i < argc; ++i) {
            if (i != 0) {
                state.file << ' ';
            }
            state.file << LogPrivacy::Hide(argv[i]);
        }
        state.file << "\n";
        state.file.flush();
    }

    state.savedStdoutFd = DuplicateFileDescriptor(GetFileDescriptor(stdout));
    state.savedStderrFd = DuplicateFileDescriptor(GetFileDescriptor(stderr));

    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    auto restoreFailedSetup = [&state]() {
        if (state.savedStdoutFd >= 0) {
            DuplicateFileDescriptorTo(state.savedStdoutFd, GetFileDescriptor(stdout));
        }
        if (state.savedStderrFd >= 0) {
            DuplicateFileDescriptorTo(state.savedStderrFd, GetFileDescriptor(stderr));
        }
        if (state.stdoutPipeReadFd >= 0) {
            CloseFileDescriptor(state.stdoutPipeReadFd);
            state.stdoutPipeReadFd = -1;
        }
        if (state.stdoutPipeWriteFd >= 0) {
            CloseFileDescriptor(state.stdoutPipeWriteFd);
            state.stdoutPipeWriteFd = -1;
        }
        if (state.stderrPipeReadFd >= 0) {
            CloseFileDescriptor(state.stderrPipeReadFd);
            state.stderrPipeReadFd = -1;
        }
        if (state.stderrPipeWriteFd >= 0) {
            CloseFileDescriptor(state.stderrPipeWriteFd);
            state.stderrPipeWriteFd = -1;
        }
        if (state.savedStdoutFd >= 0) {
            CloseFileDescriptor(state.savedStdoutFd);
            state.savedStdoutFd = -1;
        }
        if (state.savedStderrFd >= 0) {
            CloseFileDescriptor(state.savedStderrFd);
            state.savedStderrFd = -1;
        }
        state.enabled = false;
        state.file.close();
    };

    if (!InstallTranscriptPipe(state.stdoutPipeReadFd, state.stdoutPipeWriteFd, GetFileDescriptor(stdout)) ||
        !InstallTranscriptPipe(state.stderrPipeReadFd, state.stderrPipeWriteFd, GetFileDescriptor(stderr))) {
        restoreFailedSetup();
        return;
    }

    state.stdoutThread = std::thread([&state]() {
        PumpTranscriptPipe(state, state.stdoutPipeReadFd, state.savedStdoutFd, 0);
    });
    state.stderrThread = std::thread([&state]() {
        PumpTranscriptPipe(state, state.stderrPipeReadFd, state.savedStderrFd, 1);
    });
}

void ShutdownProcessTranscript() {
    auto& state = GetProcessTranscriptState();
    if (!state.enabled) {
        return;
    }
    EndSessionLog("the game ended");

    std::fflush(stdout);
    std::fflush(stderr);
    std::cout.flush();
    std::cerr.flush();

    if (state.savedStdoutFd >= 0) {
        DuplicateFileDescriptorTo(state.savedStdoutFd, GetFileDescriptor(stdout));
    }
    if (state.savedStderrFd >= 0) {
        DuplicateFileDescriptorTo(state.savedStderrFd, GetFileDescriptor(stderr));
    }

    if (state.stdoutPipeWriteFd >= 0) {
        CloseFileDescriptor(state.stdoutPipeWriteFd);
        state.stdoutPipeWriteFd = -1;
    }
    if (state.stderrPipeWriteFd >= 0) {
        CloseFileDescriptor(state.stderrPipeWriteFd);
        state.stderrPipeWriteFd = -1;
    }

    if (state.stdoutThread.joinable()) {
        state.stdoutThread.join();
    }
    if (state.stderrThread.joinable()) {
        state.stderrThread.join();
    }

    if (state.stdoutPipeReadFd >= 0) {
        CloseFileDescriptor(state.stdoutPipeReadFd);
        state.stdoutPipeReadFd = -1;
    }
    if (state.stderrPipeReadFd >= 0) {
        CloseFileDescriptor(state.stderrPipeReadFd);
        state.stderrPipeReadFd = -1;
    }
    if (state.savedStdoutFd >= 0) {
        CloseFileDescriptor(state.savedStdoutFd);
        state.savedStdoutFd = -1;
    }
    if (state.savedStderrFd >= 0) {
        CloseFileDescriptor(state.savedStderrFd);
        state.savedStderrFd = -1;
    }

    state.file.close();
    state.enabled = false;
}

// The one host stack walker. Every caller - the CRT report hook, the fatal log
// and the stderr crash dump - goes through this, so the log and the console see
// exactly the same frames, including the TranslatedFunctionRegistry fallback for
// addresses DbgHelp cannot name.
std::string FormatHostStackTrace(unsigned framesToSkip) {
#if defined(_WIN32)
    static std::atomic_bool s_symbolsReady{false};
    HANDLE process = GetCurrentProcess();
    if (!s_symbolsReady.load(std::memory_order_acquire)) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        if (SymInitialize(process, nullptr, TRUE)) {
            s_symbolsReady.store(true, std::memory_order_release);
        }
    }
    const bool symbolsReady = s_symbolsReady.load(std::memory_order_acquire);

    void* frames[64]{};
    const USHORT captured = CaptureStackBackTrace(static_cast<DWORD>(framesToSkip),
                                                  static_cast<DWORD>(std::size(frames)), frames, nullptr);
    std::ostringstream out;
    if (captured == 0) {
        out << "[runtime] host stack trace unavailable (CaptureStackBackTrace returned 0)\n";
        return out.str();
    }
    out << "[runtime] host stack trace (most recent call first):\n";
    for (USHORT i = 0; i < captured; ++i) {
        const DWORD64 addr = reinterpret_cast<DWORD64>(frames[i]);
        HMODULE module = nullptr;
        std::string modulePath = "?";
        DWORD64 moduleBase = 0;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(frames[i]),
                               &module) != 0 &&
            module != nullptr) {
            moduleBase = reinterpret_cast<DWORD64>(module);
            std::wstring modulePathBuffer(MAX_PATH, L'\0');
            for (;;) {
                const DWORD length =
                    GetModuleFileNameW(module, modulePathBuffer.data(), static_cast<DWORD>(modulePathBuffer.size()));
                if (length == 0) {
                    break;
                }
                if (length < modulePathBuffer.size()) {
                    modulePathBuffer.resize(length);
                    modulePath = RuntimeConfigFile::PathToUtf8(std::filesystem::path(modulePathBuffer));
                    break;
                }
                // Truncated; retry with a larger buffer up to the extended path limit.
                if (modulePathBuffer.size() >= 32768) {
                    break;
                }
                modulePathBuffer.resize(modulePathBuffer.size() * 2);
            }
        }

        const char* symbolName = "?";
        std::string translatedFuncName;
        uint32_t ppcAddress = 0;
        DWORD64 symbolDisp = 0;
        std::array<char, sizeof(SYMBOL_INFO) + MAX_SYM_NAME> symbolBuffer{};
        auto* symbol = reinterpret_cast<SYMBOL_INFO*>(symbolBuffer.data());
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = MAX_SYM_NAME;
        if (symbolsReady && SymFromAddr(process, addr, &symbolDisp, symbol)) {
            symbolName = symbol->Name;
        } else if (auto info = TranslatedFunctionRegistry::FindByHostAddress(static_cast<uintptr_t>(addr))) {
            // DbgHelp could not name it; the translated-function registry can.
            translatedFuncName = info->name;
            ppcAddress = info->address;
            if (!translatedFuncName.empty()) {
                symbolName = translatedFuncName.c_str();
                symbolDisp = addr - reinterpret_cast<DWORD64>(info->entryPoint);
            }
        }

        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD lineDisp = 0;
        const char* fileName = nullptr;
        DWORD lineNumber = 0;
        if (symbolsReady && SymGetLineFromAddr64(process, addr, &lineDisp, &line)) {
            fileName = line.FileName;
            lineNumber = line.LineNumber;
        }

        out << "  ["
            << std::setw(2) << std::setfill('0') << static_cast<unsigned>(i)
            << std::setfill(' ') << "] "
            << modulePath << "!" << symbolName
            << " + 0x" << std::hex << std::uppercase << symbolDisp
            << " (0x" << addr;
        if (moduleBase != 0) {
            out << ", module+0x" << (addr - moduleBase);
        }
        if (ppcAddress != 0) {
            out << ", PPC:0x" << std::setw(8) << std::setfill('0') << ppcAddress << std::setfill(' ');
        }
        out << std::dec << std::nouppercase;
        if (fileName) {
            out << ", " << fileName << ":" << lineNumber;
        }
        out << ")\n";
    }
    return out.str();
#else
    (void)framesToSkip;
    return {};
#endif
}

void WriteFatalLogImpl(std::string_view reason, std::string_view extraDetails = {},
                       const uint32_t* missingGuestTarget = nullptr) {
    TrayIcon::Remove();  // every fatal path comes through here before the process ends
    CpuSpeed::Restore();
    const std::filesystem::path runDirectory = GetRunLogDirectory();
    std::string fileName = "crash_";
    fileName.append(reason);
    fileName.append(".txt");
    std::ofstream file(runDirectory / fileName, std::ios::out | std::ios::trunc);
    if (!file) {
        return;
    }
    // Written whole at the end, without the home folder (log_privacy.h): stack traces name module paths.
    std::ostringstream out;

    const auto now = std::chrono::system_clock::now();
    const auto nowSecs = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();

    out << "[runtime] fatal log" << std::endl;
    out << "[runtime] reason: " << reason << std::endl;
    out << "[runtime] timestamp(seconds): " << nowSecs << std::endl;
    out << "[runtime] entry: " << (g_lastEntryLabel.empty() ? "<unknown>" : g_lastEntryLabel) << std::endl;
    if (!extraDetails.empty()) {
        out << "[runtime] details: " << extraDetails << std::endl;
    }
    if (missingGuestTarget) {
        out << "[runtime] guest jump target: 0x" << std::hex << std::uppercase
            << *missingGuestTarget << std::dec << std::endl;
    }
    // An out-of-memory stop (a GPU texture that could not be made, GitHub #45) shows here as a full GPU or RAM.
    out << "[runtime] memory: " << MemoryReport::Describe() << std::endl;

    const CpuContext* cpu = TryGetCpuContext();
    if (!cpu) {
        // Exceptions can unwind CpuContextScope before we get here.
        // Fall back to the persistent CPU context snapshot so fatal logs still include registers.
        cpu = &GetPersistentCpuContext();
    }
    if (cpu) {
        SystemBridge::DumpCrashHeuristics(out, cpu, missingGuestTarget);
        SystemBridge::DumpCpuState(out, cpu);
    } else {
        out << "[runtime] CPU context unavailable." << std::endl;
    }

    // Guest memory snapshots so the heap/object state can be walked offline.
    // Written once per process: several fatal paths can fire in sequence
    // (e.g. an exception followed by the exit-code report) and the snapshots
    // are large.
    static std::atomic_bool s_memorySnapshotWritten{false};
    if (!s_memorySnapshotWritten.exchange(true, std::memory_order_acq_rel)) {
        SystemBridge::WriteGuestMemorySnapshot(out, runDirectory / "mem1.bin");
    }

    file << LogPrivacy::Hide(out.str());
    file.flush();
    RT_LOG(RT_TAG_RUNTIME) << "crash artifacts written to "
                           << RuntimeConfigFile::PathToUtf8(runDirectory) << std::endl;
}

void SetRuntimeExitCodeImpl(int code) {
    g_lastExitCode.store(code, std::memory_order_relaxed);
    g_exitCodeSet.store(true, std::memory_order_relaxed);
}

} // namespace

namespace {
std::atomic<bool> g_sessionEnded{false};

std::string SessionLength(double seconds) {
    char text[64];
    const long total = static_cast<long>(seconds);
    if (total >= 3600)
        std::snprintf(text, sizeof(text), "%ld h %02ld min %02ld s", total / 3600, total / 60 % 60, total % 60);
    else if (total >= 60)
        std::snprintf(text, sizeof(text), "%ld min %02ld s", total / 60, total % 60);
    else
        std::snprintf(text, sizeof(text), "%.1f s", seconds);
    return text;
}

// Sends a mark down both pipes and waits until both writers have seen it, so everything written before is in the
// file. Gives up after `timeout` (a crash on a writer's own thread, say).
bool WaitForTranscriptWriters(std::chrono::milliseconds timeout) {
    auto& state = GetProcessTranscriptState();
    if (!state.enabled || state.stdoutPipeWriteFd < 0 || state.stderrPipeWriteFd < 0) return true;
    const uint64_t mark = ++g_nextMark;
    char line[48];
    const int length = std::snprintf(line, sizeof(line), "%.*s%llu\n", static_cast<int>(kMarkPrefix.size()),
                                     kMarkPrefix.data(), static_cast<unsigned long long>(mark));
    std::cout.flush();
    std::cerr.flush();
    std::fwrite(line, 1, static_cast<size_t>(length), stdout);
    std::fflush(stdout);
    std::fwrite(line, 1, static_cast<size_t>(length), stderr);
    std::fflush(stderr);
    std::unique_lock<std::mutex> lock(g_markMutex);
    return g_markSeen.wait_for(lock, timeout, [mark] { return g_marksSeen[0] >= mark && g_marksSeen[1] >= mark; });
}
} // namespace

// The log's last line, once per run, then a wait until the file has everything. A log without it ended in a way the
// game didn't see: the next start says so (LogPreviousRun).
void EndSessionLog(const char* how) {
    if (g_sessionEnded.exchange(true)) return;
    RT_LOGF(RT_TAG_RUNTIME, "session ended after %s: %s\n", SessionLength(SessionSeconds()).c_str(), how);
    WaitForTranscriptWriters(std::chrono::milliseconds(2000));
}

namespace {
// How the run before this one ended, from the end of its log: its "session ended" line, or none (it crashed
// before it could write one, froze and was closed, or was ended from outside: Task Manager, an antivirus, a power cut).
void LogPreviousRun() {
    const std::filesystem::path root = GetDefaultRuntimeLogDirectory(), current = GetRunLogDirectory();
    std::error_code ec;
    std::filesystem::path previous;
    unsigned long long newest = 0;
    for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
        const std::string name = entry.path().filename().string();
        if (!entry.is_directory(ec) || entry.path() == current || name.rfind("base_", 0) != 0) continue;
        const unsigned long long started = std::strtoull(name.c_str() + 5, nullptr, 10);
        if (started >= newest) {
            newest = started;
            previous = entry.path();
        }
    }
    if (previous.empty()) return;
    std::ifstream in(previous / "console.log", std::ios::binary);
    if (!in) return;
    std::string first;
    std::getline(in, first);
    in.clear();
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    in.seekg(std::max<std::streamoff>(0, size - 65536));
    const std::string tail((std::istreambuf_iterator<char>(in)), {});
    std::vector<std::string> lines;
    for (size_t start = 0, end; start < tail.size(); start = end + 1) {
        end = tail.find('\n', start);
        if (end == std::string::npos) end = tail.size();
        std::string line = tail.substr(start, end - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) lines.push_back(std::move(line));
    }
    const std::string folder = previous.filename().string();
    // Logs from before v1.0.6 have neither the times nor the last line.
    if (first.size() < 9 || first[2] != ':' || first[5] != ':') {
        RT_LOGF(RT_TAG_RUNTIME, "previous run (%s): written by an older version, which didn't mark how it ended\n",
                folder.c_str());
        return;
    }
    for (auto it = lines.rbegin(); it != lines.rend() && it - lines.rbegin() < 50; ++it) {
        if (const size_t at = it->find("session ended after "); at != std::string::npos) {
            RT_LOGF(RT_TAG_RUNTIME, "previous run (%s): %s\n", folder.c_str(), it->c_str() + at);
            return;
        }
    }
    RT_LOGF(RT_TAG_RUNTIME,
            "previous run (%s) has no last line: it crashed before it could write one, froze and was closed, or was "
            "ended from outside (Task Manager, an antivirus); its last line: %s\n",
            folder.c_str(), lines.empty() ? "(none)" : lines.back().c_str());
}
} // namespace

namespace {

void DumpHostStackTrace() {
#if defined(_WIN32)
    static std::atomic_flag s_inProgress = ATOMIC_FLAG_INIT;
    if (s_inProgress.test_and_set()) {
        return;
    }
    const std::string trace = FormatHostStackTrace(1);
    std::fputs(trace.c_str(), stderr);
    std::fflush(stderr);
    s_inProgress.clear();
#else
    RT_LOGF(RT_TAG_RUNTIME, "Host stack trace unavailable on this platform\n");
    std::fflush(stderr);
#endif
}

} // namespace

extern "C" void DumpHostStackTraceForRuntimeHelper() {
    DumpHostStackTrace();
}

void MarkFatalErrorReported() {
    g_fatalErrorReported.store(true, std::memory_order_release);
}

void ShowRuntimeFatalPopup(std::string_view category, std::string_view details) noexcept {
    if (g_fatalPopupShown.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    try {
        std::string message;
        message.reserve(category.size() + details.size() + 220);
        message.append("The game stopped because ");
        message.append(category.empty() ? "a fatal error occurred." : category);
        message.append(".\n\n");
        if (details.empty()) {
            message.append("No additional details were available.");
        } else {
            constexpr size_t kMaxPopupDetails = 4096;
            message.append(details.data(), std::min(details.size(), kMaxPopupDetails));
            if (details.size() > kMaxPopupDetails) {
                message.append("\n\n[Additional details were written to the crash log.]");
            }
        }
        message.append("\n\nThe full diagnostic is in the log, in UserData\\Logs beside the program.");
#if defined(_WIN32)
        ::MessageBoxA(nullptr, message.c_str(), "Other M Recompiled - Fatal Error",
                      MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TASKMODAL);
#else
        // The shipped product is Windows-first. Keep non-Windows builds safe
        // and retain the console diagnostic when no native dialog is available.
        RT_LOGF(RT_TAG_RUNTIME, "fatal dialog: %s\n", message.c_str());
#endif
    } catch (...) {
        // Reporting a crash must never throw or mask the original failure.
    }
}

namespace RuntimeCrash {

void WriteCrashArtifacts(std::string_view reason, std::string_view extraDetails,
                         const uint32_t* missingGuestTarget) noexcept {
    try {
        WriteFatalLogImpl(reason, extraDetails, missingGuestTarget);
    } catch (...) {
        // Crash reporting must never mask the original failure.
    }
}

[[noreturn]] void FatalMissingGuestTarget(uint32_t target, CpuContext* cpu) {
    RT_LOG(RT_TAG_RUNTIME) << "InvokeIndirectCpu: target 0x" << std::hex << target
              << " not translated (missing function)" << std::dec << std::endl;
    RT_LOG(RT_TAG_RUNTIME) << "Caller LR = 0x" << std::hex << (cpu ? cpu->lr : 0u)
              << std::dec << std::endl;
    try {
        SystemBridge::DumpCrashHeuristics(std::cerr, cpu, &target);
        SystemBridge::DumpCpuState(cpu);
    } catch (...) {
    }
    std::fflush(stderr);

    std::ostringstream message;
    message << "The game stopped because it tried to execute guest address 0x"
            << std::hex << target
            << ", but that function was not translated or registered.\n\n"
            << "Caller LR: 0x" << (cpu ? cpu->lr : 0u);
    if (target == 0) {
        message << "\n\nA jump to address 0 usually means a virtual call through a bad "
                   "object pointer; the crash log heuristics have details.";
    }
    WriteCrashArtifacts("missing_target", message.str(), &target);
    ShowRuntimeFatalPopup("Missing translated function", message.str());
    MarkFatalErrorReported();
    std::exit(EXIT_FAILURE);
}

} // namespace RuntimeCrash


namespace {

// aurora's last fatal message: aurora aborts right after it, and the crash file (crash_sigabrt.txt) names it, so the
// reason is there even when the session log's last lines are not (GitHub #11 had only the crash file).
char g_lastAuroraFatal[512] = {};

void RuntimeAuroraLogCallback(AuroraLogLevel level, const char* module,
                              const char* message, unsigned int len) {
    const std::string_view moduleView = module != nullptr ? std::string_view(module) : std::string_view{};
    const std::string_view messageView = message != nullptr ? std::string_view(message, len) : std::string_view{};
    std::cerr << "[aurora] [" << static_cast<int>(level) << "] [" << moduleView << "] "
              << messageView << std::endl;
    if (level == LOG_FATAL) {
        std::snprintf(g_lastAuroraFatal, sizeof g_lastAuroraFatal, "aurora %.*s: %.*s",
                      static_cast<int>(moduleView.size()), moduleView.data(), static_cast<int>(messageView.size()),
                      messageView.data());
        ShowRuntimeFatalPopup("Aurora reported a fatal renderer error", messageView);
    }
}

const TranslatedFunctionInfo* ResolveEntry() {
    const auto* entry = TranslatedFunctionRegistry::FindByAddressPtr(kDefaultEntryAddress);
    if (!entry) {
        std::ostringstream oss;
        oss << "No translated function registered at address 0x" << std::hex << kDefaultEntryAddress;
        throw std::runtime_error(oss.str());
    }
    return entry;
}

void SeedCpuContext(CpuContext& cpu) {
    cpu.gpr[1] = 0x81700000u;  /* OTHERM-UNMAPPED */
}

void DumpAccessViolationReport(const Memory::AccessViolation& ex,
                               std::string_view entryLabel) {
    const uint32_t address = ex.address();
    const size_t length = ex.length();
    const CpuContext* cpu = TryGetCpuContext();

    RT_LOG(RT_TAG_RUNTIME) << "===== Memory Access Violation =====" << std::endl;
    RT_LOG(RT_TAG_RUNTIME) << "Reason : " << ex.reason() << std::endl;
    std::cerr << std::hex << std::uppercase;
    RT_LOG(RT_TAG_RUNTIME) << "Address: 0x" << std::setw(8) << std::setfill('0') << address
              << " (+0x" << length << ")" << std::dec << std::setfill(' ') << std::endl;
    RT_LOG(RT_TAG_RUNTIME) << "Entry  : " << (entryLabel.empty() ? "(unknown)" : std::string(entryLabel)) << std::endl;
    RT_LOG(RT_TAG_RUNTIME) << "Mode   : strict (trap on unmapped)" << std::endl;
    RT_LOG(RT_TAG_RUNTIME) << "r1 seed: 0x81700000" << std::endl;  /* OTHERM-UNMAPPED */
    if (cpu) {
        RT_LOG(RT_TAG_RUNTIME) << "CurrentCpuContext: " << cpu << "  r1=0x"
                  << std::hex << std::uppercase << cpu->gpr[1] << std::dec << std::nouppercase << std::endl;
        RT_LOG(RT_TAG_RUNTIME) << "Last recorded PC : 0x" << std::hex << std::uppercase << cpu->pc
                  << std::dec << std::nouppercase << std::endl;
    } else {
        RT_LOG(RT_TAG_RUNTIME) << "CurrentCpuContext: (null)" << std::endl;
    }

    SystemBridge::DumpCpuState(cpu);

    const auto regions = Memory::DescribeRegions();
    if (regions.empty()) {
        RT_LOG(RT_TAG_RUNTIME) << "Memory not initialized; no regions mapped." << std::endl;
        return;
    }

    RT_LOG(RT_TAG_RUNTIME) << "Mapped regions:" << std::endl;
    uint64_t bestDistance = std::numeric_limits<uint64_t>::max();
    std::string bestRegion;
    bool insideRegion = false;

    for (const auto& region : regions) {
        const uint64_t base = region.baseAddress;
        const uint64_t end = base + region.sizeBytes;
        const bool contains = address >= base && address < end;
        if (contains) {
            insideRegion = true;
            bestDistance = 0;
            bestRegion = region.name;
        } else {
            const uint64_t distance = address < base ? base - address : address - end + 1;
            if (distance < bestDistance) {
                bestDistance = distance;
                bestRegion = region.name;
            }
        }

        std::cerr << "  - " << region.name
                  << " 0x" << std::hex << std::setw(8) << std::setfill('0') << region.baseAddress
                  << " .. 0x" << std::setw(8) << (end - 1)
                  << std::dec << std::setfill(' ')
                  << " (" << region.sizeBytes / 1024 << " KiB";
        if (contains) {
            std::cerr << ", <-- access landed here";
        }
        std::cerr << ")" << std::endl;
    }

    if (!bestRegion.empty() && !insideRegion) {
        RT_LOG(RT_TAG_RUNTIME) << "Nearest region: " << bestRegion << " (" << bestDistance << " bytes away)" << std::endl;
    }

    RT_LOG(RT_TAG_RUNTIME) << "Verify that the installed game data and runtime build match." << std::endl;
}

#if defined(_WIN32)
PVOID g_vectoredSehHandle = nullptr;
constexpr DWORD kCppExceptionCodeGcc = 0x20474343; // "GCC" exception code
constexpr DWORD kCppExceptionCodeMsvc = 0xE06D7363;
// AddressSanitizer uses STATUS_FATAL_APP_EXIT when it detects an error and wants to report it.
// We must let ASan's handler run so it can print file/line information.
constexpr DWORD kAsanFatalAppExit = 0x40000015; // STATUS_FATAL_APP_EXIT
LONG ReportFatalSehAndExit(EXCEPTION_POINTERS* info);

void ReportStructuredException(EXCEPTION_POINTERS* info) {
    if (!info || !info->ExceptionRecord) {
        RT_LOG(RT_TAG_RUNTIME) << "Structured exception occurred, but no diagnostic info was captured." << std::endl;
        return;
    }

    const auto* record = info->ExceptionRecord;
    const auto code = record->ExceptionCode;
    std::cerr << std::hex << std::uppercase;
    RT_LOG(RT_TAG_RUNTIME) << "Structured exception 0x" << code;
    if (!g_lastEntryLabel.empty()) {
        std::cerr << " while executing " << g_lastEntryLabel;
    }
    std::cerr << std::dec << std::nouppercase << std::endl;

    const auto faultAddress = reinterpret_cast<uintptr_t>(record->ExceptionAddress);
    std::cerr << std::hex << std::uppercase;
    RT_LOG(RT_TAG_RUNTIME) << "Fault address: 0x" << faultAddress << std::dec << std::nouppercase << std::endl;

    if (code == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
        const auto accessType = record->ExceptionInformation[0];
        const auto accessed = record->ExceptionInformation[1];
        RT_LOG(RT_TAG_RUNTIME) << "Access type: " << (accessType ? "write" : "read")
                  << " at 0x" << std::hex << std::uppercase << accessed << std::dec << std::nouppercase << std::endl;

        // Guardrail: flag raw GX gather pipe touches (0xCC00_8xxx) which must be routed through HLE.
        // Direct stores to this MMIO region (e.g., translated stfs/stb -0x8000(r4) with r4=0xCC010000)
        // will fault on the host. Emit an explicit hint so we know to fix the translation/HLE path instead
        // of chasing generic access violations.
        constexpr uintptr_t kGxGatherLo = 0xCC008000;
        constexpr uintptr_t kGxGatherHi = 0xCC009000; // one page past the 0x100-byte gather range for clarity
        if (accessed >= kGxGatherLo && accessed < kGxGatherHi) {
            RT_LOG(RT_TAG_RUNTIME) << "HINT: guest attempted a direct GX gather pipe write (0xCC00_8xxx)." << std::endl;
            RT_LOG(RT_TAG_RUNTIME) << "      These must go through GX_HLE_FIFO_Write*; check the translated function for" << std::endl;
            RT_LOG(RT_TAG_RUNTIME) << "      literal stores to -0x8000(r4) after lis r4,0xCC01 and route them via HLE." << std::endl;
        }
    }

#if defined(_M_X64) || defined(__x86_64__)
    const auto rip = info->ContextRecord ? info->ContextRecord->Rip : 0;
    const auto rsp = info->ContextRecord ? info->ContextRecord->Rsp : 0;
    std::cerr << std::hex << std::uppercase;
    RT_LOG(RT_TAG_RUNTIME) << "RIP=0x" << rip << " RSP=0x" << rsp << std::dec << std::nouppercase << std::endl;
#elif defined(_M_IX86)
    const auto eip = info->ContextRecord ? info->ContextRecord->Eip : 0;
    const auto esp = info->ContextRecord ? info->ContextRecord->Esp : 0;
    std::cerr << std::hex << std::uppercase;
    RT_LOG(RT_TAG_RUNTIME) << "EIP=0x" << eip << " ESP=0x" << esp << std::dec << std::nouppercase << std::endl;
#endif

    // Always dump CPU state on crash.
    RT_LOG(RT_TAG_RUNTIME) << "===== DUMPING CPU STATE =====" << std::endl;
    SystemBridge::DumpCpuState(TryGetCpuContext());
    std::cerr.flush();

    RT_LOG(RT_TAG_RUNTIME) << "Enable /DEBUG builds or capture a dump for full stack details." << std::endl;
    std::cerr.flush();
}



LONG CALLBACK SehLogger(EXCEPTION_POINTERS* info) {
    // Guest-space faults are the flat memory interception mechanism (MMIO,
    // deferred EFB reads, the executable-write guard, unmapped pages). The
    // flat module registers its own handler first, but registration order is
    // not guaranteed once another VEH is installed later, so consult it here
    // too - resolving a fault twice is a no-op.
    if (info->ExceptionRecord != nullptr &&
        info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        info->ExceptionRecord->NumberParameters >= 2 &&
        GuestFlat::HandleAccessViolation(
            reinterpret_cast<void*>(info->ExceptionRecord->ExceptionInformation[1]),
            info->ExceptionRecord->ExceptionInformation[0] != 0)) {
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (g_suppressSehReporting && g_sehJumpTarget) {
        g_sehLastExceptionCode = info->ExceptionRecord->ExceptionCode;
        g_sehLastExceptionAddress = reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress);
        g_sehLastAccessType = 0;
        g_sehLastAccessedAddress = 0;
        if (g_sehLastExceptionCode == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2) {
            g_sehLastAccessType = static_cast<uint32_t>(info->ExceptionRecord->ExceptionInformation[0]);
            g_sehLastAccessedAddress = static_cast<uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);
        }
        longjmp(*g_sehJumpTarget, 1);
    }
    if (g_suppressSehReporting) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Let C++ exceptions propagate to std::terminate so we can log their what().
    if (info->ExceptionRecord->ExceptionCode == kCppExceptionCodeGcc ||
        info->ExceptionRecord->ExceptionCode == kCppExceptionCodeMsvc) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (info->ExceptionRecord->ExceptionCode == 0x40010006 || // DBG_PRINTEXCEPTION_C
        info->ExceptionRecord->ExceptionCode == 0x4001000A || // DBG_PRINTEXCEPTION_WIDE_C (OutputDebugStringW)
        info->ExceptionRecord->ExceptionCode == 0x406D1388 || // SetThreadName
        info->ExceptionRecord->ExceptionCode == kAsanFatalAppExit) { // ASan reporting - let it print first
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Software-raised exceptions (customer bit set) are used for internal control flow by
    // system DLLs (e.g. msxml6 while mscms parses a display colour profile) and are caught
    // by their own frame handlers. Only hardware faults are fatal at first chance; anything
    // else that truly goes unhandled reaches UnhandledSehFilter.
    if ((info->ExceptionRecord->ExceptionCode & 0x20000000u) != 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Likewise anything that isn't a processor fault: RPC raises its Win32 errors as exceptions and
    // handles them itself (the folder picker's shell raises RPC_S_SERVER_UNAVAILABLE, 0x6BA, on
    // some PCs). Faults are NTSTATUS errors of facility 0 (0xC000xxxx) or a misalignment.
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if ((code & 0xFFFF0000u) != 0xC0000000u && code != EXCEPTION_DATATYPE_MISALIGNMENT) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    return ReportFatalSehAndExit(info);
}

LONG WINAPI UnhandledSehFilter(EXCEPTION_POINTERS* info) {
    if (info == nullptr || info->ExceptionRecord == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code == kCppExceptionCodeGcc || code == kCppExceptionCodeMsvc || code == kAsanFatalAppExit) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    return ReportFatalSehAndExit(info);
}

LONG ReportFatalSehAndExit(EXCEPTION_POINTERS* info) {
    // Guard against re-entrancy: if we crash while reporting, don't recurse
    static std::atomic_flag s_inCrashHandler = ATOMIC_FLAG_INIT;
    if (s_inCrashHandler.test_and_set()) {
        std::_Exit(EXIT_FAILURE);
    }

    // Report the structured exception with detailed information
    ReportStructuredException(info);
    const auto* record = info->ExceptionRecord;
    const DWORD code = record != nullptr ? record->ExceptionCode : 0;
    std::ostringstream popupDetails;
    popupDetails << "A native Windows exception (0x" << std::hex << std::uppercase << code << ") occurred";
    if (!g_lastEntryLabel.empty()) {
        popupDetails << " while executing " << g_lastEntryLabel;
    }
    if (code == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
        popupDetails << ".\n\nThe game attempted a "
                     << (record->ExceptionInformation[0] ? "write" : "read")
                     << " at host address 0x" << record->ExceptionInformation[1];
    }
    popupDetails << ".\n\nThe process transcript and crash log contain the full CPU and stack diagnostics.";
    ShowRuntimeFatalPopup("a native crash occurred", popupDetails.str());
    DumpHostStackTrace();

    WriteFatalLogImpl("seh");
    
    // CRITICAL: Explicitly flush all output to ensure visibility with PowerShell redirection
    std::cerr << '\n';
    RT_LOG(RT_TAG_RUNTIME) << "===== FLUSHING OUTPUT BEFORE EXIT =====" << std::endl;
    std::cerr.flush();
    std::cout.flush();
    std::fflush(stdout);
    std::fflush(stderr);
    EndSessionLog("it crashed (the lines above say where)");

    std::_Exit(EXIT_FAILURE);
}

void InstallSehLogger() {
    if (!g_vectoredSehHandle) {
        g_vectoredSehHandle = AddVectoredExceptionHandler(1, SehLogger);
        SetUnhandledExceptionFilter(UnhandledSehFilter);
    }
}
#else
// POSIX counterpart to SehLogger above. Unlike Windows' AddVectoredExceptionHandler, which lets
// GuestFlat and this module each install their own handler and defensively re-check each other,
// sigaction only allows one handler per signal - the second registration replaces the first
// instead of chaining. So this is the single SIGSEGV/SIGBUS handler for the whole process, and it
// owns checking GuestFlat's fault-interception logic first, exactly mirroring the order SehLogger
// already uses on Windows.
void ReportUnhandledSignalFault(int sig, void* faultAddress) {
    RT_LOG(RT_TAG_RUNTIME) << "Signal " << sig << " (fault address 0x" << std::hex
              << reinterpret_cast<uintptr_t>(faultAddress) << std::dec << ")";
    if (!g_lastEntryLabel.empty()) {
        std::cerr << " while executing " << g_lastEntryLabel;
    }
    std::cerr << std::endl;
    if (const CpuContext* cpu = TryGetCpuContext()) {
        RT_LOG(RT_TAG_RUNTIME) << "===== DUMPING CPU STATE =====" << std::endl;
        SystemBridge::DumpCpuState(cpu);
    }
    std::cerr.flush();
}

void PosixMemoryFaultHandler(int sig, siginfo_t* info, void* ucontextVoid) {
    void* faultAddress = info != nullptr ? info->si_addr : nullptr;
    bool isWrite = false;
#if defined(__x86_64__)
    // Standard glibc technique for a POSIX fastmem-style handler: bit 1 (0x2) of the hardware
    // error code x86 pushes on a page fault records whether it was a write.
    if (ucontextVoid != nullptr) {
        auto* uc = static_cast<ucontext_t*>(ucontextVoid);
#if defined(__APPLE__)
        isWrite = uc->uc_mcontext != nullptr && (uc->uc_mcontext->__es.__err & 0x2) != 0;
#else
        isWrite = (uc->uc_mcontext.gregs[REG_ERR] & 0x2) != 0;
#endif
    }
#endif

    // Guest-space faults are the flat memory interception mechanism (MMIO, deferred EFB reads,
    // the executable-write guard, unmapped pages). Resolving one here means resuming the
    // faulting instruction, which just returning from the handler does.
    if (faultAddress != nullptr && GuestFlat::HandleAccessViolation(faultAddress, isWrite)) {
        return;
    }

    if (g_suppressSehReporting && g_sehJumpTarget) {
        g_sehLastExceptionCode = static_cast<uint32_t>(sig);
        g_sehLastExceptionAddress = reinterpret_cast<uintptr_t>(faultAddress);
        g_sehLastAccessType = isWrite ? 1u : 0u;
        g_sehLastAccessedAddress = reinterpret_cast<uintptr_t>(faultAddress);
        siglongjmp(*g_sehJumpTarget, 1);
    }
    if (g_suppressSehReporting) {
        // Reporting suppressed but nobody armed a recovery jump: restore the default disposition
        // and re-raise so the process still terminates, instead of returning into the same fault.
        signal(sig, SIG_DFL);
        raise(sig);
        return;
    }

    // Guard against re-entrancy: if we crash while reporting, don't recurse.
    static std::atomic_flag s_inCrashHandler = ATOMIC_FLAG_INIT;
    if (s_inCrashHandler.test_and_set()) {
        std::_Exit(EXIT_FAILURE);
    }

    ReportUnhandledSignalFault(sig, faultAddress);
    std::ostringstream popupDetails;
    popupDetails << "A native signal (" << sig << ") occurred";
    if (!g_lastEntryLabel.empty()) {
        popupDetails << " while executing " << g_lastEntryLabel;
    }
    if (faultAddress != nullptr) {
        popupDetails << ".\n\nThe game attempted a " << (isWrite ? "write" : "read")
                     << " at host address 0x" << std::hex
                     << reinterpret_cast<uintptr_t>(faultAddress) << std::dec;
    }
    popupDetails << ".\n\nThe process transcript and crash log contain the full CPU and stack "
                    "diagnostics.";
    ShowRuntimeFatalPopup("a native crash occurred", popupDetails.str());
    DumpHostStackTrace();
    WriteFatalLogImpl(sig == SIGBUS ? "sigbus" : "sigsegv");

    std::cerr.flush();
    std::cout.flush();
    std::fflush(stdout);
    std::fflush(stderr);
    EndSessionLog("it crashed (the lines above say where)");
    std::_Exit(EXIT_FAILURE);
}

void InstallPosixMemoryFaultHandler() {
    struct sigaction action {};
    action.sa_sigaction = PosixMemoryFaultHandler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, nullptr);
    // A touch beyond a memfd-backed mapping's ftruncate()'d size raises SIGBUS rather than
    // SIGSEGV on Linux; region sizing should make this unreachable, but routing it to the same
    // handler costs nothing and avoids a silent gap if it ever isn't.
    sigaction(SIGBUS, &action, nullptr);
}
#endif

void AbortSignalHandler(int signum) {
    // Guard against re-entrancy if multiple aborts are raised in quick succession
    if (g_abortSignalHandled.test_and_set()) {
        std::_Exit(EXIT_FAILURE);
    }

    // abort() bypasses atexit, so the guest-memory fault summary has to be
    // emitted here too. It is idempotent, so a later AtExitHandler is a no-op.
    GuestFlat::LogFaultSummary();

    ShowRuntimeFatalPopup("a fatal internal error occurred",
                          "The process called abort while running the game or Aurora renderer.\n\n"
                          "This usually means an unimplemented function, failed renderer assertion, "
                          "or another unrecoverable runtime condition was reached.");

    // Skip detailed dump if already reported by another handler
    if (g_fatalErrorReported.load(std::memory_order_acquire)) {
        std::fflush(stderr);
        std::fflush(stdout);
        EndSessionLog("it stopped on a fatal error (the lines above say which)");
        std::_Exit(EXIT_FAILURE);
    }

    WriteFatalLogImpl("sigabrt", g_lastAuroraFatal);

    std::fflush(stderr);
    std::fflush(stdout);
    EndSessionLog("it stopped on a fatal error (the lines above say which)");
    std::_Exit(EXIT_FAILURE);
}

// The start screen (settings_overlay.h) comes up before the game boots, always while the game's files are not set
// up. Once they are, it is skipped when Options > Game > Start screen is off, with `--play` on the command line (a
// second Steam shortcut, say) or OTHERM_SKIP_LAUNCHER=1 (test runs, a restart from Options). Never in the frontend or
// deterministic modes, which have no window of their own to show it in.
bool LauncherWanted(int argc, char** argv, bool gameReady) {
    if (DetClock::Enabled()) return false;
    if (!gameReady) return true;
    const char* skip = std::getenv("OTHERM_SKIP_LAUNCHER");
    bool play = skip != nullptr && std::strcmp(skip, "1") == 0;
    for (int i = 1; i < argc && !play; ++i) play = argv[i] != nullptr && std::strcmp(argv[i], "--play") == 0;
    const bool show = !play && RuntimeConfigFile::ShowLauncher(true);
    RT_LOGF(RT_TAG_RUNTIME, "[launcher] %s\n", show ? "start screen first" : play ? "skipped (--play or OTHERM_SKIP_LAUNCHER)"
                                                                                 : "skipped (Options > Game > Start screen is off)");
    return show;
}

// --prepare: sets the game's files up from the player's disc image without a window, for a launcher's setup step
// (RecompLauncher runs it with --game=<disc image>, recomplauncher.json). The same set-up as the start screen's
// (game_folder.h). Prints "progress <0-1> <text>" lines, and the reason last when it fails. Files already set up are
// kept: progress 1 at once, no disc image needed. With RECOMPLAUNCHER_DATA, game-files-ready.txt there says the set-up
// has finished (removed before a set-up starts, written once it is done).
// The command line in UTF-8, as the runtime's paths are. On Windows main() gets its arguments in the ANSI code page,
// which can't hold every character of a player's folder names (an accented or non-Latin user name), so --game would
// name another file; the wide command line has them all.
std::vector<std::string> Utf8Arguments(int argc, char** argv) {
#if defined(_WIN32)
    int count = 0;
    if (LPWSTR* wide = ::CommandLineToArgvW(::GetCommandLineW(), &count); wide != nullptr) {
        std::vector<std::string> out;
        out.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) out.push_back(RuntimeConfigFile::PathToUtf8(std::filesystem::path(wide[i])));
        ::LocalFree(wide);
        return out;
    }
#endif
    std::vector<std::string> out;
    for (int i = 0; i < argc; ++i) out.emplace_back(argv[i] != nullptr ? argv[i] : "");
    return out;
}

// An environment variable that holds a path, read as wide text on Windows for the same reason.
std::filesystem::path EnvironmentPath(const char* name) {
#if defined(_WIN32)
    const std::wstring wideName(name, name + std::strlen(name));
    const wchar_t* value = ::_wgetenv(wideName.c_str());
    return value != nullptr ? std::filesystem::path(value) : std::filesystem::path();
#else
    const char* value = std::getenv(name);
    return value != nullptr ? RuntimeConfigFile::PathFromUtf8(value) : std::filesystem::path();
#endif
}

int RunPrepare(const std::string& game) {
    const auto progress = [](float fraction, const char* text) {
        std::printf("progress %.2f %s\n", fraction, text);
        std::fflush(stdout);
    };
    std::filesystem::path marker;
    if (const std::filesystem::path data = EnvironmentPath("RECOMPLAUNCHER_DATA"); !data.empty()) {
        marker = data / "game-files-ready.txt";
    }
    const auto markReady = [&marker] {
        if (marker.empty()) return;
        std::error_code ec;
        std::filesystem::create_directories(marker.parent_path(), ec);
        std::ofstream(marker) << GameFolder::Describe() << "\n";
    };
    if (GameFolder::Ready()) {
        markReady();
        progress(1.0f, "Already set up");
        return 0;
    }
    if (!marker.empty()) {
        std::error_code ec;
        std::filesystem::remove(marker, ec);
    }
    if (game.empty()) {
        std::printf("The game's files are not set up yet. Pick your disc image of Metroid: Other M (USA, R3OE01, "
                    "revision 1).\n");
        return 2;
    }
    progress(0.0f, "Checking your disc image");
    GameFolder::StartSetUp(RuntimeConfigFile::PathFromUtf8(game));
    float shown = 0.0f;
    auto lastLine = std::chrono::steady_clock::now();
    for (;;) {
        const GameFolder::SetUpStatus status = GameFolder::Progress();  // saves the finished set-up's folder
        if (!status.running) {
            if (!status.ok) {
                std::printf("%s\n", status.message.c_str());
                return 1;
            }
            markReady();
            progress(1.0f, "Set up");
            return 0;
        }
        const auto now = std::chrono::steady_clock::now();
        if (status.fraction - shown >= 0.01f || now - lastLine >= std::chrono::minutes(1)) {
            shown = std::max(shown, status.fraction);
            progress(std::clamp(shown, 0.0f, 0.99f), "Unpacking the game's files from your disc image");
            lastLine = now;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}

} // namespace

// Retained as the thin public wrapper over WriteFatalLogImpl (declared in
// system_bridge.h); it has no in-tree callers because every fatal path now goes
// through RuntimeCrash::WriteCrashArtifacts.
void WriteFatalLog(std::string_view reason) {
    WriteFatalLogImpl(reason);
}

void SetRuntimeExitCode(int code) {
    SetRuntimeExitCodeImpl(code);
}

// Global handler called via atexit() to flush buffers before any exit
static void AtExitHandler() {
    // End-of-run guest memory report. This runs before the fatal-report check
    // below because the counters describe the whole session and are just as
    // interesting after a crash as after a clean exit.
    GuestFlat::LogFaultSummary();

    // Skip if already reported by another handler
    if (g_fatalErrorReported.load(std::memory_order_acquire)) {
        return;
    }
    if (g_exitCodeSet.load(std::memory_order_relaxed) &&
        g_lastExitCode.load(std::memory_order_relaxed) != 0) {
        ShowRuntimeFatalPopup("the runtime exited with an error",
                              "The game stopped after reporting a fatal error. Check the process transcript and crash log for details.");
        WriteFatalLogImpl("exitcode");
    }

    // exit() from somewhere without a line of its own (the session's normal end has written it already).
    EndSessionLog("it stopped (the lines above say why)");
    std::cerr.flush();
    std::cout.flush();
    std::fflush(stdout);
    std::fflush(stderr);
}

// Global terminate handler for uncaught exceptions
static void TerminateHandler() {
    // Skip detailed dump if already reported
    if (g_fatalErrorReported.load(std::memory_order_acquire)) {
        std::fflush(stderr);
        std::_Exit(EXIT_FAILURE);
    }
    std::string terminateDetails;
    if (auto ex = std::current_exception()) {
        try {
            std::rethrow_exception(ex);
        } catch (const std::exception& e) {
            terminateDetails = std::string("Unhandled C++ exception: ") + e.what();
            RT_LOG(RT_TAG_RUNTIME) << "Unhandled C++ exception: " << e.what() << std::endl;
        } catch (...) {
            terminateDetails = "Unhandled non-std C++ exception.";
            RT_LOG(RT_TAG_RUNTIME) << "Unhandled non-std C++ exception." << std::endl;
        }
    } else {
        terminateDetails = "std::terminate() without current exception.";
    }
    // Out of memory or not: the question every such report raises. Asking may fail for want of memory itself.
    try {
        const std::string memory = MemoryReport::DescribeForCrash();
        RT_LOG(RT_TAG_RUNTIME) << "Memory at this point: " << memory << std::endl;
        terminateDetails.append("\nMemory at this point: ").append(memory);
    } catch (...) {
    }
    ShowRuntimeFatalPopup("an unhandled C++ exception occurred", terminateDetails);
    const std::string hostStackSummary = FormatHostStackTrace(1);
    if (!hostStackSummary.empty()) {
        terminateDetails.append("\n");
        terminateDetails.append(hostStackSummary);
    }
    WriteFatalLogImpl("terminate", terminateDetails);
    RT_LOG(RT_TAG_RUNTIME) << "std::terminate() called - program exiting" << std::endl;
    std::cerr.flush();
    DumpHostStackTrace();
    if (const CpuContext* cpu = TryGetCpuContext()) {
        RT_LOG(RT_TAG_RUNTIME) << "CPU state at terminate:" << std::endl;
        SystemBridge::DumpCpuState(cpu);
    }
    std::fflush(stderr);
    EndSessionLog("it stopped on a fatal error (the lines above say which)");
    std::_Exit(EXIT_FAILURE);
}

// Runtime entry point: loads the configuration, brings up aurora and runs the game.
int RuntimeMain(int argc, char** argv) {
    // Must run before the transcript duplicates stdout/stderr: it decides what
    // those descriptors are mirrored to now that the products are GUI-subsystem.
    AttachParentConsoleForDiagnostics();
#if defined(_WIN32)
    ConfigureWindowsFatalDialogBehavior();
    InstallSehLogger();
    WindowsTimerResolutionGuard timerResolutionGuard;
#else
    InstallPosixMemoryFaultHandler();
#endif
    InitializeProcessTranscript(argc, argv);
    std::signal(SIGABRT, AbortSignalHandler);
    // Install exit/terminate handlers to ensure we get crash info
    std::atexit(AtExitHandler);
    std::set_terminate(TerminateHandler);
    
    std::string currentEntryLabel;

    try {
        // --play skips the start screen (LauncherWanted); --prepare with --game=<disc image> sets the game's files up
        // without a window (RunPrepare). Anything else is refused.
        bool prepare = false;
        std::string game;
        const std::vector<std::string> args = Utf8Arguments(argc, argv);
        for (size_t i = 1; i < args.size(); ++i) {
            const std::string_view arg = args[i];
            if (arg == "--prepare") {
                prepare = true;
            } else if (arg.rfind("--game=", 0) == 0) {
                game = std::string(arg.substr(7));
            } else if (arg == "--game" && i + 1 < args.size()) {
                game = args[++i];
            } else if (arg != "--play") {
                throw std::invalid_argument("The game runtime does not accept the command-line option " + std::string(arg) +
                                            "; use Config.toml through the installed host.");
            }
        }
        if (!game.empty() && !prepare) {
            throw std::invalid_argument("--game is read with --prepare; the start screen sets the game up otherwise.");
        }
        RuntimeConfigFile::LogLoadedConfig();
        if (prepare) {
            const int code = RunPrepare(game);
            ShutdownProcessTranscript();
            return code;
        }
#if defined(_WIN32)
        if (!g_cpuSetNote.empty()) RT_LOGF(RT_TAG_RUNTIME, "%s\n", g_cpuSetNote.c_str());
#endif
        LogPreviousRun();
#if defined(__ANDROID__)
        RT_LOGF(RT_TAG_RUNTIME, "device: %s\n", AndroidBridge::DeviceDescription().c_str());
        if (const auto exit = AndroidBridge::LastExitReason(); !exit.empty())
            RT_LOGF(RT_TAG_RUNTIME, "previous run ended: %s\n", exit.c_str());
        if (const auto line = RuntimePlatform::PinCurrentThreadToFastCores(); !line.empty())
            RT_LOGF(RT_TAG_RUNTIME, "fast cores %s\n", line.c_str());
#endif
        if (const char* selftest = std::getenv("OTHERM_SELFTEST"); selftest && *selftest == '1') {
            bool ok = ModInstall::SelfCheck();
            RT_LOGF(RT_TAG_RUNTIME, "selftest: mod install %s\n", ok ? "ok" : "FAILED");
            const bool gecko = ModRuntime::SelfCheck();
            RT_LOGF(RT_TAG_RUNTIME, "selftest: gecko codes %s\n", gecko ? "ok" : "FAILED");
            ok = ok && gecko;
            const bool languages = OthermLanguageSelfCheck();
            RT_LOGF(RT_TAG_RUNTIME, "selftest: languages %s\n", languages ? "ok" : "FAILED");
            ok = ok && languages;
            if (const char* image = std::getenv("OTHERM_SELFTEST_IMAGE")) {  // a disc image: what the first-run setup sees
                DiscImage::Info info;
                std::string error;
                const bool usable = DiscImage::Probe(RuntimeConfigFile::PathFromUtf8(image), info, error);
                RT_LOGF(RT_TAG_RUNTIME, "selftest: image %s: %s\n", image, usable ? (info.id + " rev " + std::to_string(info.revision)).c_str() : error.c_str());
                ok = ok && usable;
                // OTHERM_SELFTEST_EXTRACT=<folder>: also extract it there, as the first-run setup does (no window).
                if (const char* extractTo = std::getenv("OTHERM_SELFTEST_EXTRACT"); usable && extractTo) {
                    int files = 0;
                    const bool extracted = DiscImage::Extract(RuntimeConfigFile::PathFromUtf8(image), RuntimeConfigFile::PathFromUtf8(extractTo),
                                                              [&](int done, int) { files = done; }, error);
                    RT_LOGF(RT_TAG_RUNTIME, "selftest: extract: %s (%d files)\n", extracted ? "ok" : error.c_str(), files);
                    ok = ok && extracted;
                }
            }
            SetRuntimeExitCodeImpl(ok ? 0 : 7);
            ShutdownProcessTranscript();
            return ok ? 0 : 7;
        }
        // The player's own game (game_folder.h): picked up without asking when its files are there; otherwise the
        // start screen sets it up from the player's disc image once the window is up (below).
        const bool gameReady = GameFolder::Ready();
        RT_LOGF(RT_TAG_RUNTIME, "game folder: %s\n", GameFolder::Describe().c_str());
        ModInstall::StartInstallingDroppedZips();
        ModRuntime::Load();
        OthermBloomApply();
        OthermLanguageApply();
        if (const char* deterministic = std::getenv("OTHERM_DETERMINISTIC");
            deterministic != nullptr && std::string(deterministic) == "1") {
            DetClock::Enable();
        }
        SystemBridge::Initialize();
        TranslatedFunctionRegistry::Finalize();

        // Initialize Aurora (graphics backend)
        // We use auto backend (or specific if needed) and set a default window size.
        // This is required for GX commands (like texture loading) to work.
        AuroraConfig auroraConfig = {};
        auroraConfig.appName = RuntimeProduct::Active().displayName.data();
        const auto applicationDataDirectory = RuntimeConfigFile::ApplicationDataDirectory();
        const auto rendererCacheDirectory = applicationDataDirectory / "Cache";
        std::error_code rendererPathError;
        std::filesystem::create_directories(rendererCacheDirectory, rendererPathError);
        if (rendererPathError) {
            RT_LOG(RT_TAG_RUNTIME) << "Unable to create renderer cache directory "
                      << RuntimeConfigFile::PathToUtf8(rendererCacheDirectory) << ": "
                      << rendererPathError.message() << std::endl;
        }
        const std::string auroraUserPath = RuntimeConfigFile::PathToUtf8(applicationDataDirectory);
        const std::string auroraCachePath = RuntimeConfigFile::PathToUtf8(rendererCacheDirectory);
        auroraConfig.userPath = auroraUserPath.c_str();
        auroraConfig.cachePath = auroraCachePath.c_str();
        // initial_pipeline_cache.db (the game's pipelines, merged into the user's cache at startup)
        // sits beside the executable, or in the app's unpacked runtime folder on Android.
        const auto runtimeDirectory = RuntimeConfigFile::ExecutableDirectory();
        const std::string auroraResourcesPath =
            runtimeDirectory ? RuntimeConfigFile::PathToUtf8(*runtimeDirectory) : std::string();
        if (!auroraResourcesPath.empty()) {
            auroraConfig.resourcesPath = auroraResourcesPath.c_str();
        }
        auroraConfig.logCallback = &RuntimeAuroraLogCallback;
        auroraConfig.logLevel = LOG_DEBUG;
        // Display settings: aspect_mode, else the older widescreen/force_16_9 keys.
        DisplaySettings::Settings displaySettings;
        displaySettings.aspect = RuntimeConfigFile::AspectMode(
            RuntimeConfigFile::ForceAspect169Enabled()      ? DisplaySettings::kAspect16x9
            : !RuntimeConfigFile::WidescreenEnabled(true) ? DisplaySettings::kAspect4x3
                                                          : DisplaySettings::kAspectFill);
        displaySettings.renderScale = RuntimeConfigFile::ResolutionMultiplier(2.25f);  // 1080p
        // Dynamic resolution starts at Auto (the screen's size) and steps from there (dynamic_resolution.cpp).
        if (RuntimeConfigFile::DynamicResolution(false)) displaySettings.renderScale = 0.0f;
        DisplaySettings::Initialize(displaySettings);
        const bool configWidescreen = DisplaySettings::GameWidescreen();
        auroraConfig.windowWidth = configWidescreen ? 854 : 640;
        auroraConfig.windowHeight = 480;
        auroraConfig.windowWidth = RuntimeConfigFile::WindowWidth(auroraConfig.windowWidth);
        auroraConfig.windowHeight = RuntimeConfigFile::WindowHeight(auroraConfig.windowHeight);
        auroraConfig.hasWindowPosition = RuntimeConfigFile::WindowPosition(
            auroraConfig.windowPosX, auroraConfig.windowPosY);
        auroraConfig.allowJoystickBackgroundEvents = true;
        auroraConfig.disableCopyFilter = RuntimeConfigFile::DisableCopyFilter(true);
        // Dolphin-style custom textures. Aurora indexes <userPath>/texture_replacements
        // during aurora_initialize; Options > Textures switches both knobs while the game runs.
        // Dumps name each unmatched texture the way its replacement would have to be named,
        // which is only useful while the index is live - hence the conjunction.
        auroraConfig.allowTextureReplacements = RuntimeConfigFile::TextureReplacements(true);
        auroraConfig.allowTextureDumps = auroraConfig.allowTextureReplacements &&
                                         RuntimeConfigFile::TextureDumps(false);
        // No vsync knob: aurora always configures a non-blocking present mode.
        auroraConfig.desiredBackend = BACKEND_AUTO;
        // GPU driver workarounds: picked from the graphics adapter unless the player forced them.
        auroraConfig.gpuCompat = static_cast<AuroraGpuCompat>(RuntimeConfigFile::GpuCompat());
        // DisplaySettings applies the viewport policy and render height at the first frame boundary.
        // One table for both directions. RuntimeConfigFile::IsSupportedGraphicsApi
        // whitelists exactly these config names, so an unrecognised value has
        // already been rejected (and reported) at parse time.
        struct GraphicsBackendEntry {
            const char* configName;
            AuroraBackend backend;
        };
#if defined(__APPLE__)
        static constexpr std::array<GraphicsBackendEntry, 2> kGraphicsBackends{{
            {"auto", BACKEND_AUTO}, {"metal", BACKEND_METAL},
        }};
// only vulkan for linux
#elif defined(__linux__)
            static constexpr std::array<GraphicsBackendEntry, 2> kGraphicsBackends{{
            {"auto", BACKEND_AUTO}, {"vulkan", BACKEND_VULKAN},
        }};
#elif defined(_WIN32)
        static constexpr std::array<GraphicsBackendEntry, 3> kGraphicsBackends{{
            {"auto", BACKEND_AUTO}, {"d3d12", BACKEND_D3D12}, {"vulkan", BACKEND_VULKAN},
        }};

#endif
        const auto backendDisplayName = [](AuroraBackend value) -> const char* {
            for (const auto& entry : kGraphicsBackends) {
                if (entry.backend == value) {
                    return entry.configName;
                }
            }
            return "unknown";
        };

        const std::string backend = RuntimeConfigFile::GraphicsApi("auto");
        for (const auto& entry : kGraphicsBackends) {
            if (backend == entry.configName) {
                auroraConfig.desiredBackend = entry.backend;
                break;
            }
        }
#if defined(_WIN32)
        // Automatic: Vulkan on a capable system (vulkan_probe.h), else Direct3D 12. A pick that cannot start falls
        // back to aurora's own order, as an explicit choice does.
        if (auroraConfig.desiredBackend == BACKEND_AUTO) {
            const auto started = std::chrono::steady_clock::now();
            const VulkanProbe::Result probe = VulkanProbe::Check();
            auroraConfig.desiredBackend = probe.preferVulkan ? BACKEND_VULKAN : BACKEND_D3D12;
            RT_LOG(RT_TAG_RUNTIME) << "graphics_api auto: " << (probe.preferVulkan ? "vulkan" : "d3d12") << " ("
                      << probe.reason << "; checked in "
                      << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()
                      << " ms)" << std::endl;
        }
#endif
        const AuroraBackend requestedBackend = auroraConfig.desiredBackend;

        // SDL only reads its Wii driver hint when the joystick subsystem starts, which
        // aurora_initialize does; a Bluetooth Wii Remote paired before launch must be
        // visible on that first scan.
        WiiRemoteInput::ConfigureSdlHints(RuntimeConfigFile::WiiRemotesEnabled(true));
#if defined(__ANDROID__)
        // The game is played sideways, either way up; Android's back button or gesture opens Options instead of closing
        // the app (settings_overlay.cpp).
        SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
        SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
#endif
#if defined(__ANDROID__)
        // Graphics debugging on a phone without a rebuild: `adb shell setprop debug.otherm.gfx
        // validate,robust` reaches aurora's device setup as AURORA_GFX_FLAGS (webgpu/gpu.cpp).
        // A property holds 91 characters, so debug.otherm.gfx2 and gfx3 continue the list.
        {
            std::string flags;
            for (const char* name : {"debug.otherm.gfx", "debug.otherm.gfx2", "debug.otherm.gfx3"}) {
                char value[PROP_VALUE_MAX] = {};
                if (__system_property_get(name, value) > 0) {
                    flags += flags.empty() ? "" : ",";
                    flags += value;
                }
            }
            if (!flags.empty()) {
                setenv("AURORA_GFX_FLAGS", flags.c_str(), 1);
                RT_LOG(RT_TAG_RUNTIME) << "debug.otherm.gfx flags: " << flags << std::endl;
            }
        }
#endif


        // The texture packs' first index happens in aurora_initialize; this adds Dolphin's pack when it is on.
        DolphinImport::ApplyTexturePacks();
        settings_overlay::ApplyShaderCompilation();
        const AuroraInfo auroraInfo = aurora_initialize(0, nullptr, &auroraConfig);
        if (auroraInfo.initializationStatus != AURORA_INITIALIZATION_SUCCESS) {
            throw std::runtime_error(auroraInfo.initializationError != nullptr
                ? auroraInfo.initializationError : "No supported graphics backend is available");
        }
        if (requestedBackend != BACKEND_AUTO && auroraInfo.backend != requestedBackend) {
            RT_LOG(RT_TAG_RUNTIME) << "graphics_api=\"" << backend << "\" (" << backendDisplayName(requestedBackend)
                      << ") is not available on this system; aurora fell back to \""
                      << backendDisplayName(auroraInfo.backend)
                      << "\". See the [aurora::gpu] lines above for the reason." << std::endl;
        } else {
            RT_LOG(RT_TAG_RUNTIME) << "graphics backend: " << backendDisplayName(auroraInfo.backend)
                      << std::endl;
        }
        GraphicsInfo::Set(auroraInfo.gpuName != nullptr ? auroraInfo.gpuName : "", auroraInfo.gpuCompatActive);
        RT_LOG(RT_TAG_RUNTIME) << "graphics adapter: " << GraphicsInfo::Name() << ", compatibility fixes "
                  << (auroraInfo.gpuCompatActive ? "on" : "off") << std::endl;
        aurora_set_frame_worker_wait_callback(ServiceGuestTimingDuringAuroraFrameWait);
        GxGuestWrite::InstallAuroraHooks();
        // Decoding the game's GX commands takes a third of its thread: on a processor with few, slow cores (a modded
        // Switch: four at 1.6 GHz or less) it gets a core of its own. OTHERM_GX_THREAD=1 or 0 decides it anywhere.
        {
            const char* gxThread = std::getenv("OTHERM_GX_THREAD");
            bool on = gxThread != nullptr && gxThread[0] == '1';
#if defined(__ANDROID__)
            if (gxThread == nullptr) on = std::thread::hardware_concurrency() <= 4;
#endif
            aurora_set_gx_thread(on);
        }
        DisplaySettings::OnFrameBoundary(auroraInfo.windowSize.native_fb_width,
                                         auroraInfo.windowSize.native_fb_height);
        settings_overlay::InitializeRuntimeSettings();
        TrayIcon::Start();  // after InitializeRuntimeSettings read the version for its tooltip
        DiscordPresence::Start();
        CpuSpeed::Start();
        static constexpr const char* kAspectNames[] = {"original 4:3", "16:9", "fill", "cinematic 2.39:1"};
        RT_LOG(RT_TAG_CONFIG) << "display aspect=" << kAspectNames[displaySettings.aspect]
                  << " SCGetAspectRatio=" << (configWidescreen ? 1 : 0)
                  << " render=" << DisplaySettings::LinesForScale(displaySettings.renderScale) << " lines ("
                  << displaySettings.renderScale << "x)"
                  << " window=" << auroraInfo.windowSize.width << "x" << auroraInfo.windowSize.height
                  << " native=" << auroraInfo.windowSize.native_fb_width << "x"
                  << auroraInfo.windowSize.native_fb_height << std::endl;
        g_auroraInitialized.store(true, std::memory_order_release);
        // Save sync (save_sync.h): asks the player's save server while the start screen is up, when the game's files
        // are set up (the save folder is in the NAND, which needs them).
        SaveSync::Start();

        // The start screen comes first (settings_overlay.h): the game boots only from its Play. It also comes up to
        // show dropped mod zips being unpacked (mod_install.h), and then plays by itself once they are.
        const bool launcherWanted = LauncherWanted(argc, argv, gameReady);
        if (launcherWanted || (gameReady && !DetClock::Enabled() && ModInstall::Installing().busy)) {
            if (!launcherWanted) settings_overlay::PlayWhenModsInstalled();
            VI_HLE_RunLauncher();
        } else if (!gameReady) {
            throw std::runtime_error("The game's files are not set up (" + GameFolder::Describe() +
                                     ") and the start screen cannot come up in this mode.");
        }
        // The game reads the mods from here on: a zip still being unpacked is waited for, and the cheat codes of what
        // was installed are read again.
        if (!ModInstall::WaitForInstalls().empty()) ModRuntime::ReloadCheats();
        HdMovie::LogCopies();
        // The save server's answer before the game reads its save (a newer save from another device comes down now).
        SaveSync::BeforeBoot();

        // The controller's button prompts, drawn from the disc when missing or drawn for other bindings (a worker).
        ButtonIcons::Refresh();
        // The main program from the player's files (game_image.cpp): in memory already unless Setup ran just now.
        InitializeDataSections();
        if (!IsDataSectionsInitialized()) {
            throw std::runtime_error(std::string("The game can't start: ") + GameImageProblem() +
                                     ". Set it up again from your disc image (USA, revision 1) on the start screen.");
        }
        auto entry = ResolveEntry();
        InitializePersistentCpuContext();
        auto& cpu = GetPersistentCpuContext();
        SeedCpuContext(cpu);
        
        // Initialize the fiber-based threading system
        Fiber::GuestFiberManager::Initialize();

        // Deterministic mode: the controllers as boot sees them, until the first retrace latches.
        if (DetClock::Enabled()) {
            FrameInput::Latch(0);
        }
        
        CpuContextScope cpuScope(&cpu);

        std::string label = entry->name;
        if (label.empty()) {
            std::ostringstream oss;
            oss << "0x" << std::hex << entry->address;
            label = oss.str();
        }
        currentEntryLabel = label;
        g_lastEntryLabel = currentEntryLabel;

        InvokeIndirectCpu(entry->address, &cpu);
        const uint32_t result = cpu.gpr[3];
        RT_LOG(RT_TAG_RUNTIME) << label << " => 0x" << std::hex << result << std::dec << " (" << result << ")" << std::endl;
        SaveSync::Finish();
        
        // Shutdown fiber system
        Fiber::GuestFiberManager::Shutdown();
        WindowPlacementPersistence::Flush(true);
        TrayIcon::Remove();
        aurora_shutdown();
        SetRuntimeExitCodeImpl(0);
        ShutdownProcessTranscript();
        return 0;
    } catch (const Memory::AccessViolation& ex) {
        std::cerr << "Runtime error: " << ex.what() << std::endl;
        DumpAccessViolationReport(ex, currentEntryLabel);
        std::ostringstream details;
        details << "addr=0x" << std::hex << std::uppercase << ex.address()
                << " len=0x" << ex.length()
                << std::dec << std::nouppercase
                << " reason=" << ex.reason();
        ShowRuntimeFatalPopup("a guest memory access was out of bounds", details.str());
        WriteFatalLogImpl("access_violation", details.str());
        SetRuntimeExitCodeImpl(1);
        Fiber::GuestFiberManager::Shutdown();
        WindowPlacementPersistence::Flush(true);
        TrayIcon::Remove();
        aurora_shutdown();
        ShutdownProcessTranscript();
        return 1;
    } catch (const std::exception& ex) {
        std::cerr << "Runtime error: " << ex.what() << std::endl;
        SystemBridge::DumpCpuState(TryGetCpuContext());
        ShowRuntimeFatalPopup("a runtime exception occurred", ex.what());
        WriteFatalLogImpl("exception");
        SetRuntimeExitCodeImpl(1);
        Fiber::GuestFiberManager::Shutdown();
        WindowPlacementPersistence::Flush(true);
        TrayIcon::Remove();
        aurora_shutdown();
        ShutdownProcessTranscript();
        return 1;
    }
}

#if defined(__ANDROID__)
// SDL's Android activity loads libmain.so and runs the game through its exported SDL_main.
extern "C" __attribute__((visibility("default"))) int SDL_main(int argc, char** argv) {
    return RuntimeMain(argc, argv);
}
#elif defined(OTHERM_ENGINE_MODULE)
// Windows region module (engine_usa.dll / engine_pal.dll): src/product/engine_loader.cpp loads it and calls this.
extern "C" __declspec(dllexport) int SDL_main(int argc, char** argv) {
    return RuntimeMain(argc, argv);
}
#else
int main(int argc, char** argv) {
    return RuntimeMain(argc, argv);
}
#endif
