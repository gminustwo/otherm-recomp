#include "log_privacy.h"

#include "runtime_config.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>

namespace LogPrivacy {
namespace {

struct Home {
    std::string path;   // without a trailing slash; empty: nothing to hide
    std::string token;  // what the log shows instead
};

const Home& GetHome() {
    static const Home home = [] {
        Home h;
#if defined(_WIN32)
        if (const wchar_t* profile = _wgetenv(L"USERPROFILE")) {
            h.path = RuntimeConfigFile::PathToUtf8(std::filesystem::path(profile));
        }
        h.token = "%USERPROFILE%";
#elif !defined(__ANDROID__)
        if (const char* value = std::getenv("HOME")) {
            h.path = value;
        }
        h.token = "~";
#endif
        while (!h.path.empty() && (h.path.back() == '/' || h.path.back() == '\\')) {
            h.path.pop_back();
        }
        // A root or a drive ("/", "C:") names no one.
        if (h.path.size() < 4) {
            h.path.clear();
        }
        return h;
    }();
    return home;
}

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

// Appends text[0, end) with the home folder replaced; a match may run past `end` (it is consumed whole). The character
// after a match decides; past the text's end, `endsAtEnd` does. Returns where it stopped.
size_t HideInto(std::string& out, std::string_view text, size_t end, bool endsAtEnd) {
    const Home& home = GetHome();
    size_t i = 0;
    while (i < end) {
        const size_t n = MatchLength(text, i, home.path);
        if (n == home.path.size()) {
            const size_t after = i + n;
            if (after < text.size() ? EndsName(text[after]) : endsAtEnd) {
                out += home.token;
                i = after;
                continue;
            }
        }
        out += text[i++];
    }
    return i;
}

} // namespace

std::string Hide(std::string_view text) {
    if (GetHome().path.empty()) {
        return std::string(text);
    }
    std::string out;
    out.reserve(text.size());
    HideInto(out, text, text.size(), true);
    return out;
}

std::string StreamFilter::Feed(std::string_view chunk) {
    const Home& home = GetHome();
    if (home.path.empty()) {
        return std::string(chunk);
    }
    pending_.append(chunk);
    // Keep back the longest tail that is the start of the home folder's path (the whole path too: the next character
    // says whether the name ends there).
    size_t hold = 0;
    for (size_t k = std::min(home.path.size(), pending_.size()); k > 0; --k) {
        if (MatchLength(pending_, pending_.size() - k, home.path) == k) {
            hold = k;
            break;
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
