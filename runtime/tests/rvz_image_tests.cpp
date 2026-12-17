// Extracts an .rvz with RvzImage (runtime/src/rvz_image.cpp) and compares the result with a folder Dolphin's
// Extract Entire Disc (or DolphinTool extract -g) made from the same disc: every folder and file, byte for byte.
//
//   clang++ -std=c++20 -O2 -DOTHERM_HAVE_ZSTD -Iruntime/include -Idependencies/zstd/lib
//       runtime/tests/rvz_image_tests.cpp runtime/src/rvz_image.cpp build/_deps/zstd-build/lib/libzstd.a
//   rvz_image_tests <image.rvz> <output folder> [<Dolphin's DATA folder>]
#include "rvz_image.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::set<std::string> Tree(const fs::path& root) {
    std::set<std::string> entries;
    for (const auto& entry : fs::recursive_directory_iterator(root))
        entries.insert((entry.is_directory() ? "d " : "f ") + entry.path().lexically_relative(root).generic_string());
    return entries;
}

bool SameBytes(const fs::path& a, const fs::path& b) {
    if (fs::file_size(a) != fs::file_size(b)) return false;
    std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
    std::vector<char> ba(1 << 20), bb(1 << 20);
    while (fa && fb) {
        fa.read(ba.data(), std::streamsize(ba.size()));
        fb.read(bb.data(), std::streamsize(bb.size()));
        if (fa.gcount() != fb.gcount() || !std::equal(ba.begin(), ba.begin() + fa.gcount(), bb.begin())) return false;
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: rvz_image_tests <image.rvz> <output folder> [<Dolphin's DATA folder>]\n");
        return 2;
    }
    const RvzImage::Source source{fs::path(argv[1])};
    RvzImage::Info info;
    std::string why;
    const RvzImage::Kind kind = RvzImage::Check(source, info, why);
    std::printf("check: %s, id %s, revision %d, title \"%s\"%s%s\n",
                kind == RvzImage::Kind::Readable ? "readable" : kind == RvzImage::Kind::NotRvz ? "not an rvz" : "unsupported",
                info.id.c_str(), info.revision, info.title.c_str(), why.empty() ? "" : ": ", why.c_str());
    if (kind != RvzImage::Kind::Readable) return 1;

    const fs::path out = fs::path(argv[2]);
    fs::remove_all(out);
    const auto start = std::chrono::steady_clock::now();
    int lastPercent = -1;
    const std::string error = RvzImage::Extract(source, out, [&](uint64_t done, uint64_t total) {
        const int percent = int(done * 100 / (total ? total : 1));
        if (percent / 10 != lastPercent / 10) {
            lastPercent = percent;
            std::printf("  %d%%\n", percent);
            std::fflush(stdout);
        }
    });
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("extract: %s in %.1f s\n", error.empty() ? "done" : error.c_str(), seconds);
    if (!error.empty()) return 1;
    if (argc < 4) return 0;

    const fs::path reference = fs::path(argv[3]);
    const std::set<std::string> ours = Tree(out), theirs = Tree(reference);
    int problems = 0;
    for (const std::string& entry : theirs)
        if (!ours.count(entry) && problems++ < 20) std::printf("  missing: %s\n", entry.c_str());
    for (const std::string& entry : ours)
        if (!theirs.count(entry) && problems++ < 20) std::printf("  extra: %s\n", entry.c_str());
    size_t files = 0;
    uintmax_t bytes = 0;
    for (const std::string& entry : theirs) {
        if (entry[0] != 'f' || !ours.count(entry)) continue;
        const std::string rel = entry.substr(2);
        ++files;
        bytes += fs::file_size(reference / rel);
        if (!SameBytes(out / rel, reference / rel) && problems++ < 40) std::printf("  differs: %s\n", rel.c_str());
    }
    std::printf("compare: %zu entries vs %zu, %zu files (%.2f GB) compared, %d problem(s)\n", ours.size(), theirs.size(),
                files, double(bytes) / 1e9, problems);
    return problems == 0 ? 0 : 1;
}
