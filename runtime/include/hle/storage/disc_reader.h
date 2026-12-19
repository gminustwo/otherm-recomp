#pragma once

#include "hle/dvd_contract.h"

#include <cstdint>
#include <filesystem>
#include <vector>

// Reads the game's files for the DVD calls (hle/storage/dvd.cpp).
//
// The game's reads run on the one host thread every guest thread shares, so a slow read stalls the frame. Files stay
// open between reads, and while the game reads through a large file (a movie, music) a thread of its own reads the next
// megabytes, so they wait in the system's file cache before the game asks (GitHub #77: a slow drive stalled a movie for
// 300-650 ms at each of its reads, one about every 4.3 s).
namespace DiscReader {

// The bytes [offset, offset + length) of a file, or why not; `destination` is left alone on a failure.
bool Read(const std::filesystem::path& path, uint64_t offset, uint32_t length, std::vector<uint8_t>& destination,
          DvdReadContract::HostReadFailure& failure);

// Windows: reads these files once, in the background at the lowest priority, so the system's file cache holds them when
// the game asks. The system takes that memory back whenever something needs it; nothing of it counts as the game's.
void WarmUp(std::vector<std::filesystem::path> paths);

}  // namespace DiscReader
