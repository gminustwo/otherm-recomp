#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

// Dolphin's RVZ disc images (Dolphin's docs/WiaAndRvz.md): a Wii disc's partitions are stored there decrypted ("Wii
// partition data is stored decrypted and with hashes removed"), so the port reads the game's files out of one without
// any key. Read here: RVZ with Zstandard (Dolphin's default) or no compression. Other images go to the player's
// DolphinTool (game_folder.cpp).
namespace RvzImage {

// Where the image's bytes come from: a file, or (Android) an open file descriptor from the system's file picker,
// which stays the caller's.
struct Source {
    std::filesystem::path path;
    int fd = -1;
};

struct Info {
    std::string id, title;  // from the disc header
    int revision = -1;
};

enum class Kind {
    NotRvz,       // another format
    Readable,     // a Wii disc this reads
    Unsupported,  // an RVZ this doesn't read (`why`): another compression, or not a Wii disc
};
// What `source` is; `info` is filled for an RVZ.
Kind Check(const Source& source, Info& info, std::string& why);

// Writes the disc's game partition into `folder` as Dolphin's Extract Entire Disc does: sys/ (boot.bin, bi2.bin,
// apploader.img, main.dol, fst.bin), files/, disc/ (header.bin, region.bin), ticket.bin, tmd.bin, cert.bin, h3.bin.
// Several worker threads; `progress(done, total)` in bytes, called from them. "" when done, else why not.
std::string Extract(const Source& source, const std::filesystem::path& folder,
                    const std::function<void(uint64_t, uint64_t)>& progress);

} // namespace RvzImage
