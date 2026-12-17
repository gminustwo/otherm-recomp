// Reads Dolphin's RVZ disc images. See rvz_image.h.
//
// Follows Dolphin Emulator's docs/WiaAndRvz.md and its reader, DiscIO/WIABlob.cpp and DiscIO/WIACompression.cpp
// (Copyright 2018, 2020 Dolphin Emulator Project, GPL-2.0-or-later), and DiscIO/LaggedFibonacciGenerator.cpp
// (CC0-1.0); https://github.com/dolphin-emu/dolphin.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "rvz_image.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fstream>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#if defined(OTHERM_HAVE_ZSTD)
#include <zstd.h>
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

// The format as Dolphin's docs/WiaAndRvz.md describes it and as Dolphin's reader (WIABlob.cpp, WIACompression.cpp,
// LaggedFibonacciGenerator.cpp) decodes it. A Wii partition's data is kept without its hashes: 0x7C00 bytes of each
// 0x8000-byte block, in groups of `chunk_size` worth of blocks; everything else on the disc (headers, partition
// tables, tickets, TMDs) is "raw data" in groups of `chunk_size` bytes. A group is compressed on its own, partition
// groups start with hash exception lists (skipped here), and RVZ may "pack" a group: runs of plain bytes and runs of
// the disc's pseudo-random padding, which is regenerated from a seed.
namespace RvzImage {
namespace {

namespace fs = std::filesystem;

constexpr uint64_t kBlockTotal = 0x8000;   // a Wii disc block
constexpr uint64_t kBlockData = 0x7C00;    // its data without the hashes
constexpr uint64_t kGroupData = 0x1F0000;  // 64 blocks' data: one hash exception list per this much
// The most one hash exception list takes: a count, then up to 52 hashes for each of 64 blocks (22 bytes each).
constexpr size_t kMaxExceptionList = 2 + 52 * 64 * 22;
constexpr uint32_t kCompressionNone = 0, kCompressionZstd = 5;

uint16_t Be16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
uint32_t Be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
uint64_t Be64(const uint8_t* p) { return (uint64_t(Be32(p)) << 32) | Be32(p + 4); }

// Reads at offsets. One per thread: each opens the file itself; a picked descriptor is shared (pread).
class File {
public:
    explicit File(const Source& source) {
#if defined(_WIN32)
        m_handle = CreateFileW(source.path.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
#else
        if (source.fd >= 0) {
            m_fd = source.fd;
        } else {
            m_fd = open(source.path.c_str(), O_RDONLY | O_CLOEXEC);
            m_owned = m_fd >= 0;
        }
#endif
    }
    ~File() {
#if defined(_WIN32)
        if (m_handle != INVALID_HANDLE_VALUE) CloseHandle(m_handle);
#else
        if (m_owned) close(m_fd);
#endif
    }
    File(const File&) = delete;
    File& operator=(const File&) = delete;

    bool IsOpen() const {
#if defined(_WIN32)
        return m_handle != INVALID_HANDLE_VALUE;
#else
        return m_fd >= 0;
#endif
    }

    bool ReadAt(uint64_t offset, void* out, size_t size) {
        auto* to = static_cast<uint8_t*>(out);
        while (size > 0) {
            const size_t want = std::min<size_t>(size, size_t(1) << 30);
#if defined(_WIN32)
            OVERLAPPED at{};
            at.Offset = DWORD(offset);
            at.OffsetHigh = DWORD(offset >> 32);
            DWORD got = 0;
            if (!ReadFile(m_handle, to, DWORD(want), &got, &at) || got == 0) return false;
#else
            const ssize_t got = pread(m_fd, to, want, off_t(offset));
            if (got <= 0) return false;
#endif
            to += got;
            offset += uint64_t(got);
            size -= size_t(got);
        }
        return true;
    }

private:
#if defined(_WIN32)
    HANDLE m_handle = INVALID_HANDLE_VALUE;
#else
    int m_fd = -1;
    bool m_owned = false;
#endif
};

struct PartitionData {
    uint32_t firstSector = 0, sectors = 0, groupIndex = 0, groups = 0;
};
struct Partition {
    std::array<PartitionData, 2> data;
};
struct RawData {
    uint64_t offset = 0, size = 0;
    uint32_t groupIndex = 0, groups = 0;
};
struct GroupEntry {
    uint32_t offset4 = 0;     // its place in the file / 4
    uint32_t size = 0;        // stored bytes; the top bit: compressed
    uint32_t packedSize = 0;  // the packed stream's size, 0 when not packed
};

struct Layout {
    uint64_t discSize = 0;
    uint32_t compression = 0;
    uint32_t chunkSize = 0;
    std::array<uint8_t, 0x80> discHeader{};
    uint32_t partitionCount = 0, partitionEntrySize = 0;
    uint64_t partitionsAt = 0;
    uint32_t rawCount = 0, rawStoredSize = 0;
    uint64_t rawAt = 0;
    uint32_t groupCount = 0, groupStoredSize = 0;
    uint64_t groupsAt = 0;
    std::vector<Partition> partitions;
    std::vector<RawData> raw;
    std::vector<GroupEntry> groups;
};

#if defined(OTHERM_HAVE_ZSTD)
class Zstd {
public:
    Zstd() : m_ctx(ZSTD_createDCtx()) {}
    ~Zstd() { ZSTD_freeDCtx(m_ctx); }
    Zstd(const Zstd&) = delete;
    Zstd& operator=(const Zstd&) = delete;

    // One compressed piece into `out`, which it may not make longer than `limit`.
    bool Decompress(const uint8_t* in, size_t size, std::vector<uint8_t>& out, size_t limit) {
        if (m_ctx == nullptr) return false;
        out.resize(limit);
        ZSTD_DCtx_reset(m_ctx, ZSTD_reset_session_only);
        ZSTD_inBuffer input{in, size, 0};
        ZSTD_outBuffer output{out.data(), out.size(), 0};
        for (;;) {
            const size_t inBefore = input.pos, outBefore = output.pos;
            const size_t left = ZSTD_decompressStream(m_ctx, &output, &input);
            if (ZSTD_isError(left)) return false;
            if (left == 0) break;
            if (input.pos == inBefore && output.pos == outBefore) return false;  // cut short, or longer than it may be
        }
        out.resize(output.pos);
        return true;
    }

private:
    ZSTD_DCtx* m_ctx;
};
#else
class Zstd {
public:
    bool Decompress(const uint8_t*, size_t, std::vector<uint8_t>&, size_t) { return false; }
};
#endif

// The disc's padding generator (Dolphin's LaggedFibonacciGenerator): what a packed group's "junk" runs hold.
class Lfg {
public:
    static constexpr size_t kSeedBytes = 17 * 4;

    void SetSeed(const uint8_t* seed) {
        m_position = 0;
        for (size_t i = 0; i < 17; ++i) m_words[i] = Be32(seed + i * 4);
        for (size_t i = 17; i < kK; ++i)
            m_words[i] = (m_words[i - 17] << 23) ^ (m_words[i - 16] >> 9) ^ m_words[i - 1];
        // As Dolphin does: the output's odd shift (18 in place of 16) and its byte order applied once, here; the
        // steps below are XORs, which commute with both.
        for (uint32_t& word : m_words) {
            const uint32_t v = (word & 0xFF00FFFFu) | ((word >> 2) & 0x00FF0000u);
            const uint8_t bytes[4] = {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)};
            std::memcpy(&word, bytes, sizeof(word));
        }
        for (int i = 0; i < 4; ++i) Step();
    }

    void Forward(size_t count) {
        m_position += count;
        while (m_position >= kK * 4) {
            Step();
            m_position -= kK * 4;
        }
    }

    void GetBytes(size_t count, uint8_t* out) {
        while (count > 0) {
            const size_t length = std::min(count, kK * 4 - m_position);
            std::memcpy(out, reinterpret_cast<const uint8_t*>(m_words.data()) + m_position, length);
            m_position += length;
            count -= length;
            out += length;
            if (m_position == kK * 4) {
                Step();
                m_position = 0;
            }
        }
    }

private:
    static constexpr size_t kK = 521, kJ = 32;

    void Step() {
        for (size_t i = 0; i < kJ; ++i) m_words[i] ^= m_words[i + kK - kJ];
        for (size_t i = kJ; i < kK; ++i) m_words[i] ^= m_words[i - kJ];
    }

    std::array<uint32_t, kK> m_words{};
    size_t m_position = 0;
};

const char* CompressionName(uint32_t compression) {
    switch (compression) {
    case 1: return "Purge";
    case 2: return "bzip2";
    case 3: return "LZMA";
    case 4: return "LZMA2";
    default: return "an unknown method";
    }
}

// The two headers: whether this is an RVZ the port reads, and the disc's name.
Kind ReadHeaders(File& file, Layout& layout, Info& info, std::string& why) {
    uint8_t head[0x48];
    if (!file.ReadAt(0, head, sizeof(head))) return Kind::NotRvz;
    if (std::memcmp(head, "WIA\x01", 4) == 0) {
        why = "a .wia image (the port reads .rvz itself)";
        return Kind::Unsupported;
    }
    if (std::memcmp(head, "RVZ\x01", 4) != 0) return Kind::NotRvz;
    const uint32_t discSize = Be32(head + 0x0C);
    layout.discSize = Be64(head + 0x24);
    if (discSize < 0xD4 || discSize > 0x10000) {
        why = "its header is damaged";
        return Kind::Unsupported;
    }
    std::vector<uint8_t> disc(discSize);
    if (!file.ReadAt(0x48, disc.data(), disc.size())) {
        why = "its header could not be read";
        return Kind::Unsupported;
    }
    const uint8_t* d = disc.data();
    std::memcpy(layout.discHeader.data(), d + 0x10, layout.discHeader.size());
    const uint8_t* header = layout.discHeader.data();
    info.id.assign(reinterpret_cast<const char*>(header), strnlen(reinterpret_cast<const char*>(header), 6));
    info.title.assign(reinterpret_cast<const char*>(header + 0x20), strnlen(reinterpret_cast<const char*>(header + 0x20), 0x60));
    info.revision = header[7];
    layout.compression = Be32(d + 0x04);
    layout.chunkSize = Be32(d + 0x0C);
    layout.partitionCount = Be32(d + 0x90);
    layout.partitionEntrySize = Be32(d + 0x94);
    layout.partitionsAt = Be64(d + 0x98);
    layout.rawCount = Be32(d + 0xB4);
    layout.rawAt = Be64(d + 0xB8);
    layout.rawStoredSize = Be32(d + 0xC0);
    layout.groupCount = Be32(d + 0xC4);
    layout.groupsAt = Be64(d + 0xC8);
    layout.groupStoredSize = Be32(d + 0xD0);
    if (Be32(d) != 2) {
        why = "not a Wii disc";
        return Kind::Unsupported;
    }
    if (layout.compression != kCompressionNone && layout.compression != kCompressionZstd) {
        why = std::string("compressed with ") + CompressionName(layout.compression) +
              " (the port reads Zstandard, Dolphin's default)";
        return Kind::Unsupported;
    }
#if !defined(OTHERM_HAVE_ZSTD)
    if (layout.compression == kCompressionZstd) {
        why = "compressed with Zstandard, which this build can't read";
        return Kind::Unsupported;
    }
#endif
    if (layout.chunkSize == 0 || layout.chunkSize % kBlockTotal != 0 || layout.partitionCount > 64 ||
        layout.partitionEntrySize > 0x1000 || layout.rawCount > 0x10000 || layout.groupCount > 0x1000000) {
        why = "its header is damaged";
        return Kind::Unsupported;
    }
    return Kind::Readable;
}

// A table stored with the disc's compression.
bool ReadTable(File& file, Zstd& zstd, uint32_t compression, uint64_t at, uint32_t storedSize, size_t size,
               std::vector<uint8_t>& out) {
    std::vector<uint8_t> stored(storedSize);
    if (!file.ReadAt(at, stored.data(), stored.size())) return false;
    if (compression == kCompressionZstd) return zstd.Decompress(stored.data(), stored.size(), out, size) && out.size() == size;
    if (stored.size() < size) return false;
    out.assign(stored.begin(), stored.begin() + std::ptrdiff_t(size));
    return true;
}

bool ReadTables(File& file, Zstd& zstd, Layout& layout) {
    std::vector<uint8_t> partitions(size_t(layout.partitionCount) * layout.partitionEntrySize);
    if (!partitions.empty() && !file.ReadAt(layout.partitionsAt, partitions.data(), partitions.size())) return false;
    for (uint32_t i = 0; i < layout.partitionCount; ++i) {
        uint8_t entry[0x30] = {};
        std::memcpy(entry, partitions.data() + size_t(i) * layout.partitionEntrySize,
                    std::min<size_t>(sizeof(entry), layout.partitionEntrySize));
        Partition partition;
        for (size_t j = 0; j < 2; ++j) {
            const uint8_t* e = entry + 0x10 + j * 0x10;  // after the partition's key, which isn't needed
            partition.data[j] = {Be32(e), Be32(e + 4), Be32(e + 8), Be32(e + 12)};
        }
        layout.partitions.push_back(partition);
    }
    std::vector<uint8_t> table;
    if (!ReadTable(file, zstd, layout.compression, layout.rawAt, layout.rawStoredSize, size_t(layout.rawCount) * 0x18, table))
        return false;
    for (uint32_t i = 0; i < layout.rawCount; ++i) {
        const uint8_t* e = table.data() + size_t(i) * 0x18;
        layout.raw.push_back({Be64(e), Be64(e + 8), Be32(e + 16), Be32(e + 20)});
    }
    if (!ReadTable(file, zstd, layout.compression, layout.groupsAt, layout.groupStoredSize, size_t(layout.groupCount) * 12,
                   table))
        return false;
    for (uint32_t i = 0; i < layout.groupCount; ++i) {
        const uint8_t* e = table.data() + size_t(i) * 12;
        layout.groups.push_back({Be32(e), Be32(e + 4), Be32(e + 8)});
    }
    return true;
}

// Reads the disc's bytes and a partition's decrypted data, one group at a time (the last one kept).
class Reader {
public:
    Reader(const Layout& layout, const Source& source) : m_layout(layout), m_file(source) {}

    bool IsOpen() const { return m_file.IsOpen(); }

    // Disc bytes outside the partitions' data: headers, partition tables, tickets, TMDs.
    bool ReadDisc(uint64_t offset, uint64_t size, uint8_t* out) {
        if (offset + size > m_layout.discSize) return false;
        if (offset < m_layout.discHeader.size()) {
            const uint64_t n = std::min<uint64_t>(m_layout.discHeader.size() - offset, size);
            std::memcpy(out, m_layout.discHeader.data() + offset, size_t(n));
            offset += n;
            size -= n;
            out += n;
        }
        while (size > 0) {
            // As Dolphin looks it up: the entry that ends first after `offset` (it must also start at or before it).
            const RawData* entry = nullptr;
            for (const RawData& raw : m_layout.raw)
                if (raw.size != 0 && offset < raw.offset + raw.size &&
                    (entry == nullptr || raw.offset + raw.size < entry->offset + entry->size))
                    entry = &raw;
            const uint64_t before = size;
            if (entry == nullptr ||
                !ReadFromGroups(offset, size, out, m_layout.chunkSize, kBlockTotal, entry->offset, entry->size,
                                entry->groupIndex, entry->groups, 0) ||
                size == before)
                return false;
        }
        return true;
    }

    // Bytes of a partition's decrypted data, at the offsets the game reads them from.
    bool ReadPartition(const Partition& partition, uint64_t offset, uint64_t size, uint8_t* out) {
        const uint64_t chunk = uint64_t(m_layout.chunkSize) * kBlockData / kBlockTotal;
        const uint32_t lists = std::max<uint32_t>(1, uint32_t(chunk / kGroupData));
        const uint32_t first = partition.data[0].firstSector;
        for (const PartitionData& data : partition.data) {
            if (size == 0) return true;
            if (data.sectors == 0 || data.firstSector < first) continue;
            if (!ReadFromGroups(offset, size, out, chunk, kBlockData, uint64_t(data.firstSector - first) * kBlockData,
                                uint64_t(data.sectors) * kBlockData, data.groupIndex, data.groups, lists))
                return false;
        }
        return size == 0;
    }

private:
    // Dolphin's ReadFromGroups: the part of [offset, offset + size) inside one data entry.
    bool ReadFromGroups(uint64_t& offset, uint64_t& size, uint8_t*& out, uint64_t chunkSize, uint64_t sectorSize,
                        uint64_t dataOffset, uint64_t dataSize, uint32_t groupIndex, uint32_t groups,
                        uint32_t exceptionLists) {
        if (dataOffset + dataSize <= offset) return true;
        if (offset < dataOffset) return false;
        const uint64_t skipped = dataOffset % sectorSize;
        dataOffset -= skipped;
        dataSize += skipped;
        for (uint64_t i = (offset - dataOffset) / chunkSize; i < groups && size > 0; ++i) {
            const uint64_t groupOffsetInData = i * chunkSize;
            const uint64_t offsetInGroup = offset - dataOffset - groupOffsetInData;
            const uint64_t length = std::min(chunkSize, dataSize - groupOffsetInData);
            if (offsetInGroup >= length) return false;
            const uint64_t n = std::min(length - offsetInGroup, size);
            if (!LoadGroup(groupIndex + uint32_t(i), length, groupOffsetInData, exceptionLists)) return false;
            std::memcpy(out, m_group.data() + offsetInGroup, size_t(n));
            offset += n;
            size -= n;
            out += n;
        }
        return true;
    }

    // Decodes group `index` (`length` bytes of data, starting `dataOffset` bytes into its data entry) into m_group.
    bool LoadGroup(uint32_t index, uint64_t length, uint64_t dataOffset, uint32_t exceptionLists) {
        if (index == m_cachedIndex && length == m_cachedLength) return true;
        m_cachedIndex = UINT32_MAX;
        if (index >= m_layout.groups.size()) return false;
        const GroupEntry& entry = m_layout.groups[index];
        const uint32_t stored = entry.size & 0x7FFFFFFFu;
        // Each group says whether it is compressed; with "no compression" nothing is.
        const bool compressed = (entry.size & 0x80000000u) != 0 && m_layout.compression != kCompressionNone;
        m_group.assign(size_t(length), 0);
        if (stored != 0) {  // 0: all zeros
            m_stored.resize(stored);
            if (!m_file.ReadAt(uint64_t(entry.offset4) << 2, m_stored.data(), m_stored.size())) return false;
            const uint8_t* data = m_stored.data();
            size_t size = m_stored.size();
            if (compressed) {
                const size_t limit = exceptionLists * kMaxExceptionList + std::max<size_t>(size_t(length), entry.packedSize);
                if (!m_zstd.Decompress(m_stored.data(), m_stored.size(), m_unpacked, limit)) return false;
                data = m_unpacked.data();
                size = m_unpacked.size();
            }
            // The hash exception lists (partition data): the hashes aren't needed. Stored uncompressed, the last
            // list is padded to 4 bytes.
            size_t used = 0;
            for (uint32_t list = 0; list < exceptionLists; ++list) {
                if (used + 2 > size) return false;
                size_t listSize = 2 + size_t(Be16(data + used)) * 22;
                if (!compressed && list + 1 == exceptionLists) listSize = ((used + listSize + 3) & ~size_t(3)) - used;
                used += listSize;
            }
            if (used > size) return false;
            data += used;
            size -= used;
            if (entry.packedSize == 0) {
                if (size < length) return false;
                std::memcpy(m_group.data(), data, size_t(length));
            } else if (!Unpack(data, std::min<size_t>(size, entry.packedSize), length, dataOffset)) {
                return false;
            }
        }
        m_cachedIndex = index;
        m_cachedLength = length;
        return true;
    }

    // RVZ packing (Dolphin's RVZPackDecompressor): runs of a 4-byte size, its top bit set for padding, which is
    // regenerated from the 68-byte seed after it, at its place within the 0x8000-byte block.
    bool Unpack(const uint8_t* data, size_t size, uint64_t length, uint64_t dataOffset) {
        size_t at = 0;
        uint64_t written = 0;
        while (written < length) {
            if (at + 4 > size) return false;
            const uint32_t word = Be32(data + at);
            at += 4;
            const uint64_t run = word & 0x7FFFFFFFu;
            if (run > length - written) return false;
            if ((word & 0x80000000u) != 0) {
                if (at + Lfg::kSeedBytes > size) return false;
                m_lfg.SetSeed(data + at);
                at += Lfg::kSeedBytes;
                m_lfg.Forward(size_t((dataOffset + written) % kBlockTotal));
                m_lfg.GetBytes(size_t(run), m_group.data() + written);
            } else {
                if (run > size - at) return false;
                std::memcpy(m_group.data() + written, data + at, size_t(run));
                at += size_t(run);
            }
            written += run;
        }
        return true;
    }

    const Layout& m_layout;
    File m_file;
    Zstd m_zstd;
    Lfg m_lfg;
    std::vector<uint8_t> m_stored, m_unpacked, m_group;
    uint32_t m_cachedIndex = UINT32_MAX;
    uint64_t m_cachedLength = 0;
};

// A name from the disc's file table the port writes as it is: plain ASCII, no folder separators or "..".
bool SafeName(const std::string& name) {
    if (name.empty() || name == "." || name == "..") return false;
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u >= 0x7F || std::strchr("/\\:*?\"<>|", c) != nullptr) return false;
    }
    return true;
}

// One file to write: a piece of the disc (raw) or of the game partition's data.
struct Piece {
    fs::path path;
    bool partition = false;
    uint64_t offset = 0, size = 0;
};

} // namespace

Kind Check(const Source& source, Info& info, std::string& why) {
    File file(source);
    if (!file.IsOpen()) return Kind::NotRvz;
    Layout layout;
    return ReadHeaders(file, layout, info, why);
}

std::string Extract(const Source& source, const fs::path& folder,
                    const std::function<void(uint64_t, uint64_t)>& progress) {
    Layout layout;
    {
        File file(source);
        if (!file.IsOpen()) return "it could not be opened";
        Info info;
        std::string why;
        if (ReadHeaders(file, layout, info, why) != Kind::Readable) return why.empty() ? "it isn't an RVZ image" : why;
        Zstd zstd;
        if (!ReadTables(file, zstd, layout)) return "its tables could not be read (a damaged or cut-short file?)";
    }
    Reader reader(layout, source);
    if (!reader.IsOpen()) return "it could not be opened";

    // The game partition (type 0) from the disc's four partition tables, and its header.
    uint8_t tables[0x20];
    if (!reader.ReadDisc(0x40000, sizeof(tables), tables)) return "its partition table could not be read";
    uint64_t gameAt = 0;
    bool found = false;
    for (int t = 0; t < 4 && !found; ++t) {
        const uint32_t count = Be32(tables + t * 8);
        if (count > 64) return "its partition table is damaged";
        std::vector<uint8_t> entries(size_t(count) * 8);
        if (count != 0 && !reader.ReadDisc(uint64_t(Be32(tables + t * 8 + 4)) << 2, entries.size(), entries.data()))
            return "its partition table could not be read";
        for (uint32_t i = 0; i < count && !found; ++i) {
            if (Be32(entries.data() + i * 8 + 4) == 0) {
                gameAt = uint64_t(Be32(entries.data() + i * 8)) << 2;
                found = true;
            }
        }
    }
    if (!found) return "it has no game partition";
    uint8_t header[0x2C0];
    if (!reader.ReadDisc(gameAt, sizeof(header), header)) return "its game partition's header could not be read";
    const uint64_t dataAt = gameAt + (uint64_t(Be32(header + 0x2B8)) << 2);
    const Partition* game = nullptr;
    for (const Partition& partition : layout.partitions)
        if (uint64_t(partition.data[0].firstSector) * kBlockTotal == dataAt) game = &partition;
    if (game == nullptr) return "its game partition's data is missing";

    // What Dolphin's Extract Entire Disc writes besides the files (DiscExtractor.cpp ExportSystemData).
    std::vector<Piece> pieces;
    pieces.push_back({folder / "disc" / "header.bin", false, 0, 0x100});
    pieces.push_back({folder / "disc" / "region.bin", false, 0x4E000, 0x20});
    pieces.push_back({folder / "ticket.bin", false, gameAt, 0x2A4});
    pieces.push_back({folder / "tmd.bin", false, gameAt + (uint64_t(Be32(header + 0x2A8)) << 2), Be32(header + 0x2A4)});
    pieces.push_back({folder / "cert.bin", false, gameAt + (uint64_t(Be32(header + 0x2B0)) << 2), Be32(header + 0x2AC)});
    pieces.push_back({folder / "h3.bin", false, gameAt + (uint64_t(Be32(header + 0x2B4)) << 2), 0x18000});
    uint8_t boot[0x440];
    uint8_t apploader[0x20];
    if (!reader.ReadPartition(*game, 0, sizeof(boot), boot) || !reader.ReadPartition(*game, 0x2440, sizeof(apploader), apploader))
        return "the game's header could not be read";
    const uint64_t dolAt = uint64_t(Be32(boot + 0x420)) << 2;
    const uint64_t fstAt = uint64_t(Be32(boot + 0x424)) << 2;
    const uint64_t fstSize = uint64_t(Be32(boot + 0x428)) << 2;
    uint8_t dol[0x100];
    if (!reader.ReadPartition(*game, dolAt, sizeof(dol), dol)) return "the game's main.dol could not be read";
    uint64_t dolSize = 0;  // its sections' furthest end: 7 code sections, then 11 data sections
    for (int i = 0; i < 7; ++i) dolSize = std::max<uint64_t>(dolSize, uint64_t(Be32(dol + i * 4)) + Be32(dol + 0x90 + i * 4));
    for (int i = 0; i < 11; ++i)
        dolSize = std::max<uint64_t>(dolSize, uint64_t(Be32(dol + 0x1C + i * 4)) + Be32(dol + 0xAC + i * 4));
    pieces.push_back({folder / "sys" / "boot.bin", true, 0, 0x440});
    pieces.push_back({folder / "sys" / "bi2.bin", true, 0x440, 0x2000});
    pieces.push_back({folder / "sys" / "apploader.img", true, 0x2440, 0x20 + uint64_t(Be32(apploader + 0x14)) + Be32(apploader + 0x18)});
    pieces.push_back({folder / "sys" / "main.dol", true, dolAt, dolSize});
    pieces.push_back({folder / "sys" / "fst.bin", true, fstAt, fstSize});

    // The files, from the file table: 12-byte entries (a folder holds the entries up to its "next"), then the names.
    if (fstSize < 12 || fstSize > (64u << 20)) return "its file table is damaged";
    std::vector<uint8_t> fst(static_cast<size_t>(fstSize));
    if (!reader.ReadPartition(*game, fstAt, fst.size(), fst.data())) return "its file table could not be read";
    const uint32_t count = Be32(fst.data() + 8);
    if (count == 0 || uint64_t(count) * 12 > fst.size()) return "its file table is damaged";
    const size_t names = size_t(count) * 12;
    std::vector<fs::path> folders{folder / "disc", folder / "sys", folder / "files"};
    std::vector<std::pair<fs::path, uint32_t>> open{{folder / "files", count}};
    const size_t firstFile = pieces.size();
    for (uint32_t i = 1; i < count; ++i) {
        while (open.size() > 1 && open.back().second <= i) open.pop_back();
        const uint8_t* e = fst.data() + size_t(i) * 12;
        const size_t nameAt = names + (Be32(e) & 0xFFFFFFu);
        if (nameAt >= fst.size()) return "its file table is damaged";
        const char* text = reinterpret_cast<const char*>(fst.data() + nameAt);
        const std::string name(text, strnlen(text, fst.size() - nameAt));
        if (!SafeName(name)) return "its file table names a file the port won't write (\"" + name + "\")";
        const fs::path path = open.back().first / name;
        if ((e[0] & 1) != 0) {
            const uint32_t next = Be32(e + 8);
            if (next <= i || next > count) return "its file table is damaged";
            folders.push_back(path);
            open.emplace_back(path, next);
        } else {
            pieces.push_back({path, true, uint64_t(Be32(e + 4)) << 2, Be32(e + 8)});
        }
    }
    for (const fs::path& path : folders) {
        std::error_code ec;
        fs::create_directories(path, ec);
        if (ec) return "could not make " + path.filename().string() + ": " + ec.message();
    }

    // In the disc's order, in batches of about 32 MB for the workers, so neighbors share the groups they read.
    std::sort(pieces.begin() + std::ptrdiff_t(firstFile), pieces.end(),
              [](const Piece& a, const Piece& b) { return a.offset < b.offset; });
    std::vector<std::pair<size_t, size_t>> batches;
    uint64_t total = 0;
    uint64_t batch = 0;
    for (size_t start = 0, i = 0; i < pieces.size(); ++i) {
        total += pieces[i].size;
        batch += pieces[i].size;
        if (batch >= (32u << 20) || i + 1 == pieces.size() || i + 1 == firstFile) {
            batches.emplace_back(start, i + 1);
            start = i + 1;
            batch = 0;
        }
    }

    std::atomic<size_t> nextBatch{0};
    std::atomic<uint64_t> done{0};
    std::atomic<bool> failed{false};
    std::mutex errorMutex;
    std::string error;
    const auto fail = [&](std::string why) {
        std::lock_guard lock(errorMutex);
        if (!failed.exchange(true)) error = std::move(why);
    };
    const auto relative = [&](const fs::path& path) { return path.lexically_relative(folder).generic_string(); };
    const auto work = [&] {
        Reader own(layout, source);
        if (!own.IsOpen()) return fail("it could not be opened again");
        std::vector<uint8_t> buffer(size_t(4) << 20);
        while (!failed) {
            const size_t b = nextBatch++;
            if (b >= batches.size()) return;
            for (size_t k = batches[b].first; k < batches[b].second && !failed; ++k) {
                const Piece& piece = pieces[k];
                std::ofstream out(piece.path, std::ios::binary | std::ios::trunc);
                if (!out) return fail("could not write " + relative(piece.path));
                for (uint64_t at = 0; at < piece.size;) {
                    const size_t n = size_t(std::min<uint64_t>(buffer.size(), piece.size - at));
                    const bool ok = piece.partition ? own.ReadPartition(*game, piece.offset + at, n, buffer.data())
                                                    : own.ReadDisc(piece.offset + at, n, buffer.data());
                    if (!ok) return fail("its data could not be read (" + relative(piece.path) + ")");
                    out.write(reinterpret_cast<const char*>(buffer.data()), std::streamsize(n));
                    if (!out) return fail("could not write " + relative(piece.path) + " (is the drive full?)");
                    at += n;
                    const uint64_t now = done += n;
                    if (progress) progress(now, total);
                }
            }
        }
    };
    const unsigned threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    std::vector<std::thread> workers;
    for (unsigned i = 1; i < threads; ++i) workers.emplace_back(work);
    work();
    for (std::thread& worker : workers) worker.join();
    return error;
}

} // namespace RvzImage
