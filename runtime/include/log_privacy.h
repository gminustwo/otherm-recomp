#pragma once

// The log never shows the player's home folder: players attach it to public issues as it is. Its path becomes
// %USERPROFILE% (Windows) or ~ (Linux, macOS), and so does the user folder the game is in, whichever slashes it is written with and (Windows) in any letter case.
// Android's app folders hold no name, so nothing changes there.

#include <string>
#include <string_view>

namespace LogPrivacy {

// `text` with the home folder's path replaced.
std::string Hide(std::string_view text);

// The user folder `path` is in: C:/Users/Sam for C:/Users/Sam/Games, /home/sam for /home/sam/games. Empty when it is in
// none, or in one everyone shares.
std::string UserFolderOf(std::string_view path);

// For a stream cut at arbitrary points (a pipe read): Feed gives what can be written now and keeps back a tail that
// may be the start of the home folder's path (usually nothing); Finish gives that tail at the end.
class StreamFilter {
public:
    std::string Feed(std::string_view chunk);
    std::string Finish();

private:
    std::string pending_;
};

} // namespace LogPrivacy
