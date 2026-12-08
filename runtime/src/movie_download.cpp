#include "movie_download.h"

#include "mod_install.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <cryptopp/crc.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#elif !defined(__ANDROID__)
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace MovieDownload {
namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

// The archive.org item "other-m-hd-movies-4-k": one stored zip a quality, each holding "<name>/movies/<movie>.ivf".
// The sizes are shown before a download asks the server for the real ones.
constexpr Pack kPacks[kPackCount] = {
    {"1080p", "Other M HD Movies 1080p", 5311233623ull},
    {"1440p", "Other M HD Movies 1440p", 8547767814ull},
    {"4K", "Other M HD Movies 4K", 17734175332ull},
};
constexpr const char* kItem = "https://archive.org/download/other-m-hd-movies-4-k/";
// A file comes in chunks, kStreams of them at once (archive.org serves one connection about half as fast as four
// together: 7 against 13 MB/s, 2026-12-08), each by its own curl, then written in order.
constexpr uint64_t kChunk = 32ull << 20;
constexpr size_t kStreams = 4;
constexpr uint64_t kTail = 70000;         // the zip's last bytes: its end records and, for these zips, its directory
constexpr int kStopped = -2;              // RunCurl: ended by Stop()

std::atomic<int> g_pack{-1};
std::atomic<bool> g_stop{false};
std::atomic<uint64_t> g_done{0}, g_total{0};
std::mutex g_mutex;  // guards the three below
double g_speed = 0.0;
int g_failedPack = -1;
std::string g_error;

uint16_t Le16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t Le32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

std::string Utf8(const fs::path& path) { return RuntimeConfigFile::PathToUtf8(path); }
fs::path Staging() { return ModInstall::Folder() / ".downloading"; }
fs::path InstalledFolder(int pack) { return ModInstall::Folder() / RuntimeConfigFile::PathFromUtf8(kPacks[pack].name); }
fs::path PartialFolder(int pack) { return Staging() / RuntimeConfigFile::PathFromUtf8(kPacks[pack].name); }

std::string UrlOf(const Pack& pack) {
    std::string url = kItem;
    for (const char* c = pack.name; *c != '\0'; ++c) url += *c == ' ' ? std::string("%20") : std::string(1, *c);
    return url + ".zip";
}

std::string CurlError(int code) {
    switch (code) {
    case -1: return "curl could not be started";
    case 6: return "archive.org could not be found (no internet connection?)";
    case 7: return "archive.org could not be reached";
    case 18:
    case 56: return "the connection broke off";
    case 22: return "archive.org answered with an error";
    case 23: return "the file could not be written (is the drive full?)";
    case 28: return "the connection stalled";
    case 35:
    case 60: return "the secure connection failed";
    case 63: return "archive.org sent more than was asked for";
    default: return "curl error " + std::to_string(code);
    }
}

#if defined(_WIN32)
// Every curl started here is in a job that closes with this process: quitting the game ends its download at once.
HANDLE CurlJob() {
    static const HANDLE job = [] {
        HANDLE created = CreateJobObjectW(nullptr, nullptr);
        if (created != nullptr) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
            info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(created, JobObjectExtendedLimitInformation, &info, sizeof info);
        }
        return created;
    }();
    return job;
}
#endif

// Runs a curl for each of `commands` at once, without console windows, calling `poll` every 100 ms until all have
// ended; Stop() ends them. Their exit codes: -1 when one could not start, kStopped when it was ended.
std::vector<int> RunCurls(const std::vector<std::vector<std::string>>& commands, const std::function<void()>& poll) {
    std::vector<int> codes(commands.size(), -1);
#if defined(_WIN32)
    std::vector<HANDLE> running(commands.size(), nullptr);
    for (size_t i = 0; i < commands.size(); ++i) {
        std::string line = "curl.exe";
        for (const std::string& arg : commands[i]) line += " \"" + arg + "\"";  // no argument holds a quote
        std::wstring cmd(line.size() + 1, L'\0');
        cmd.resize(size_t(MultiByteToWideChar(CP_UTF8, 0, line.c_str(), -1, cmd.data(), int(cmd.size()))) - 1);
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                            nullptr, &si, &pi))
            continue;
        if (HANDLE job = CurlJob()) AssignProcessToJobObject(job, pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        running[i] = pi.hProcess;
    }
    for (;;) {
        bool any = false;
        for (size_t i = 0; i < running.size(); ++i) {
            if (running[i] == nullptr) continue;
            if (WaitForSingleObject(running[i], 0) == WAIT_OBJECT_0) {
                DWORD exit = 1;
                GetExitCodeProcess(running[i], &exit);
                codes[i] = int(exit);
                CloseHandle(running[i]);
                running[i] = nullptr;
            } else {
                any = true;
            }
        }
        if (!any) break;
        if (poll) poll();
        if (g_stop.load()) {
            for (size_t i = 0; i < running.size(); ++i) {
                if (running[i] == nullptr) continue;
                TerminateProcess(running[i], 1);
                WaitForSingleObject(running[i], 5000);
                CloseHandle(running[i]);
                running[i] = nullptr;
                codes[i] = kStopped;
            }
            break;
        }
        Sleep(100);
    }
#elif defined(__ANDROID__)
    (void)poll;
#else
    std::vector<pid_t> running(commands.size(), -1);
    for (size_t i = 0; i < commands.size(); ++i) {
        std::vector<std::string> copy = commands[i];
        std::string program = "curl";
        std::vector<char*> argv{program.data()};
        for (std::string& arg : copy) argv.push_back(arg.data());
        argv.push_back(nullptr);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
        pid_t pid = -1;
        if (posix_spawnp(&pid, "curl", &actions, nullptr, argv.data(), environ) == 0) running[i] = pid;
        posix_spawn_file_actions_destroy(&actions);
    }
    for (;;) {
        bool any = false;
        for (size_t i = 0; i < running.size(); ++i) {
            if (running[i] < 0) continue;
            int status = 0;
            const pid_t done = waitpid(running[i], &status, WNOHANG);
            if (done == 0) {
                any = true;
                continue;
            }
            codes[i] = done == running[i] && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            running[i] = -1;
        }
        if (!any) break;
        if (poll) poll();
        if (g_stop.load()) {
            for (size_t i = 0; i < running.size(); ++i) {
                if (running[i] < 0) continue;
                int status = 0;
                kill(running[i], SIGTERM);
                waitpid(running[i], &status, 0);
                running[i] = -1;
                codes[i] = kStopped;
            }
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
#endif
    return codes;
}

int RunCurl(const std::vector<std::string>& args, const std::function<void()>& poll) { return RunCurls({args}, poll)[0]; }

// curl's arguments for bytes [from, from + count) of `url` into `file`.
std::vector<std::string> RangeArgs(const std::string& url, uint64_t from, uint64_t count, const fs::path& file) {
    return {"-sfL", "--connect-timeout", "20", "--speed-limit", "1024", "--speed-time", "60", "--max-filesize",
            std::to_string(count), "-r", std::to_string(from) + "-" + std::to_string(from + count - 1), "-o", Utf8(file), url};
}

struct Download {
    int pack = 0;
    std::string origin, url;  // url: the server archive.org sent the zip from, once known
    std::string error;
    std::deque<std::pair<Clock::time_point, uint64_t>> samples;  // for the speed
};

// Bytes done, for the Options page, and the speed over the last five seconds.
void Progress(Download& d, uint64_t done) {
    g_done.store(done, std::memory_order_relaxed);
    const auto now = Clock::now();
    d.samples.emplace_back(now, done);
    while (d.samples.size() > 2 && now - d.samples.front().first > std::chrono::seconds(5)) d.samples.pop_front();
    const double seconds = std::chrono::duration<double>(now - d.samples.front().first).count();
    if (seconds < 0.5) return;
    const double bytes = double(int64_t(done) - int64_t(d.samples.front().second));
    std::lock_guard<std::mutex> lock(g_mutex);
    g_speed = std::max(0.0, bytes / seconds);
}

// Bytes [from, from + count) of the zip into `file`, a failed try repeated up to three times (asking archive.org again,
// which may send it from another server). False with d.error, or when stopped.
bool Fetch(Download& d, uint64_t from, uint64_t count, const fs::path& file, const std::function<void()>& poll = {}) {
    std::error_code ec;
    for (int attempt = 0;; ++attempt) {
        const int code = RunCurl(RangeArgs(d.url, from, count, file), poll);
        if (code == kStopped) return false;
        if (code == 0 && fs::file_size(file, ec) == count && !ec) return true;
        d.error = code == 0 ? std::string("archive.org sent less than was asked for") : CurlError(code);
        if (attempt == 3) return false;
        RT_LOGF(RT_TAG_RUNTIME, "[movie] download: %s at byte %llu: %s; trying again\n", kPacks[d.pack].name,
                static_cast<unsigned long long>(from), d.error.c_str());
        d.url = d.origin;
        for (int wait = 0; wait < (20 << attempt) && !g_stop.load(); ++wait)  // 2, 4, 8 s
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (g_stop.load()) return false;
    }
}

// The zip's directory, read from its last bytes (one request, which also says how big the zip is and which server
// holds it).
bool ReadDirectory(Download& d, std::vector<ModInstall::ZipEntry>& entries) {
    const fs::path tailFile = Staging() / "tail.bin", headers = Staging() / "headers.txt", piece = Staging() / "piece.bin";
    std::error_code ec;
    const int code = RunCurl({"-sfL", "--connect-timeout", "20", "-m", "120", "-r", "-" + std::to_string(kTail), "-D",
                              Utf8(headers), "-o", Utf8(tailFile), d.origin},
                             {});
    if (code == kStopped) return false;
    if (code != 0) {
        d.error = CurlError(code);
        return false;
    }
    // The answers' headers: the redirect to the server holding the zip, and "Content-Range: bytes <a>-<b>/<size>".
    uint64_t size = 0;
    std::string location;
    {
        std::ifstream in(headers);
        for (std::string line; std::getline(in, line);) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            std::string lower = line;
            std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            if (lower.rfind("location:", 0) == 0) {
                location = line.substr(9);
                location.erase(0, location.find_first_not_of(' '));
            } else if (lower.rfind("content-range:", 0) == 0) {
                if (const size_t slash = line.rfind('/'); slash != std::string::npos)
                    size = std::strtoull(line.c_str() + slash + 1, nullptr, 10);
            }
        }
    }
    std::vector<uint8_t> tail;
    {
        std::ifstream in(tailFile, std::ios::binary);
        tail.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    fs::remove(headers, ec);
    fs::remove(tailFile, ec);
    if (size == 0 || tail.size() != std::min<uint64_t>(size, kTail)) {
        d.error = "archive.org did not say how big the zip is";
        return false;
    }
    if (location.rfind("https://", 0) == 0) d.url = location;
    const uint64_t tailAt = size - tail.size();
    const auto read = [&](uint64_t at, void* out, size_t count) {
        if (at >= tailAt && at + count <= size) {
            std::memcpy(out, tail.data() + (at - tailAt), count);
            return true;
        }
        // Outside the last bytes (a directory bigger than they are): fetched on its own.
        if (!Fetch(d, at, count, piece)) return false;
        std::ifstream in(piece, std::ios::binary);
        in.read(static_cast<char*>(out), std::streamsize(count));
        const bool ok = size_t(in.gcount()) == count;
        in.close();
        fs::remove(piece, ec);
        return ok;
    };
    std::string error;
    if (ModInstall::ReadZipDirectory(size, read, entries, error)) return true;
    if (d.error.empty()) d.error = "the zip on archive.org: " + error;
    return false;
}

struct File {
    fs::path target;  // in the partial folder
    uint64_t size = 0, local = 0;
    uint32_t crc = 0;
};

// The zip's files under the folder holding movies/ (its "<name>/"), each placed in `folder`.
bool PlanFiles(const std::vector<ModInstall::ZipEntry>& entries, const fs::path& folder, std::vector<File>& files,
               std::string& error) {
    std::string prefix;
    bool found = false;
    for (const ModInstall::ZipEntry& entry : entries) {
        for (size_t at = entry.name.find("movies/"); at != std::string::npos && !found; at = entry.name.find("movies/", at + 1))
            if (at == 0 || entry.name[at - 1] == '/') {
                prefix = entry.name.substr(0, at);
                found = true;
            }
        if (found) break;
    }
    if (!found) {
        error = "the zip on archive.org has no movies/ folder";
        return false;
    }
    const fs::path root = fs::absolute(folder).lexically_normal();
    for (const ModInstall::ZipEntry& entry : entries) {
        if (entry.name.size() <= prefix.size() || entry.name.compare(0, prefix.size(), prefix) != 0 || entry.name.back() == '/')
            continue;
        const fs::path relative = RuntimeConfigFile::PathFromUtf8(entry.name.substr(prefix.size()));
        const fs::path target = (root / relative).lexically_normal();
        const fs::path inside = target.lexically_relative(root);
        if (relative.has_root_path() || inside.empty() || *inside.begin() == "..") {
            error = "the zip holds a file outside its folder: " + entry.name;
            return false;
        }
        if (entry.method != 0) {
            error = "the zip's files are compressed: only a stored zip downloads in place";
            return false;
        }
        files.push_back({target, entry.size, entry.local, entry.crc});
    }
    return true;
}

// The CRC-32 of what `file` holds so far, continued by `crc`.
bool Checksum(const fs::path& file, CryptoPP::CRC32& crc) {
    std::ifstream in(file, std::ios::binary);
    std::vector<char> buffer(1 << 20);
    while (in) {
        in.read(buffer.data(), std::streamsize(buffer.size()));
        crc.Update(reinterpret_cast<const CryptoPP::byte*>(buffer.data()), size_t(in.gcount()));
    }
    return in.eof();
}

// One file of the zip: its bytes into <target>.part a chunk at a time (continuing a part an earlier download left),
// checked against the zip's CRC-32, then renamed to <target>. `before`: the bytes of the files done before it.
bool FetchFile(Download& d, const File& f, uint64_t before) {
    std::error_code ec;
    fs::create_directories(f.target.parent_path(), ec);
    const fs::path part = fs::path(f.target).concat(".part");
    // The local header: the file's bytes follow its name and extra field, which can differ from the directory's.
    uint8_t local[30] = {};
    const fs::path header = fs::path(f.target).concat(".header");
    if (!Fetch(d, f.local, sizeof local, header)) return false;
    {
        std::ifstream in(header, std::ios::binary);
        in.read(reinterpret_cast<char*>(local), sizeof local);
    }
    fs::remove(header, ec);
    if (Le32(local) != 0x04034B50u) {
        d.error = "the zip on archive.org is damaged";
        return false;
    }
    const uint64_t start = f.local + sizeof local + Le16(local + 26) + Le16(local + 28);
    std::vector<char> buffer(1 << 20);
    for (int attempt = 0; attempt < 2; ++attempt) {
        uint64_t have = fs::file_size(part, ec);
        if (ec || have > f.size) {
            fs::remove(part, ec);
            have = 0;
        }
        CryptoPP::CRC32 crc;
        if (have > 0 && !Checksum(part, crc)) {
            d.error = "can't read " + Utf8(part);
            return false;
        }
        std::ofstream out(part, std::ios::binary | std::ios::app);
        if (!out) {
            d.error = "can't write " + Utf8(part);
            return false;
        }
        while (have < f.size) {
            // The next kStreams chunks at once, each into <target>.chunk<n>; then appended in order.
            struct Piece {
                uint64_t at, count;
                fs::path file;
            };
            std::vector<Piece> round;
            for (uint64_t at = have; at < f.size && round.size() < kStreams; at += kChunk)
                round.push_back({at, std::min(kChunk, f.size - at), fs::path(f.target).concat(".chunk" + std::to_string(round.size()))});
            const auto poll = [&] {
                uint64_t got = 0;
                for (const Piece& piece : round) {
                    std::error_code e;
                    const uint64_t size = fs::file_size(piece.file, e);
                    if (!e && piece.at >= have) got += std::min(size, piece.count);
                }
                Progress(d, before + have + got);
            };
            const auto dropRound = [&] {
                for (const Piece& piece : round) fs::remove(piece.file, ec);
            };
            std::vector<std::vector<std::string>> commands;
            for (const Piece& piece : round) commands.push_back(RangeArgs(d.url, start + piece.at, piece.count, piece.file));
            const std::vector<int> codes = RunCurls(commands, poll);
            for (size_t k = 0; k < round.size(); ++k) {
                const Piece& piece = round[k];
                if (codes[k] == kStopped) {
                    dropRound();
                    return false;
                }
                if (codes[k] != 0 || fs::file_size(piece.file, ec) != piece.count || ec) {
                    // This one again on its own, with Fetch's retries.
                    RT_LOGF(RT_TAG_RUNTIME, "[movie] download: %s at byte %llu: %s; trying again\n",
                            Utf8(f.target.filename()).c_str(), static_cast<unsigned long long>(piece.at),
                            codes[k] == 0 ? "short" : CurlError(codes[k]).c_str());
                    if (!Fetch(d, start + piece.at, piece.count, piece.file, poll)) {
                        dropRound();
                        return false;
                    }
                }
                std::ifstream in(piece.file, std::ios::binary);
                for (uint64_t left = piece.count; left > 0;) {
                    const size_t n = size_t(std::min<uint64_t>(left, buffer.size()));
                    in.read(buffer.data(), std::streamsize(n));
                    if (size_t(in.gcount()) != n) {
                        d.error = "can't read " + Utf8(piece.file);
                        dropRound();
                        return false;
                    }
                    crc.Update(reinterpret_cast<const CryptoPP::byte*>(buffer.data()), n);
                    out.write(buffer.data(), std::streamsize(n));
                    left -= n;
                }
                in.close();
                out.flush();
                if (!out) {
                    d.error = "can't write " + Utf8(part) + " (is the drive full?)";
                    dropRound();
                    return false;
                }
                fs::remove(piece.file, ec);
                have += piece.count;
                Progress(d, before + have);
            }
        }
        out.close();
        CryptoPP::byte digest[4];
        crc.Final(digest);  // the CRC's bytes as it sits in memory: little-endian on every system the port builds for
        if (Le32(digest) == f.crc) {
            fs::rename(part, f.target, ec);
            if (!ec) return true;
            d.error = "can't rename " + Utf8(part) + ": " + ec.message();
            return false;
        }
        RT_LOGF(RT_TAG_RUNTIME, "[movie] download: %s did not match the zip's checksum; downloading it again\n",
                Utf8(f.target.filename()).c_str());
        fs::remove(part, ec);
        Progress(d, before);
    }
    d.error = Utf8(f.target.filename()) + " did not match the zip's checksum twice";
    return false;
}

std::string DurationText(double seconds) {
    const int s = std::max(0, int(seconds));
    return s < 60 ? std::to_string(s) + " s" : std::to_string(s / 60) + " min " + std::to_string(s % 60) + " s";
}

void Run(int pack) {
    const Pack& p = kPacks[pack];
    const auto started = Clock::now();
    Download d;
    d.pack = pack;
    d.origin = d.url = UrlOf(p);
    std::error_code ec;
    fs::create_directories(PartialFolder(pack), ec);
    RT_LOGF(RT_TAG_RUNTIME, "[movie] download: %s from %s\n", p.name, d.origin.c_str());
    std::vector<ModInstall::ZipEntry> entries;
    std::vector<File> files;
    bool ok = ReadDirectory(d, entries) && PlanFiles(entries, PartialFolder(pack), files, d.error);
    uint64_t total = 0, done = 0, resumedFrom = 0;
    if (ok) {
        uint64_t parts = 0;
        for (const File& f : files) {
            total += f.size;
            if (fs::file_size(f.target, ec) == f.size && !ec) done += f.size;
            else if (const uint64_t part = fs::file_size(fs::path(f.target).concat(".part"), ec); !ec) parts += part;
        }
        resumedFrom = done + parts;
        g_total.store(total);
        Progress(d, resumedFrom);
        RT_LOGF(RT_TAG_RUNTIME, "[movie] download: %zu files, %s; %s already here; from %s\n", files.size(),
                SizeText(total).c_str(), SizeText(resumedFrom).c_str(), d.url.c_str());
    }
    for (size_t n = 0; n < files.size(); ++n) {
        const File& f = files[n];
        if (!ok || g_stop.load()) break;
        if (fs::file_size(f.target, ec) == f.size && !ec) continue;
        ok = FetchFile(d, f, done);
        if (!ok) break;
        done += f.size;
        RT_LOGF(RT_TAG_RUNTIME, "[movie] download: %s checked and in (%zu of %zu, %s of %s)\n",
                Utf8(f.target.filename()).c_str(), n + 1, files.size(), SizeText(done).c_str(), SizeText(total).c_str());
    }
    bool complete = ok && !files.empty();
    for (const File& f : files)
        if (!(fs::file_size(f.target, ec) == f.size && !ec)) complete = false;
    if (complete) {
        // Left-overs of a download the game quit during stay out of the mod.
        std::vector<fs::path> leftovers;
        for (fs::recursive_directory_iterator it(PartialFolder(pack), ec), end; !ec && it != end; it.increment(ec)) {
            const std::string ext = Utf8(it->path().extension());
            if (ext == ".part" || ext.rfind(".chunk", 0) == 0 || ext == ".header") leftovers.push_back(it->path());
        }
        for (const fs::path& leftover : leftovers) fs::remove(leftover, ec);
        ec.clear();
        fs::rename(PartialFolder(pack), InstalledFolder(pack), ec);
        if (ec) {
            complete = false;
            d.error = "can't move the movies into the mods folder: " + ec.message();
        }
    }
    fs::remove(PartialFolder(pack), ec);  // these two only when empty
    fs::remove(Staging(), ec);
    const double seconds = std::chrono::duration<double>(Clock::now() - started).count();
    if (complete) {
        // The first enabled mod with a copy plays (hd_movie.cpp FindCopy): the other qualities are turned off.
        for (int other = 0; other < kPackCount; ++other) {
            if (other == pack || !fs::is_directory(InstalledFolder(other), ec)) continue;
            ModInstall::SetEnabled(kPacks[other].name, false);
            RT_LOGF(RT_TAG_RUNTIME, "[movie] download: turned off the mod %s so the new one plays\n", kPacks[other].name);
        }
        RT_LOGF(RT_TAG_RUNTIME, "[movie] download: %s installed (%zu files, %s fetched in %s, %.1f MB/s)\n", p.name,
                files.size(), SizeText(total - resumedFrom).c_str(), DurationText(seconds).c_str(),
                seconds > 0 ? double(total - resumedFrom) / seconds / 1e6 : 0.0);
    } else if (g_stop.load()) {
        RT_LOGF(RT_TAG_RUNTIME, "[movie] download: %s stopped at %s of %s after %s\n", p.name,
                SizeText(g_done.load()).c_str(), SizeText(total).c_str(), DurationText(seconds).c_str());
    } else {
        if (d.error.empty()) d.error = "the download stopped";
        RT_LOGF(RT_TAG_RUNTIME, "[movie] download: %s failed: %s (%s of %s done)\n", p.name, d.error.c_str(),
                SizeText(g_done.load()).c_str(), SizeText(total).c_str());
        std::lock_guard<std::mutex> lock(g_mutex);
        g_failedPack = pack;
        g_error = d.error;
    }
    g_pack.store(-1);
}
} // namespace

const Pack& GetPack(int pack) { return kPacks[std::clamp(pack, 0, kPackCount - 1)]; }

bool Supported() {
#if defined(__ANDROID__)
    return false;
#else
    return true;
#endif
}

std::string SizeText(uint64_t bytes) {
    char text[32];
    if (bytes < 1000000000ull) std::snprintf(text, sizeof text, "%.0f MB", double(bytes) / 1e6);
    else std::snprintf(text, sizeof text, "%.1f GB", double(bytes) / 1e9);
    return text;
}

OnDisk Find(int pack, uint64_t* bytes) {
    std::error_code ec;
    if (pack < 0 || pack >= kPackCount) return OnDisk::None;
    if (fs::is_directory(InstalledFolder(pack), ec)) return OnDisk::Installed;
    if (!fs::is_directory(PartialFolder(pack), ec)) return OnDisk::None;
    if (bytes != nullptr) {
        // Counted at most once a second: the Options page asks every frame.
        static std::mutex mutex;
        static Clock::time_point countedAt[kPackCount];
        static uint64_t counted[kPackCount];
        std::lock_guard<std::mutex> lock(mutex);
        const auto now = Clock::now();
        if (countedAt[pack] == Clock::time_point{} || now - countedAt[pack] > std::chrono::seconds(1)) {
            uint64_t sum = 0;
            for (fs::recursive_directory_iterator it(PartialFolder(pack), ec), end; !ec && it != end; it.increment(ec)) {
                const std::string ext = Utf8(it->path().extension());
                if (it->is_regular_file(ec) && ext.rfind(".chunk", 0) != 0 && ext != ".header") sum += it->file_size(ec);
            }
            counted[pack] = sum;
            countedAt[pack] = now;
        }
        *bytes = counted[pack];
    }
    return OnDisk::Partial;
}

Status Current() {
    Status status;
    status.pack = g_pack.load();
    status.done = g_done.load(std::memory_order_relaxed);
    status.total = g_total.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_mutex);
    status.bytesPerSecond = g_speed;
    status.failedPack = g_failedPack;
    status.error = g_error;
    return status;
}

bool Start(int pack, std::string& why) {
    if (!Supported() || pack < 0 || pack >= kPackCount) {
        why = "Downloads aren't available here.";
        return false;
    }
    if (Find(pack) == OnDisk::Installed) {
        why = "Already installed.";
        return false;
    }
    uint64_t have = 0;
    Find(pack, &have);
    // Room for what is left, and the chunks on their way.
    const uint64_t need = (kPacks[pack].bytes > have ? kPacks[pack].bytes - have : 0) + kChunk * kStreams;
    std::error_code ec;
    fs::create_directories(ModInstall::Folder(), ec);
    const fs::space_info space = fs::space(ModInstall::Folder(), ec);
    if (!ec && space.available < need) {
        why = "Needs " + SizeText(need) + " free on this drive; it has " + SizeText(space.available) + ".";
        RT_LOGF(RT_TAG_RUNTIME, "[movie] download: %s not started: %s\n", kPacks[pack].name, why.c_str());
        return false;
    }
    int idle = -1;
    if (!g_pack.compare_exchange_strong(idle, pack)) {
        why = "Another download is running.";
        return false;
    }
    g_stop.store(false);
    g_done.store(have);
    g_total.store(0);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_speed = 0.0;
        if (g_failedPack == pack) {
            g_failedPack = -1;
            g_error.clear();
        }
    }
    // Detached: quitting during a download ends the process and (on Windows, through its job) its curl; what is done
    // stays for the next Start.
    std::thread(Run, pack).detach();
    return true;
}

void Stop() {
    if (g_pack.load() >= 0) g_stop.store(true);
}

bool Remove(int pack, std::string& why) {
    if (pack < 0 || pack >= kPackCount) return false;
    if (g_pack.load() == pack) {
        why = "It is downloading: stop it first.";
        return false;
    }
    std::error_code ec, ignored;
    fs::remove_all(InstalledFolder(pack), ec);
    if (!ec) fs::remove_all(PartialFolder(pack), ec);
    fs::remove(Staging(), ignored);  // only when empty
    if (ec) {
        why = "Not all of it could be deleted: " + ec.message();
        RT_LOGF(RT_TAG_RUNTIME, "[movie] download: deleting %s: %s\n", kPacks[pack].name, ec.message().c_str());
        return false;
    }
    RT_LOGF(RT_TAG_RUNTIME, "[movie] download: deleted %s\n", kPacks[pack].name);
    // If another quality is installed but turned off, it plays now.
    std::vector<int> installed;
    bool anyOn = false;
    for (const ModInstall::Mod& mod : ModInstall::List())
        for (int other = 0; other < kPackCount; ++other)
            if (mod.name == kPacks[other].name) {
                installed.push_back(other);
                anyOn = anyOn || mod.enabled;
            }
    if (!anyOn && !installed.empty()) {
        const int best = *std::max_element(installed.begin(), installed.end());
        ModInstall::SetEnabled(kPacks[best].name, true);
        RT_LOGF(RT_TAG_RUNTIME, "[movie] download: turned the mod %s back on\n", kPacks[best].name);
    }
    return true;
}
} // namespace MovieDownload
