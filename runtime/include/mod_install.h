#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

// Mods live in <UserData>/mods/<name>: files/ replaces game files (riivolution.cpp), textures/ replaces textures,
// movies/ holds HD copies of movies (hd_movie.h), a Riivolution pack (or Other M Redux's own files) says what it
// replaces. A .zip dropped in the mods folder is
// unpacked into its own mod folder at the next start: one with textures/ or code/ before the window opens (those
// load with it), any other on a worker while the start screen shows its progress; the game boots once it is done.
// A file named "disabled" inside a mod folder turns it off (the Options menu's Mods page).
namespace ModInstall {
struct Mod {
    std::string name;
    bool enabled = true;
};
std::filesystem::path Folder();
// At start, before the window opens.
void StartInstallingDroppedZips();
// Options > Mods > Refresh: zips dropped in the mods folder since the start, all unpacked on the worker (a mod with
// textures/ or code/ then applies at the next start; HD movies at once). False when there are none or the worker is
// still busy.
bool InstallDroppedZipsNow();
size_t DroppedZipCount();  // zips in the mods folder not unpacked yet
struct InstallStatus {
    bool busy = false;
    std::string name;        // the zip being unpacked
    float fraction = -1.0f;  // 0..1, -1 while its directory is read
    int queued = 0;          // zips after it
};
InstallStatus Installing();
// Before the game reads its files: waits for the worker. The mods it installed this start.
std::vector<std::string> WaitForInstalls();
std::vector<Mod> List();
void SetEnabled(const std::string& name, bool enabled);
// A file in a zip's central directory (zip64 values filled in; '/' separates folders in the name).
struct ZipEntry {
    std::string name;
    uint16_t method = 0;  // 0 stored, 8 deflated
    uint32_t crc = 0;
    uint64_t packed = 0, size = 0, local = 0;  // `local`: where its local header starts
};
// Reads `size` bytes at `at` of the zip: a file on disk, or ranges of one on a server (movie_download.cpp).
using ZipReader = std::function<bool(uint64_t at, void* out, size_t size)>;
bool ReadZipDirectory(uint64_t zipSize, const ZipReader& read, std::vector<ZipEntry>& entries, std::string& error);
// Unpacks `zip` into `dest`, refusing entries that would land outside it, streaming each file (store or deflate,
// zip64 too). False with `error` on failure.
bool ExtractZip(const std::filesystem::path& zip, const std::filesystem::path& dest, std::string& error,
                const std::function<void(uint64_t done, uint64_t total)>& progress = {});
// OTHERM_SELFTEST=1: a wrapped mod zip unpacks, one slipping out of its folder is refused, Redux's layout and a zip of
// HD movie copies alone are mods.
bool SelfCheck();
} // namespace ModInstall
