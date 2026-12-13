// The log's home folder filter. Run from a program inside a user folder with another USERPROFILE / HOME set:
//   clang++ -std=c++20 -Iruntime/include -Iruntime/third_party/toml11 runtime/tests/log_privacy_tests.cpp runtime/src/log_privacy.cpp -o <a folder
//   under your user folder>/log_privacy_tests && USERPROFILE='D:\Elsewhere\Sam' HOME=/elsewhere/sam <that program>
#include "log_privacy.h"
#include "runtime_config.h"

#include <cstdio>
#include <string>

static int g_failures = 0;

static void Check(const char* what, const std::string& got, const std::string& want) {
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s\n  got  %s\n  want %s\n", what, got.c_str(), want.c_str());
    }
}

int main() {
#if defined(_WIN32)
    const std::string token = "%USERPROFILE%", slash = "\\", named = "D:\\Elsewhere\\Sam";
    Check("user folder", LogPrivacy::UserFolderOf("C:\\Users\\Sam\\Games\\Other M"), "C:\\Users\\Sam");
    Check("user folder, other slashes and case", LogPrivacy::UserFolderOf("d:/users/Sam"), "d:/users/Sam");
    Check("shared folder", LogPrivacy::UserFolderOf("C:\\Users\\Public\\Games"), "");
    Check("no user folder", LogPrivacy::UserFolderOf("D:\\Games\\Other M"), "");
#else
    const std::string token = "~", slash = "/", named = "/elsewhere/sam";
    Check("user folder", LogPrivacy::UserFolderOf("/home/sam/games"), "/home/sam");
    Check("no user folder", LogPrivacy::UserFolderOf("/opt/games"), "");
#endif
    const std::string own = LogPrivacy::UserFolderOf(
        RuntimeConfigFile::PathToUtf8(RuntimeConfigFile::ExecutableDirectory().value()));
    if (own.empty()) {
        std::printf("run this from a program inside a user folder\n");
        return 2;
    }
    Check("the system's home folder", LogPrivacy::Hide("at " + named + slash + "a.txt"), "at " + token + slash + "a.txt");
    Check("the program's user folder", LogPrivacy::Hide("at " + own + slash + "a.txt"), "at " + token + slash + "a.txt");
    Check("at the end", LogPrivacy::Hide(own), token);
    Check("a longer name is another one", LogPrivacy::Hide(own + "uel" + slash + "a"), own + "uel" + slash + "a");

    const std::string text = "one " + own + slash + "x two " + named + " three " + own + "uel four " + own;
    const std::string want = "one " + token + slash + "x two " + token + " three " + own + "uel four " + token;
    for (size_t step = 1; step <= text.size(); ++step) {
        LogPrivacy::StreamFilter filter;
        std::string out;
        for (size_t at = 0; at < text.size(); at += step) out += filter.Feed(std::string_view(text).substr(at, step));
        out += filter.Finish();
        Check(("stream in pieces of " + std::to_string(step)).c_str(), out, want);
    }
    std::printf("%s\n", g_failures == 0 ? "all passed" : "failed");
    return g_failures != 0;
}
