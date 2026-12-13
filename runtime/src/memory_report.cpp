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

std::string DescribeForCrash() {
    std::string text = Describe();
#if defined(__linux__)
    const auto readNumber = [](const char* path) {
        unsigned long long value = 0;
        if (FILE* file = std::fopen(path, "r")) {
            if (std::fscanf(file, "%llu", &value) != 1) value = 0;
            std::fclose(file);
        }
        return value;
    };
    if (FILE* file = std::fopen("/proc/self/maps", "r")) {
        unsigned long long mappings = 0;
        char buffer[4096];
        size_t got = 0;
        while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
            for (size_t i = 0; i < got; ++i) mappings += buffer[i] == '\n';
        }
        std::fclose(file);
        char part[96];
        const unsigned long long most = readNumber("/proc/sys/vm/max_map_count");
        if (most != 0) {
            std::snprintf(part, sizeof(part), "; %llu of %llu memory mappings", mappings, most);
        } else {
            std::snprintf(part, sizeof(part), "; %llu memory mappings (the limit is usually 65530)", mappings);
        }
        text += part;
    }
#endif
    return text;
}

} // namespace MemoryReport
