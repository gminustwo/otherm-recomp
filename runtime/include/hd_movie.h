#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

// HD movie replacements: an upscaled copy of one of the game's Sofdec movies (movie/<name>.sfd) as AV1 in an IVF file,
// <name>.ivf, or any video ffmpeg reads in an MP4 file (<name>.mp4, when the build found ffmpeg), plays in place of the game's 640x480 picture. The game still plays its own movie: its sound, timing,
// subtitles, skip and end are untouched. Each frame the port reads which movie frame the game shows and hands aurora
// the matching picture of the copy (AuroraSetMoviePicture), decoded ahead on a worker by dav1d (IVF) or ffmpeg (MP4). Any size and frame
// rate: a 59.94 FPS copy of a 29.97 FPS movie shows its in-between frames on the retraces between the game's.
//
// Where copies are looked for: <UserData>/movies, then the movies/ folder of each enabled mod (a mod can be just that
// folder: a set of HD copies). A movie a mod replaces (Riivolution) only takes a copy from that mod's own movies/
// folder, since one made from the original would not match it. [video] hd_movies = false (Options > Textures > HD
// movies) turns them off.
namespace HdMovie {
// The game's movie player update (hle/otherm_movie.cpp), once a game frame for each player whose movie is preparing
// (status 1) or playing (status 2).
void Update(uint32_t player, int32_t status);
// That player's movie ended, was skipped or failed: its Sofdec handle is about to be destroyed.
void Ended(uint32_t player);
// No movie has been updated for a few frames (a state load, a scene change): drop whatever is up.
void StopAll();

bool Enabled();
void SetEnabled(bool enabled);
std::filesystem::path Folder();  // <UserData>/movies

// The copies there are: .ivf files in <UserData>/movies and in the enabled mods' movies/ folders. Read again when the
// last count is over two seconds old (Options asks every frame it is up).
struct Copies {
    size_t movies = 0;  // movies with a copy (one in movies/ and one in a mod count once)
    size_t own = 0;     // in <UserData>/movies
    std::vector<std::pair<std::string, size_t>> mods;  // enabled mods with copies, by name, and how many each
};
Copies InstalledCopies();
// Where they are, for Options: "the movies folder", "the mod <name>", "the movies folder and the mods <a>, <b>".
std::string DescribeSources(const Copies& copies);
// At boot, once the mods are installed: a [movie] line with the copies and where they are.
void LogCopies();
} // namespace HdMovie
