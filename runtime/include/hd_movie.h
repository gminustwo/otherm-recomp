#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

// HD movie replacements: an upscaled copy of one of the game's Sofdec movies (movie/<name>.sfd) as AV1 in an IVF file,
// <name>.ivf, plays in place of the game's 640x480 picture. The game still plays its own movie: its sound, timing,
// subtitles, skip and end are untouched. Each frame the port reads which movie frame the game shows and hands aurora
// the matching picture of the copy (AuroraSetMoviePicture), decoded ahead on a worker by dav1d. Any size and frame
// rate: a 59.94 FPS copy of a 29.97 FPS movie shows its in-between frames on the retraces between the game's.
//
// Where copies are looked for: <UserData>/movies, then the movies/ folder of each enabled mod. A movie a mod replaces
// (Riivolution) only takes a copy from that mod's own movies/ folder, since one made from the original would not
// match it. [video] hd_movies = false (Options > Display > HD movies) turns them off.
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
size_t InstalledCount();         // .ivf files there (counted once, at the first call)
} // namespace HdMovie
