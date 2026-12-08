#pragma once
#include <cstdint>
#include <string>

// Options > Mods: upscaled copies of the game's movies (hd_movie.h), downloaded from archive.org into a mod of their
// own, mods/Other M HD Movies <quality>: the folder the same zip makes when it is dropped in the mods folder. The zips
// there are stored, not compressed, so each movie's bytes are fetched straight into its file with HTTP ranges (curl,
// 64 MB at a time) and checked against the zip's CRC-32: no second copy on disk, and a stopped download continues
// where it was (mods/.downloading/<name>). Not on Android (no curl there).
namespace MovieDownload {
struct Pack {
    const char* quality;  // "1080p"
    const char* name;     // the mod's folder name, also the zip's name and its top folder
    uint64_t bytes;       // the zip's size on archive.org
};
constexpr int kPackCount = 3;
const Pack& GetPack(int pack);
bool Supported();

enum class OnDisk { None, Partial, Installed };
// Where `pack` stands on disk; `bytes`: what a partial download holds so far.
OnDisk Find(int pack, uint64_t* bytes = nullptr);

struct Status {
    int pack = -1;                 // the pack being downloaded, else -1
    uint64_t done = 0, total = 0;  // total is 0 while the zip's directory is read
    double bytesPerSecond = 0.0;
    int failedPack = -1;           // the last download that stopped on an error, and why
    std::string error;
};
Status Current();
// Downloads (or continues) `pack` on a worker. False with `why` when another download runs or the drive is short of
// room.
bool Start(int pack, std::string& why);
// Ends the download; what is done stays for Start to continue.
void Stop();
// Deletes an installed pack and any partial download of it. False with `why` while it downloads or on an error.
bool Remove(int pack, std::string& why);
// "5.3 GB"
std::string SizeText(uint64_t bytes);
} // namespace MovieDownload
