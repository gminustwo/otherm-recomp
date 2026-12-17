// The game's main program in guest memory before it starts, read from the player's own copy: Disc/DATA/sys/main.dol,
// which Setup wrote from their disc image (game_folder.cpp, disc_image.cpp). It must be the file the translation was
// made from (the SHA-256 project/recomp.yml pins); its sections go where the Wii's apploader puts them and its BSS
// stays zero, as guest memory starts. The releases carry none of the game's bytes.
//
// game.rel is not placed here: the game loads it itself while it boots (0x80006E58 reads files/rel/Release/game.rel
// into the arena and OSLinkFixed links it) at the address otherm_rel_pin.cpp pins, the one it was translated for.
//
// SystemBridge::Initialize loads it when the game is set up; on a first start Setup runs on the start screen, and the
// program loads it before the game starts (main.cpp).
#include "memory.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <cryptopp/sha.h>

#include <array>
#include <cstdlib>
#include <utility>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

// project/recomp.yml inputs.dol.sha256: Metroid: Other M, USA (R3OE01), revision 1; revision 0's is the same.
constexpr char kMainDolSha256[] = "8aa8be89f491ddc70ba52efb42171140184c0ad25fe056b0e08e8eaa67841a22";
constexpr int kTextSections = 7, kDataSections = 11, kSections = kTextSections + kDataSections;

bool g_loaded = false;
std::string g_problem;

uint32_t Be32(const uint8_t* p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

std::string Sha256Hex(const std::vector<uint8_t>& bytes) {
    std::array<uint8_t, CryptoPP::SHA256::DIGESTSIZE> digest{};
    CryptoPP::SHA256().CalculateDigest(digest.data(), bytes.data(), bytes.size());
    std::string text;
    char hex[3];
    for (const uint8_t b : digest) {
        std::snprintf(hex, sizeof hex, "%02x", b);
        text += hex;
    }
    return text;
}

bool Load() {
    const std::filesystem::path path = RuntimeConfigFile::ResolvedDvdRoot() / "sys" / "main.dol";
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        g_problem = "the game's files have no sys/main.dol (" + RuntimeConfigFile::PathToUtf8(path) + ")";
        return false;
    }
    const std::vector<uint8_t> dol((std::istreambuf_iterator<char>(in)), {});
    const std::string sha = Sha256Hex(dol);
    if (sha != kMainDolSha256) {
        g_problem = "sys/main.dol is not the USA game's (revision 0 or 1; SHA-256 " + sha + ")";
        return false;
    }
    if (dol.size() < 0x100) {
        g_problem = "sys/main.dol is too short";
        return false;
    }
    uint32_t loaded = 0;
    for (int i = 0; i < kSections; ++i) {
        const uint32_t offset = Be32(&dol[0x00 + 4 * i]), address = Be32(&dol[0x48 + 4 * i]),
                       size = Be32(&dol[0x90 + 4 * i]);
        if (size == 0) continue;
        if (uint64_t(offset) + size > dol.size() || !Memory::Contains(address, size)) {
            g_problem = "sys/main.dol has a section outside the file or guest memory";
            return false;
        }
        std::memcpy(Memory::GetPointer(address, size), dol.data() + offset, size);
        loaded += size;
    }
    RT_LOGF(RT_TAG_RUNTIME, "game image: main.dol from the game's files (%u bytes in its sections, SHA-256 matches); "
                            "game.rel comes when the game loads it\n", loaded);
    return true;
}

}  // namespace

// SystemBridge::Initialize and main.cpp: loads the main program once; false (with the reason in the log) while the
// game's files are not set up or are not the right game.
extern "C" void InitializeDataSections() {
    if (g_loaded) return;
    // OTHERM_TEST_GAME_IMAGE_LATE=1 (tests): the first call (SystemBridge::Initialize) leaves it to the one before the
    // game starts, as on a first start whose Setup runs on the start screen.
    static bool first = true;
    if (std::exchange(first, false) && std::getenv("OTHERM_TEST_GAME_IMAGE_LATE") != nullptr) {
        RT_LOGF(RT_TAG_RUNTIME, "game image: left for later (OTHERM_TEST_GAME_IMAGE_LATE)\n");
        return;
    }
    g_loaded = Load();
    if (!g_loaded) RT_LOGF(RT_TAG_RUNTIME, "game image: not loaded yet: %s\n", g_problem.c_str());
}

extern "C" bool IsDataSectionsInitialized() { return g_loaded; }

// Why the main program isn't in memory (empty once it is).
extern "C" const char* GameImageProblem() { return g_loaded ? "" : g_problem.c_str(); }
