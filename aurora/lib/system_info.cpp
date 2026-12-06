#include "system_info.hpp"
#include "internal.hpp"

#include <cstdlib>
#include <mutex>
#include <string_view>

#if _WIN32
#define WIN32_LEAN_AND_MEAN 1
#include <windows.h>
#include <dxgi.h>
#include <dxgi1_4.h>
#include <psapi.h>

template<typename T>
class ComPtr {
public:
  ComPtr() = default;
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;
  ~ComPtr() { reset(); }

  T* Get() const { return value; }
  T* operator->() const { return value; }
  T** Put() {
    reset();
    return &value;
  }

private:
  void reset() {
    if (value != nullptr) {
      value->Release();
      value = nullptr;
    }
  }

  T* value = nullptr;
};
typedef LONG NTSTATUS, *PNTSTATUS;
extern "C" NTSYSAPI NTSTATUS NTAPI RtlGetVersion(PRTL_OSVERSIONINFOEXW lpVersionInformation);
#elif __APPLE__
#include "sys/sysctl.h"
#elif linux
#include <ranges>
#include <fstream>
#include <filesystem>
#include <sys/sysinfo.h>
#include <unistd.h>
#endif


using namespace std::string_literals;

namespace aurora {

static constexpr auto Unknown = "Unknown";

static Module Log("aurora::system_info");

static std::string GetOSVersion();
static std::string GetCpuModel();
static uint64_t GetMemoryAmount();
static void LogMisc();

static constexpr uint64_t MiB = 1024 * 1024;

// The GPU in use for get_memory_report, set by log_gpu_memory.
static std::mutex g_gpuMemoryMutex;

void log_system_information() {
  Log.info("CPU model: {}", GetCpuModel());
  const auto memSize = GetMemoryAmount() / 1024 / 1024;
  AuroraMemoryReport report{};
  get_memory_report(report);
  if (report.ramAvailable != 0) {
    Log.info("Memory: {} MiB, {} MiB free", memSize, report.ramAvailable / MiB);
  } else {
    Log.info("Memory: {} MiB", memSize);
  }

#if defined(__x86_64__) || defined(_M_X64) || defined(_M_X64)
  Log.info("Architecture: x86_64");
#elif defined(__aarch64__) || defined(_M_ARM64)
  Log.info("Architecture: aarch64");
#else
  Log.info("Architecture: Unknown");
#endif

  Log.info("OS: {}", GetOSVersion());
  LogMisc();
}

#if _WIN32
static std::string wideStringToUtf8(std::wstring_view str) {
  const auto size = WideCharToMultiByte(
    CP_UTF8,
    0,
    str.data(),
    static_cast<int>(str.size()),
    nullptr,
    0,
    nullptr,
    nullptr
    );

  std::string result{};
  result.resize(size);

  WideCharToMultiByte(
    CP_UTF8,
    0,
    str.data(),
    static_cast<int>(str.size()),
    result.data(),
    static_cast<int>(result.size()),
    nullptr,
    nullptr
    );

  return result;
}

std::string GetCpuModel() {
  HKEY key = nullptr;
  const auto opened = RegOpenKeyExW(
    HKEY_LOCAL_MACHINE,
    L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
    0,
    KEY_QUERY_VALUE,
    &key);
  if (opened != ERROR_SUCCESS) {
    Log.error("Unable to open the processor registry key");
    return Unknown;
  }

  wchar_t value[256]{};
  DWORD type = 0;
  DWORD size = sizeof(value);
  const auto queried = RegQueryValueExW(
    key,
    L"ProcessorNameString",
    nullptr,
    &type,
    reinterpret_cast<BYTE*>(value),
    &size);
  RegCloseKey(key);
  if (queried != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
    Log.error("Unable to read the processor name");
    return Unknown;
  }

  const auto length = wcsnlen(value, sizeof(value) / sizeof(value[0]));
  return wideStringToUtf8(std::wstring_view(value, length));
}

uint64_t GetMemoryAmount() {
  MEMORYSTATUSEX status;
  status.dwLength = sizeof(status);
  GlobalMemoryStatusEx(&status);

  return status.ullTotalPhys;
}

std::string GetOSVersion() {
  RTL_OSVERSIONINFOEXW info = {};
  info.dwOSVersionInfoSize = sizeof(info);
  auto result = RtlGetVersion(&info);
  if (result != 0) {
    Log.error("RtlGetVersion failed");
    return Unknown;
  }

  return fmt::format(
    "Microsoft Windows {}.{} build {}",
    info.dwMajorVersion,
    info.dwMinorVersion,
    info.dwBuildNumber);
}

static void LogGpus() {
  ComPtr<IDXGIFactory1> factory;
  auto result = CreateDXGIFactory1(
    __uuidof(IDXGIFactory1),
    reinterpret_cast<void**>(factory.Put()));
  if (FAILED(result)) {
    Log.error("Unable to create IDXGIFactory1");
    return;
  }

  for (UINT i = 0;;i++) {
    ComPtr<IDXGIAdapter1> adapter;
    result = factory->EnumAdapters1(i, adapter.Put());
    if (result == DXGI_ERROR_NOT_FOUND)
      break;

    DXGI_ADAPTER_DESC1 desc{};
    adapter->GetDesc1(&desc);

    std::wstring descName(desc.Description, wcsnlen(desc.Description, 128));
    Log.info("Detected GPU: {}", wideStringToUtf8(descName));
  }
}

void LogMisc() {
  LogGpus();
}

// The DXGI adapter of the GPU in use (whatever API draws: Vulkan's PCI ids match DXGI's), kept for the process.
static IDXGIAdapter3* g_gpuMemoryAdapter = nullptr;

void log_gpu_memory(uint32_t vendorId, uint32_t deviceId) {
  std::lock_guard lock{g_gpuMemoryMutex};
  if (g_gpuMemoryAdapter != nullptr) {
    g_gpuMemoryAdapter->Release();
    g_gpuMemoryAdapter = nullptr;
  }
  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.Put())))) {
    Log.warn("GPU memory: no DXGI factory");
    return;
  }
  DXGI_ADAPTER_DESC1 desc{};
  for (UINT i = 0;; ++i) {
    ComPtr<IDXGIAdapter1> adapter;
    if (factory->EnumAdapters1(i, adapter.Put()) == DXGI_ERROR_NOT_FOUND) {
      break;
    }
    DXGI_ADAPTER_DESC1 candidate{};
    adapter->GetDesc1(&candidate);
    // Without the ids (0), the first hardware adapter (not Microsoft's software one).
    const bool match = deviceId != 0 ? candidate.VendorId == vendorId && candidate.DeviceId == deviceId
                                     : (candidate.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0;
    if (match && SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3),
                                                   reinterpret_cast<void**>(&g_gpuMemoryAdapter)))) {
      desc = candidate;
      break;
    }
  }
  if (g_gpuMemoryAdapter == nullptr) {
    Log.warn("GPU memory: no DXGI adapter with ids {:04x}:{:04x}", vendorId, deviceId);
    return;
  }
  DXGI_QUERY_VIDEO_MEMORY_INFO local{};
  DXGI_QUERY_VIDEO_MEMORY_INFO shared{};
  g_gpuMemoryAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
  g_gpuMemoryAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared);
  Log.info("GPU memory: {} MiB dedicated, {} MiB shared system memory; this process may use {} MiB dedicated ({} MiB "
           "in use) and {} MiB shared ({} MiB in use) now",
           desc.DedicatedVideoMemory / MiB, desc.SharedSystemMemory / MiB, local.Budget / MiB, local.CurrentUsage / MiB,
           shared.Budget / MiB, shared.CurrentUsage / MiB);
}

static void read_memory_report(AuroraMemoryReport& report) {
  report = {};
  MEMORYSTATUSEX status{};
  status.dwLength = sizeof(status);
  if (GlobalMemoryStatusEx(&status)) {
    report.ramTotal = status.ullTotalPhys;
    report.ramAvailable = status.ullAvailPhys;
  }
  PROCESS_MEMORY_COUNTERS counters{};
  if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) {
    report.processMemory = counters.WorkingSetSize;
  }
  std::lock_guard lock{g_gpuMemoryMutex};
  if (g_gpuMemoryAdapter == nullptr) {
    return;
  }
  DXGI_QUERY_VIDEO_MEMORY_INFO info{};
  if (SUCCEEDED(g_gpuMemoryAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
    report.gpuDedicatedUsed = info.CurrentUsage;
    report.gpuDedicatedLimit = info.Budget;
  }
  if (SUCCEEDED(g_gpuMemoryAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &info))) {
    report.gpuSharedUsed = info.CurrentUsage;
    report.gpuSharedLimit = info.Budget;
  }
}

#elif __APPLE__

static std::string sysCtlToString(const char* name) {
  size_t length;
  auto err = sysctlbyname(name, nullptr, &length, nullptr, 0);
  if (err) {
    Log.error("sysctlbyname failed: %d", err);
    return Unknown;
  }

  std::string value;
  value.resize(length);
  err = sysctlbyname(name, value.data(), &length, nullptr, 0);
  if (err) {
    Log.error("second sysctlbyname failed: %d", err);
    return Unknown;
  }

  if (value[length - 1] == '\0')
    value.pop_back();

  return value;
}

std::string GetCpuModel() {
  return sysCtlToString("machdep.cpu.brand_string");
}

uint64_t GetMemoryAmount() {
  uint64_t result;
  size_t size = sizeof(result);
  const auto err = sysctlbyname("hw.memsize", &result, &size, nullptr, 0);
  if (err) {
    Log.error("sysctlbyname failed: %d", err);
    return 0;
  }

  return result;
}

std::string GetOSVersion() {
#if TARGET_OS_MAC
  constexpr auto name = "macOS";
#elif TARGET_OS_IOS
  constexpr auto name = "iOS";
#elif TARGET_OS_TV
  constexpr auto name = "tvOS";
#else
  constexpr auto name = Unknown;
#endif

  return fmt::format("{} {}", name, system_info::getSystemVersionString());
}

void LogMisc() {
  // Nada.
}

// Apple's GPUs share the system's memory: RAM only.
void log_gpu_memory(uint32_t, uint32_t) {}

static void read_memory_report(AuroraMemoryReport& report) {
  report = {};
  report.ramTotal = GetMemoryAmount();
}
#elif linux

// https://stackoverflow.com/questions/216823/how-can-i-trim-a-stdstring
static void ltrim(std::string &s) {
  s.erase(s.begin(), std::ranges::find_if(s.begin(), s.end(), [](unsigned char ch) {
    return !std::isspace(ch);
  }));
}
static void rtrim(std::string &s) {
    s.erase(std::ranges::find_if(s.rbegin(), s.rend(), [](unsigned char ch) {
        return !std::isspace(ch);
    }).base(), s.end());
}
inline std::string trim(std::string str) {
  ltrim(str);
  rtrim(str);
  return std::move(str);
}

std::string GetCpuModel() {
  std::ifstream cpuInfo("/proc/cpuinfo");
  if (!cpuInfo)
  {
    Log.error("Failed to open /proc/cpuinfo");
    return Unknown;
  }

  while (!cpuInfo.bad() && !cpuInfo.eof()) {
    std::string line;
    std::getline(cpuInfo, line);

    const auto colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }

    auto left = trim(line.substr(0, colon));
    auto right = trim(line.substr(colon + 1));

    if (left == "model name") {
      return right;
    }
  }

  return Unknown;
}

uint64_t GetMemoryAmount() {
  struct sysinfo info{};
  sysinfo(&info);

  return info.totalram;
}

std::string GetOSVersion() {
  auto path = "/etc/os-release";
  if (!std::filesystem::exists(path)) {
    path = "/usr/lib/os-release";
  }

  std::ifstream releaseInfo(path);
  if (!releaseInfo)
  {
    Log.error("Failed to open /etc/os-release or /usr/lib/os-release");
    return Unknown;
  }

  std::string name, version;

  while (!releaseInfo.bad() && !releaseInfo.eof()) {
    std::string line;
    std::getline(releaseInfo, line);

    const auto split = line.find('=');
    if (split == std::string::npos) {
      continue;
    }

    auto left = trim(line.substr(0, split));
    auto right = trim(line.substr(split + 1));

    if (right[0] == '"' && right[right.size()-1] == '"') {
      right = right.substr(1, right.size()-2);
    }

    if (left == "NAME") {
      name = right;
    } else if (left == "VERSION") {
      version = right;
    }
  }

  if (name.empty()) {
    return Unknown;
  }

  return fmt::format("{} {}", name, version);
}

void LogMisc() {

}

// A number from a sysfs or procfs file (decimal, or hex with 0x); 0 when missing.
static uint64_t read_number(const std::filesystem::path& path) {
  std::ifstream file(path);
  std::string text;
  if (!(file >> text)) {
    return 0;
  }
  return std::strtoull(text.c_str(), nullptr, 0);
}

// amdgpu's memory counters of the GPU in use (/sys/class/drm/cardN/device; the Steam Deck's GPU has them), set by
// log_gpu_memory. Other drivers (NVIDIA, Android's) have none: RAM only then.
static std::filesystem::path g_amdgpuDevice;

void log_gpu_memory(uint32_t vendorId, uint32_t deviceId) {
  std::lock_guard lock{g_gpuMemoryMutex};
  g_amdgpuDevice.clear();
  std::error_code ec;
  for (int card = 0; card < 8; ++card) {
    const std::filesystem::path device = fmt::format("/sys/class/drm/card{}/device", card);
    if (!std::filesystem::exists(device / "mem_info_vram_total", ec)) {
      continue;
    }
    // With the ids, that GPU; without (0), the first with the counters.
    if (deviceId != 0 && (read_number(device / "vendor") != vendorId || read_number(device / "device") != deviceId)) {
      continue;
    }
    g_amdgpuDevice = device;
    break;
  }
  if (g_amdgpuDevice.empty()) {
    Log.info("GPU memory: not reported by this driver (no amdgpu counters)");
    return;
  }
  Log.info("GPU memory: {} MiB VRAM ({} MiB in use), {} MiB GTT shared system memory ({} MiB in use)",
           read_number(g_amdgpuDevice / "mem_info_vram_total") / MiB,
           read_number(g_amdgpuDevice / "mem_info_vram_used") / MiB,
           read_number(g_amdgpuDevice / "mem_info_gtt_total") / MiB,
           read_number(g_amdgpuDevice / "mem_info_gtt_used") / MiB);
}

static void read_memory_report(AuroraMemoryReport& report) {
  report = {};
  std::ifstream meminfo("/proc/meminfo");
  for (std::string line; std::getline(meminfo, line);) {
    // "MemTotal:       16384000 kB"
    const auto colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    const auto key = std::string_view{line}.substr(0, colon);
    const uint64_t value = std::strtoull(line.c_str() + colon + 1, nullptr, 10) * 1024;
    if (key == "MemTotal") {
      report.ramTotal = value;
    } else if (key == "MemAvailable") {
      report.ramAvailable = value;
    }
  }
  std::ifstream statm("/proc/self/statm");
  uint64_t size = 0;
  uint64_t resident = 0;
  if (statm >> size >> resident) {
    report.processMemory = resident * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
  }
  std::lock_guard lock{g_gpuMemoryMutex};
  if (!g_amdgpuDevice.empty()) {
    report.gpuDedicatedUsed = read_number(g_amdgpuDevice / "mem_info_vram_used");
    report.gpuDedicatedLimit = read_number(g_amdgpuDevice / "mem_info_vram_total");
    report.gpuSharedUsed = read_number(g_amdgpuDevice / "mem_info_gtt_used");
    report.gpuSharedLimit = read_number(g_amdgpuDevice / "mem_info_gtt_total");
  }
}
#else
std::string GetCpuModel() {
  return Unknown;
}

uint64_t GetMemoryAmount() {
  return 0;
}

std::string GetOSVersion() {
  return Unknown;
}

void LogMisc() {

}

void log_gpu_memory(uint32_t, uint32_t) {}

static void read_memory_report(AuroraMemoryReport& report) { report = {}; }
#endif

// AURORA_TEST_GPU_MEMORY="<dedicated MiB>,<shared MiB>[,<dedicated used MiB>,<shared used MiB>]" (tests): reports
// a GPU of that size, e.g. a laptop's integrated graphics (GitHub #45) on a PC with a large card.
void get_memory_report(AuroraMemoryReport& report) {
  read_memory_report(report);
  if (const char* test = std::getenv("AURORA_TEST_GPU_MEMORY"); test != nullptr && test[0] != '\0') {
    unsigned long long mib[4] = {};
    std::sscanf(test, "%llu,%llu,%llu,%llu", &mib[0], &mib[1], &mib[2], &mib[3]);
    report.gpuDedicatedLimit = mib[0] * MiB;
    report.gpuSharedLimit = mib[1] * MiB;
    report.gpuDedicatedUsed = mib[2] * MiB;
    report.gpuSharedUsed = mib[3] * MiB;
  }
}

} // namespace aurora

void aurora_get_memory_report(AuroraMemoryReport* report) {
  if (report != nullptr) {
    aurora::get_memory_report(*report);
  }
}
