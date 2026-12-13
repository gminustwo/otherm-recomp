#pragma once

// Memory in use now, for the log's [perf] lines and crash files: the GPU's (aurora_get_memory_report: DXGI on
// Windows, amdgpu's counters on Linux / Steam Deck) and the system's.

#include <string>

namespace MemoryReport {

// "GPU 1450 of 2048 MiB, shared 120 of 3000 MiB; RAM 2100 MiB free of 5981 MiB; this process 1700 MiB", leaving out
// what the platform does not report.
std::string Describe();

// The same for a crash report, with the number of memory mappings on Linux and Android, where a process can run out of
// those ("mmap failed: Out of memory") with gigabytes free (#43). Counting them takes a while: not for every frame.
std::string DescribeForCrash();

} // namespace MemoryReport
