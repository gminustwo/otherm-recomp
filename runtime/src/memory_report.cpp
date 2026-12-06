#include "memory_report.h"

#include <aurora/gfx.h>

#include <cstdint>
#include <cstdio>

namespace MemoryReport {

std::string Describe() {
    AuroraMemoryReport report{};
    aurora_get_memory_report(&report);
    constexpr uint64_t MiB = 1024 * 1024;
    std::string text;
    char part[128];
    const auto add = [&](const char* separator) {
        if (!text.empty()) {
            text += separator;
        }
        text += part;
    };
    if (report.gpuDedicatedLimit != 0) {
        std::snprintf(part, sizeof(part), "GPU %llu of %llu MiB",
                      static_cast<unsigned long long>(report.gpuDedicatedUsed / MiB),
                      static_cast<unsigned long long>(report.gpuDedicatedLimit / MiB));
        add("; ");
    }
    if (report.gpuSharedLimit != 0) {
        std::snprintf(part, sizeof(part), "shared %llu of %llu MiB",
                      static_cast<unsigned long long>(report.gpuSharedUsed / MiB),
                      static_cast<unsigned long long>(report.gpuSharedLimit / MiB));
        add(", ");
    }
    if (report.ramTotal != 0) {
        if (report.ramAvailable != 0) {
            std::snprintf(part, sizeof(part), "RAM %llu MiB free of %llu MiB",
                          static_cast<unsigned long long>(report.ramAvailable / MiB),
                          static_cast<unsigned long long>(report.ramTotal / MiB));
        } else {
            std::snprintf(part, sizeof(part), "RAM %llu MiB",
                          static_cast<unsigned long long>(report.ramTotal / MiB));
        }
        add("; ");
    }
    if (report.processMemory != 0) {
        std::snprintf(part, sizeof(part), "this process %llu MiB",
                      static_cast<unsigned long long>(report.processMemory / MiB));
        add("; ");
    }
    return text.empty() ? std::string("not reported here") : text;
}

} // namespace MemoryReport
