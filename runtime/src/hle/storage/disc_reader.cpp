#include "hle/storage/disc_reader.h"

#include "runtime_log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace DiscReader {
namespace {

constexpr uint64_t kMiB = 1024 * 1024;
// Files at least this large are read ahead; smaller ones the game takes whole.
constexpr uint64_t kStreamedFileBytes = 4 * kMiB;
// How far ahead of the game: the movies take about 0.6 MB a second, so some 25 s of one.
constexpr uint64_t kReadAheadBytes = 16 * kMiB;
constexpr uint32_t kReadAheadChunk = 512 * 1024;
// Open files kept (Linux allows a process 1,024 by default, Dawn and the drivers hold some of them).
constexpr size_t kOpenFiles = 96;
constexpr int kSlowReadMs = 100;

// OTHERM_TEST_SLOW_DISC=<ms per MiB> (tests): a drive that slow. Every 512 KiB piece of a file waits that long the first
// time it is read, by whichever thread, and not again, as with the system's file cache.
int SlowDiscMsPerMiB() {
    static const int ms = [] {
        const char* value = std::getenv("OTHERM_TEST_SLOW_DISC");
        return value != nullptr ? std::max(0, std::atoi(value)) : 0;
    }();
    return ms;
}

// OTHERM_TEST_NO_READ_AHEAD=1 (tests): what the reads do without the thread below.
bool ReadAheadOn() {
    static const bool on = std::getenv("OTHERM_TEST_NO_READ_AHEAD") == nullptr;
    return on;
}

void TestSlowDisc(const fs::path& path, uint64_t offset, uint64_t length) {
    static std::mutex mutex;
    static std::unordered_map<fs::path::string_type, std::unordered_set<uint64_t>> read;
    size_t pieces = 0;
    {
        std::lock_guard lock(mutex);
        auto& seen = read[path.native()];
        for (uint64_t piece = offset / kReadAheadChunk; length != 0 && piece <= (offset + length - 1) / kReadAheadChunk; ++piece) {
            pieces += seen.insert(piece).second ? 1 : 0;
        }
    }
    if (pieces != 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(pieces * SlowDiscMsPerMiB() / 2));
    }
}

// One file open for reading at any position. Each thread that reads has its own: Windows runs the reads of one handle
// one after another, and the game must not wait for the read-ahead's.
class OpenFile {
public:
    explicit OpenFile(const fs::path& path) : m_path(path) {
#if defined(_WIN32)
        m_handle = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        LARGE_INTEGER size{};
        if (m_handle != INVALID_HANDLE_VALUE && ::GetFileSizeEx(m_handle, &size)) {
            m_size = static_cast<uint64_t>(size.QuadPart);
        }
#else
        m_file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        struct stat info{};
        if (m_file >= 0 && ::fstat(m_file, &info) == 0) {
            m_size = static_cast<uint64_t>(info.st_size);
        }
#endif
    }
    ~OpenFile() {
#if defined(_WIN32)
        if (m_handle != INVALID_HANDLE_VALUE) ::CloseHandle(m_handle);
#else
        if (m_file >= 0) ::close(m_file);
#endif
    }
    OpenFile(const OpenFile&) = delete;
    OpenFile& operator=(const OpenFile&) = delete;

    bool Valid() const {
#if defined(_WIN32)
        return m_handle != INVALID_HANDLE_VALUE;
#else
        return m_file >= 0;
#endif
    }
    uint64_t Size() const { return m_size; }

    // Fills `data`; false when the file ends before that or the drive fails.
    bool ReadAt(uint64_t offset, uint8_t* data, uint32_t length) const {
        if (SlowDiscMsPerMiB() != 0) TestSlowDisc(m_path, offset, length);
        uint32_t done = 0;
        while (done < length) {
            const uint64_t at = offset + done;
#if defined(_WIN32)
            OVERLAPPED position{};
            position.Offset = static_cast<DWORD>(at);
            position.OffsetHigh = static_cast<DWORD>(at >> 32);
            DWORD got = 0;
            if (!::ReadFile(m_handle, data + done, length - done, &got, &position) || got == 0) return false;
            done += got;
#else
            const ssize_t got = ::pread(m_file, data + done, length - done, static_cast<off_t>(at));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            done += static_cast<uint32_t>(got);
#endif
        }
        return true;
    }

private:
    fs::path m_path;
    uint64_t m_size = 0;
#if defined(_WIN32)
    HANDLE m_handle = INVALID_HANDLE_VALUE;
#else
    int m_file = -1;
#endif
};

// The files one thread reads, the latest used kept open.
class OpenFiles {
public:
    std::shared_ptr<OpenFile> Get(const fs::path& path) {
        std::lock_guard lock(m_mutex);
        Entry& entry = m_files[path.native()];
        if (!entry.file) {
            entry.file = std::make_shared<OpenFile>(path);
            if (!entry.file->Valid()) {
                m_files.erase(path.native());
                return nullptr;
            }
        }
        entry.used = ++m_uses;
        const std::shared_ptr<OpenFile> file = entry.file;
        if (m_files.size() > kOpenFiles) {
            const auto oldest = std::min_element(m_files.begin(), m_files.end(), [](const auto& a, const auto& b) {
                return a.second.used < b.second.used;
            });
            m_files.erase(oldest);
        }
        return file;
    }

private:
    struct Entry {
        std::shared_ptr<OpenFile> file;
        uint64_t used = 0;
    };
    std::mutex m_mutex;
    std::unordered_map<fs::path::string_type, Entry> m_files;
    uint64_t m_uses = 0;
};

// Reads on from where the game is in each large file. The bytes are thrown away: what counts is that the system's file
// cache has them.
class ReadAhead {
public:
    // The game read [offset, end) of the file.
    void Note(const fs::path& path, uint64_t offset, uint64_t end, uint64_t size) {
        {
            std::lock_guard lock(m_mutex);
            Stream& stream = m_streams[path.native()];
            // A jump (a movie started again, another part of the file) starts over from there.
            if (offset < stream.start || offset > stream.ahead) {
                stream.start = offset;
                stream.ahead = end;
            }
            stream.ahead = std::max(stream.ahead, end);
            stream.target = std::min(size, end + kReadAheadBytes);
            stream.used = ++m_uses;
            if (m_streams.size() > 16) {
                m_streams.erase(std::min_element(m_streams.begin(), m_streams.end(), [](const auto& a, const auto& b) {
                    return a.second.used < b.second.used;
                }));
            }
            if (!m_started) {
                m_started = true;
                std::thread([this] { Run(); }).detach();
            }
        }
        m_wake.notify_one();
    }

private:
    struct Stream {
        uint64_t start = 0;   // where the current pass began
        uint64_t ahead = 0;   // read up to here
        uint64_t target = 0;  // and wanted up to here
        uint64_t used = 0;
    };

    void Run() {
        std::vector<uint8_t> scratch(kReadAheadChunk);
        std::unique_lock lock(m_mutex);
        for (;;) {
            // The file the game read last comes first.
            auto next = m_streams.end();
            for (auto it = m_streams.begin(); it != m_streams.end(); ++it) {
                if (it->second.ahead < it->second.target && (next == m_streams.end() || it->second.used > next->second.used)) {
                    next = it;
                }
            }
            if (next == m_streams.end()) {
                m_wake.wait(lock);
                continue;
            }
            const fs::path path(next->first);
            const uint64_t from = next->second.ahead;
            const uint32_t length = static_cast<uint32_t>(std::min<uint64_t>(next->second.target - from, kReadAheadChunk));
            next->second.ahead = from + length;
            lock.unlock();
            if (const auto file = m_files.Get(path)) {
                file->ReadAt(from, scratch.data(), length);  // a failure shows when the game reads it itself
            }
            lock.lock();
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::unordered_map<fs::path::string_type, Stream> m_streams;
    uint64_t m_uses = 0;
    bool m_started = false;
    OpenFiles m_files;
};

// Never destroyed: their threads run until the process ends.
OpenFiles& GameFiles() {
    static OpenFiles* files = new OpenFiles;
    return *files;
}
ReadAhead& GameReadAhead() {
    static ReadAhead* readAhead = new ReadAhead;
    return *readAhead;
}

// A read the player can feel goes to the log, at most 20 a minute.
void NoteSlowRead(const fs::path& path, uint64_t offset, uint32_t length, std::chrono::steady_clock::duration took) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(took).count();
    if (ms < kSlowReadMs) return;
    static std::mutex mutex;
    static std::chrono::steady_clock::time_point minute{};
    static int lines = 0;
    std::lock_guard lock(mutex);
    const auto now = std::chrono::steady_clock::now();
    if (now - minute > std::chrono::minutes(1)) {
        minute = now;
        lines = 0;
    }
    if (++lines > 20) return;
    RT_LOG(RT_TAG_DVD) << "slow read: " << ms << " ms for " << (length + 1023) / 1024 << " KiB at " << offset / kMiB << " MiB of "
                       << path.filename().string() << (lines == 20 ? " (no more of these lines for a minute)" : "") << std::endl;
}

}  // namespace

bool Read(const fs::path& path, uint64_t offset, uint32_t length, std::vector<uint8_t>& destination,
          DvdReadContract::HostReadFailure& failure) {
    using DvdReadContract::HostReadFailure;
    failure = HostReadFailure::None;
    const auto start = std::chrono::steady_clock::now();
    const std::shared_ptr<OpenFile> file = GameFiles().Get(path);
    if (!file) {
        failure = HostReadFailure::MissingFile;
        return false;
    }
    if (offset >= file->Size()) {
        failure = HostReadFailure::BadOffset;
        return false;
    }
    if (length > file->Size() - offset) {
        failure = HostReadFailure::ShortRead;
        return false;
    }
    std::vector<uint8_t> staged(length);
    if (length != 0 && !file->ReadAt(offset, staged.data(), length)) {
        failure = HostReadFailure::ShortRead;
        return false;
    }
    destination = std::move(staged);
    NoteSlowRead(path, offset, length, std::chrono::steady_clock::now() - start);
    if (file->Size() >= kStreamedFileBytes && ReadAheadOn()) {
        GameReadAhead().Note(path, offset, offset + length, file->Size());
    }
    return true;
}

void WarmUp(std::vector<fs::path> paths) {
#if defined(_WIN32)
    std::thread([paths = std::move(paths)] {
        // A third of what is free now, 1 GiB at most: on a PC short of memory it would push out something in use.
        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        const uint64_t free = ::GlobalMemoryStatusEx(&status) ? status.ullAvailPhys : 0;
        const uint64_t limit = std::min<uint64_t>(1024 * kMiB, free / 3);
        ::SetThreadPriority(::GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        const auto start = std::chrono::steady_clock::now();
        std::vector<uint8_t> scratch(kReadAheadChunk);
        uint64_t total = 0;
        size_t files = 0;
        for (const fs::path& path : paths) {
            const OpenFile file(path);
            if (!file.Valid() || file.Size() == 0 || total + file.Size() > limit) continue;
            uint64_t at = 0;
            while (at < file.Size()) {
                const uint32_t length = static_cast<uint32_t>(std::min<uint64_t>(file.Size() - at, scratch.size()));
                if (!file.ReadAt(at, scratch.data(), length)) break;
                at += length;
            }
            total += at;
            ++files;
        }
        ::SetThreadPriority(::GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
        RT_LOG(RT_TAG_DVD) << "read ahead: " << files << " file(s), " << total / kMiB << " MiB (limit " << limit / kMiB
                           << ") into the system's file cache in "
                           << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()
                           << " ms" << std::endl;
    }).detach();
#else
    (void)paths;
#endif
}

}  // namespace DiscReader
