#include "log_privacy.h"

#include "runtime_config.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <vector>

namespace LogPrivacy {
namespace {

struct Home {
    std::string path;   // without a trailing slash
    std::string token;  // what the log shows instead
};

bool SameChar(char a, char b) {
    if ((a == '/' || a == '\\') && (b == '/' || b == '\\')) {
        return true;
    }
#if defined(_WIN32)
    // Windows paths ignore case: ASCII letters fold, other bytes (UTF-8) compare as they are.
    return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
#else
    return a == b;
#endif
}

// How many characters of the home folder's path match `text` from `at` (up to its whole length).
size_t MatchLength(std::string_view text, size_t at, const std::string& home) {
    size_t n = 0;
    while (n < home.size() && at + n < text.size() && SameChar(text[at + n], home[n])) {
        ++n;
    }
    return n;
}

// Whether a character after a match ends the folder's name: "C:\Users\Sam" is not the start of "C:\Users\Samuel".
bool EndsName(char c) {
    const auto u = static_cast<unsigned char>(c);
    return !(std::isalnum(u) || c == '_' || c == '-' || u >= 0x80);
}

#if defined(_WIN32)
constexpr const char* kToken = "%USERPROFILE%";
#else
constexpr const char* kToken = "~";
#endif

void AddHome(std::vector<Home>& homes, std::string path) {
    while (!path.empty() && (path.back() == '/' || path.back() == '\\')) {
        path.pop_back();
    }
    // A root or a drive ("/", "C:") names no one.
    if (path.size() < 4) {
        return;
    }
    for (const Home& home : homes) {
        if (home.path.size() == path.size() && MatchLength(path, 0, home.path) == path.size()) {
            return;
        }
    }
    homes.push_back({std::move(path), kToken});
}

// The home folder the system names, and the ones the game's own folders are in: a launcher may start the game with
// another USERPROFILE, and the log of #53 then named the player 445 times.
const std::vector<Home>& GetHomes() {
    static const std::vector<Home> homes = [] {
        std::vector<Home> list;
#if !defined(__ANDROID__)
#if defined(_WIN32)
        if (const wchar_t* profile = _wgetenv(L"USERPROFILE")) {
            AddHome(list, RuntimeConfigFile::PathToUtf8(std::filesystem::path(profile)));
        }
#else
        if (const char* value = std::getenv("HOME")) {
            AddHome(list, value);
        }
#endif
        const auto addFolder = [&](const std::optional<std::filesystem::path>& folder) {
            if (folder) {
                AddHome(list, UserFolderOf(RuntimeConfigFile::PathToUtf8(*folder)));
            }
        };
        std::error_code ec;
        addFolder(RuntimeConfigFile::ExecutableDirectory());
        addFolder(RuntimeConfigFile::AppImageDirectory());
        addFolder(RuntimeConfigFile::LauncherDataDirectory());
        if (const auto current = std::filesystem::current_path(ec); !ec) {
            addFolder(current);
        }
#endif
        // The longest first: one may be inside another.
        std::stable_sort(list.begin(), list.end(),
                         [](const Home& a, const Home& b) { return a.path.size() > b.path.size(); });
        return list;
    }();
    return homes;
}

// Appends text[0, end) with the home folders replaced; a match may run past `end` (it is consumed whole). The character
// after a match decides; past the text's end, `endsAtEnd` does. Returns where it stopped.
size_t HideInto(std::string& out, std::string_view text, size_t end, bool endsAtEnd) {
    size_t i = 0;
    while (i < end) {
        const Home* found = nullptr;
        for (const Home& home : GetHomes()) {
            if (MatchLength(text, i, home.path) != home.path.size()) {
                continue;
            }
            const size_t after = i + home.path.size();
            if (after < text.size() ? EndsName(text[after]) : endsAtEnd) {
                found = &home;
                break;
            }
        }
        if (found != nullptr) {
            out += found->token;
            i += found->path.size();
            continue;
        }
        out += text[i++];
    }
    return i;
}

} // namespace

std::string UserFolderOf(std::string_view path) {
    size_t name = std::string_view::npos;
    const auto startsWith = [&](size_t at, const std::string& root) {
        return MatchLength(path, at, root) == root.size();
    };
#if defined(_WIN32)
    if (path.size() > 2 && path[1] == ':' && startsWith(2, "\\Users\\")) {
        name = 9;
    }
#else
    for (const char* root : {"/home/", "/var/home/", "/Users/"}) {
        if (startsWith(0, root)) {
            name = std::strlen(root);
            break;
        }
    }
#endif
    if (name == std::string_view::npos) {
        return {};
    }
    const size_t end = path.find_first_of("/\\", name);
    const std::string_view user = path.substr(name, end == std::string_view::npos ? end : end - name);
    // Folders everyone shares name no one.
    for (const std::string shared : {"Public", "Default", "All Users", "Shared"}) {
        if (user.size() == shared.size() && MatchLength(user, 0, shared) == shared.size()) {
            return {};
        }
    }
    return user.empty() ? std::string() : std::string(path.substr(0, name + user.size()));
}

std::string Hide(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    HideInto(out, text, text.size(), true);
    return out;
}

std::string StreamFilter::Feed(std::string_view chunk) {
    const auto& homes = GetHomes();
    if (homes.empty()) {
        return std::string(chunk);
    }
    pending_.append(chunk);
    // Keep back the longest tail that is the start of a home folder's path (the whole path too: the next character
    // says whether the name ends there).
    size_t hold = 0;
    for (const Home& home : homes) {
        for (size_t k = std::min(home.path.size(), pending_.size()); k > hold; --k) {
            if (MatchLength(pending_, pending_.size() - k, home.path) == k) {
                hold = k;
                break;
            }
        }
    }
    std::string out;
    out.reserve(pending_.size());
    const size_t stopped = HideInto(out, pending_, pending_.size() - hold, false);
    pending_.erase(0, stopped);
    return out;
}

std::string StreamFilter::Finish() {
    std::string out = Hide(pending_);
    pending_.clear();
    return out;
}

} // namespace LogPrivacy
