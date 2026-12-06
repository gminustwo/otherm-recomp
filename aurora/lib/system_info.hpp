#pragma once

#include <aurora/gfx.h>

#include <cstdint>
#include <string>

namespace aurora {
  void log_system_information();
  // At adapter selection (webgpu/gpu.cpp): finds the GPU in use (by its PCI ids) for get_memory_report and logs its
  // memory: dedicated and shared, and what the OS lets this process use of them now.
  void log_gpu_memory(uint32_t vendorId, uint32_t deviceId);
  void get_memory_report(AuroraMemoryReport& report);

  namespace system_info {
#if __APPLE__
    std::string getSystemVersionString();
#endif
  }
}