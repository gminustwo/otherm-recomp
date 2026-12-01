// HD movie replacements (hd_movie.h). The guest fields below are from the opening movie's player in save states taken
// on consecutive frames (NOTES.md 2026-11-29 "HD movies").
#include "hd_movie.h"

#include "hle_stubs.h"
#include "memory.h"
#include "mod_install.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <dolphin/gx/GXAurora.h>
#include <dav1d/dav1d.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

void* GuestToHostPtr(uint32_t addr, size_t len);  // hle/gx/gx_utils.cpp: the pointer aurora knows a guest texture by

namespace fs = std::filesystem;

namespace {

// The game's movie player (the slots at 0x80C7AA28):
//   +0x04  its file name: a string object (+4 length, +8 characters), "movie/dm01to02.sfd"
//   +0x14  the Sofdec handle
//   +0x1C  a movie frame number (the same as Sofdec's own counter at handle+0x68C, whose clock at handle+0x684 moves
//          100 units a frame); 1 apart in states taken on consecutive frames, 60 apart 2 s later. Read in the player
//          update it lags the frame the game then draws by 0 or 1 (the game fetches its next frame in between), so it
//          is read when the game draws the frame texture (Select): there it is the frame in the texture, 12 of 12
//          dumps (OTHERM_HD_MOVIE_DUMP) matching that disc frame at 45-50 dB PSNR, neighbors 31 dB at most. Captures
//          from two runs can't show this: Sofdec follows the audio clock, so runs differ by a frame (NOTES.md 2026-11-29).
//   +0x90  the frame's texture: +0x94 its size in bytes, +0x98 width << 16 | height (0x968F0C20, 0x12C000, 0x028001E0)
constexpr uint32_t kName = 0x04, kHandle = 0x14, kFrame = 0x1C;
constexpr int32_t kShownAhead = 0;
constexpr uint32_t kTexture = 0x90, kTextureBytes = 0x94, kTextureSize = 0x98;
constexpr double kSourceFps = 30000.0 / 1001.0;  // every movie on the disc (ffprobe of all 70)
constexpr size_t kDecodeAhead = 6;               // pictures decoded past the one shown
constexpr int64_t kSeekAhead = 120;              // further ahead than this: seek instead of decoding through

uint16_t Le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
uint32_t Le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }
uint64_t Le64(const uint8_t* p) { return Le32(p) | static_cast<uint64_t>(Le32(p + 4)) << 32; }

FILE* OpenRead(const fs::path& path) {
#if defined(_WIN32)
    return _wfopen(path.c_str(), L"rb");
#else
    return std::fopen(path.c_str(), "rb");
#endif
}

FILE* OpenWrite(const fs::path& path) {
#if defined(_WIN32)
    return _wfopen(path.c_str(), L"wb");
#else
    return std::fopen(path.c_str(), "wb");
#endif
}

bool SeekTo(FILE* file, uint64_t offset) {
#if defined(_WIN32)
    return _fseeki64(file, static_cast<long long>(offset), SEEK_SET) == 0;
#else
    return fseeko(file, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

// A temporal unit a decoder can start from: one that carries a sequence header (encoders repeat it with each key
// frame), after an optional temporal delimiter.
bool StartsWithSequenceHeader(const uint8_t* data, size_t size) {
    size_t at = 0;
    for (int obu = 0; obu < 2 && at < size; ++obu) {
        const uint8_t header = data[at];
        const int type = (header >> 3) & 15;
        if (type == 1) return true;                      // OBU_SEQUENCE_HEADER
        if (type != 2 || !(header & 2)) return false;    // only a sized temporal delimiter is skipped
        at += (header & 4) ? 2 : 1;
        uint64_t length = 0;
        for (int i = 0; i < 8 && at < size; ++i) {
            const uint8_t byte = data[at++];
            length |= static_cast<uint64_t>(byte & 0x7F) << (7 * i);
            if (!(byte & 0x80)) break;
        }
        at += static_cast<size_t>(length);
    }
    return false;
}

// What is relative to the user data folder is logged that way (no home folder in the log).
std::string DisplayPath(const fs::path& path) {
    std::error_code ec;
    const fs::path relative = fs::relative(path, RuntimeConfigFile::ApplicationDataDirectory(), ec);
    if (!ec && !relative.empty() && relative.native()[0] != '.') return RuntimeConfigFile::PathToUtf8(relative);
    return RuntimeConfigFile::PathToUtf8(path.filename());
}

struct IvfFrame {
    uint64_t offset = 0;  // of the temporal unit's data
    uint32_t size = 0;
    bool key = false;
};

// What aurora needs to know of a decoded picture.
uint32_t MatrixOf(const Dav1dPicture& picture) {
    const auto* seq = picture.seq_hdr;
    switch (seq ? seq->mtrx : DAV1D_MC_UNKNOWN) {
    case DAV1D_MC_BT470BG:
    case DAV1D_MC_BT601:
        return 0;
    case DAV1D_MC_BT2020_NCL:
        return 2;
    case DAV1D_MC_UNKNOWN:
        return picture.p.h >= 720 ? 1 : 0;  // untagged: what its size suggests
    default:
        return 1;
    }
}

AuroraMoviePicture Describe(const Dav1dPicture& pic) {
    AuroraMoviePicture out{};
    out.width = static_cast<u32>(pic.p.w);
    out.height = static_cast<u32>(pic.p.h);
    out.chromaShiftX = pic.p.layout == DAV1D_PIXEL_LAYOUT_I444 ? 0 : 1;
    out.chromaShiftY = pic.p.layout == DAV1D_PIXEL_LAYOUT_I420 ? 1 : 0;
    out.bitsPerSample = static_cast<u32>(pic.p.bpc);
    for (int i = 0; i < 3; ++i) {
        out.planes[i] = pic.data[i];
        out.strides[i] = static_cast<long long>(pic.stride[i == 0 ? 0 : 1]);
    }
    out.matrix = MatrixOf(pic);
    out.fullRange = pic.seq_hdr && pic.seq_hdr->color_range != 0;
    return out;
}

// An IVF file of AV1, read on a worker: dav1d decodes ahead of the frame the game asks for, and jumps (from the key
// frame at or before it) when the game asks for one far from what is decoded. The worker hands each picture to aurora
// as soon as it is decoded (AuroraUploadMoviePicture: a copy into GPU staging memory), so the game's thread only
// passes handles on.
class Stream {
public:
    static std::unique_ptr<Stream> Open(const fs::path& path, std::string& error) {
        std::unique_ptr<Stream> stream(new Stream());
        stream->file_ = OpenRead(path);
        if (!stream->file_) {
            error = "can't open it";
            return nullptr;
        }
        if (!stream->ReadIndex(error)) return nullptr;
        Dav1dSettings settings;
        dav1d_default_settings(&settings);
        settings.n_threads = 0;        // one per core: the game itself does little while a movie plays
        settings.max_frame_delay = 0;  // dav1d's choice for that many threads
        settings.logger.callback = nullptr;
        if (dav1d_open(&stream->ctx_, &settings) < 0) {
            error = "dav1d could not start";
            return nullptr;
        }
        stream->worker_ = std::thread([s = stream.get()] { s->Run(); });
        return stream;
    }

    ~Stream() {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        for (auto& [index, source] : ready_) AuroraReleaseMovieSource(source);
        if (ctx_) dav1d_close(&ctx_);
        if (file_) std::fclose(file_);
    }

    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    double Fps() const { return fps_; }
    int64_t Count() const { return static_cast<int64_t>(frames_.size()); }
    size_t KeyCount() const { return keys_; }
    uint64_t Seeks() const { return seeks_.load(); }
    uint64_t UploadWaits() const { return uploadWaits_.load(); }
    std::string Error() {
        std::lock_guard lock(mutex_);
        return error_;
    }

    // Frame `index`, handed to the caller (who passes it to aurora or releases it), or null while it is not decoded
    // yet (decoding moves to it).
    AuroraMovieSource* Take(int64_t index) {
        std::vector<AuroraMovieSource*> dropped;
        AuroraMovieSource* out = nullptr;
        {
            std::lock_guard lock(mutex_);
            while (!ready_.empty() && ready_.front().first < index) {
                dropped.push_back(ready_.front().second);
                ready_.pop_front();
            }
            if (!ready_.empty() && ready_.front().first == index) {
                out = ready_.front().second;
                ready_.pop_front();
            } else {
                const bool behind = !ready_.empty() ? ready_.front().first > index : index < seekBase_;
                const bool farAhead = ready_.empty() && index > std::max(highest_, seekBase_) + kSeekAhead;
                if ((behind || farAhead) && seekTo_ != index) {
                    seekTo_ = index;
                    seekBase_ = index;
                    highest_ = index - 1;
                }
            }
        }
        cv_.notify_all();
        for (auto* source : dropped) AuroraReleaseMovieSource(source);
        return out;
    }

private:
    Stream() = default;

    bool ReadIndex(std::string& error) {
        uint8_t header[32];
        if (std::fread(header, 1, sizeof(header), file_) != sizeof(header) || std::memcmp(header, "DKIF", 4) != 0) {
            error = "not an IVF file";
            return false;
        }
        if (std::memcmp(header + 8, "AV01", 4) != 0) {
            error = "not AV1 (" + std::string(reinterpret_cast<const char*>(header + 8), 4) + ")";
            return false;
        }
        width_ = Le16(header + 12);
        height_ = Le16(header + 14);
        const uint32_t rate = Le32(header + 16), scale = Le32(header + 20);
        uint64_t at = Le16(header + 6);
        uint64_t firstPts = 0, lastPts = 0;
        std::vector<uint8_t> head(16);
        while (SeekTo(file_, at)) {
            uint8_t frameHeader[12];
            if (std::fread(frameHeader, 1, sizeof(frameHeader), file_) != sizeof(frameHeader)) break;
            const uint32_t size = Le32(frameHeader);
            const uint64_t pts = Le64(frameHeader + 4);
            const size_t got = std::fread(head.data(), 1, std::min<size_t>(size, head.size()), file_);
            if (size == 0 || got < std::min<size_t>(size, head.size())) break;
            IvfFrame frame{at + sizeof(frameHeader), size, StartsWithSequenceHeader(head.data(), got)};
            if (frames_.empty()) firstPts = pts;
            lastPts = pts;
            frames_.push_back(frame);
            at += sizeof(frameHeader) + size;
        }
        if (frames_.empty()) {
            error = "no frames in it";
            return false;
        }
        // The last unit can be cut short (a copy still being written): drop it if it is.
        if (!SeekTo(file_, frames_.back().offset + frames_.back().size - 1) || std::fgetc(file_) == EOF) frames_.pop_back();
        if (frames_.empty()) {
            error = "no complete frame in it";
            return false;
        }
        frames_.front().key = true;
        for (const auto& frame : frames_) keys_ += frame.key ? 1 : 0;
        // The rate from the time stamps (an IVF's time base is not always one tick a frame).
        if (frames_.size() > 1 && rate != 0 && scale != 0 && lastPts > firstPts)
            fps_ = static_cast<double>(frames_.size() - 1) * rate / (static_cast<double>(lastPts - firstPts) * scale);
        else if (rate != 0 && scale != 0)
            fps_ = static_cast<double>(rate) / scale;
        if (!(fps_ > 1.0 && fps_ < 1000.0)) fps_ = kSourceFps;
        return true;
    }

    void Fail(const std::string& what) {
        std::lock_guard lock(mutex_);
        if (error_.empty()) error_ = what;
    }

    // Hands a decoded picture to aurora. While every staging buffer is busy (the GPU still copying from them) it waits
    // a little; a seek or the end of the stream gives up on it.
    AuroraMovieSource* Upload(const Dav1dPicture& picture) {
        if (picture.p.layout == DAV1D_PIXEL_LAYOUT_I400) {
            Fail("the copy is monochrome (4:0:0), which isn't supported");
            return nullptr;
        }
        const AuroraMoviePicture description = Describe(picture);
        for (int attempt = 0; attempt < 500; ++attempt) {
            if (AuroraMovieSource* source = AuroraUploadMoviePicture(&description)) return source;
            {
                std::lock_guard lock(mutex_);
                if (stop_ || seekTo_ >= 0) return nullptr;
            }
            ++uploadWaits_;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        Fail("no GPU staging buffer came free for a second");
        return nullptr;
    }

    void Run() {
        Dav1dData pending{};
        int64_t nextFeed = 0, discardBelow = 0;
        bool drained = false;
        std::unique_lock lock(mutex_);
        while (!stop_) {
            if (seekTo_ >= 0) {
                const int64_t target = std::clamp<int64_t>(seekTo_, 0, Count() - 1);
                seekTo_ = -1;
                std::vector<AuroraMovieSource*> dropped;
                for (auto& entry : ready_) dropped.push_back(entry.second);
                ready_.clear();
                lock.unlock();
                for (auto* source : dropped) AuroraReleaseMovieSource(source);
                dav1d_data_unref(&pending);
                dav1d_flush(ctx_);
                int64_t start = target;
                while (start > 0 && !frames_[static_cast<size_t>(start)].key) --start;
                nextFeed = start;
                discardBelow = target;
                drained = false;
                ++seeks_;
                lock.lock();
                continue;
            }
            if (ready_.size() >= kDecodeAhead || drained) {
                cv_.wait(lock);
                continue;
            }
            lock.unlock();
            if (pending.sz == 0 && nextFeed < Count()) {
                const IvfFrame& frame = frames_[static_cast<size_t>(nextFeed)];
                uint8_t* data = dav1d_data_create(&pending, frame.size);
                if (data && SeekTo(file_, frame.offset) && std::fread(data, 1, frame.size, file_) == frame.size) {
                    pending.m.timestamp = nextFeed;
                } else {
                    dav1d_data_unref(&pending);
                    Fail("a read failed");
                }
                ++nextFeed;
            }
            if (pending.sz > 0) {
                const int sent = dav1d_send_data(ctx_, &pending);
                if (sent < 0 && sent != DAV1D_ERR(EAGAIN)) {
                    dav1d_data_unref(&pending);
                    Fail("dav1d refused frame " + std::to_string(nextFeed - 1) + " (" + std::to_string(sent) + ")");
                }
            }
            Dav1dPicture picture{};
            const int got = dav1d_get_picture(ctx_, &picture);
            AuroraMovieSource* source = nullptr;
            const int64_t index = got == 0 ? picture.m.timestamp : -1;
            if (got == 0 && index >= discardBelow) source = Upload(picture);
            if (got == 0) dav1d_picture_unref(&picture);
            lock.lock();
            if (got == 0) {
                if (source == nullptr || seekTo_ >= 0) {
                    lock.unlock();
                    if (source != nullptr) AuroraReleaseMovieSource(source);
                    lock.lock();
                } else {
                    highest_ = std::max<int64_t>(highest_, index);
                    ready_.emplace_back(index, source);
                }
            } else if (got == DAV1D_ERR(EAGAIN)) {
                if (pending.sz == 0 && nextFeed >= Count()) drained = true;  // everything sent and given back
            } else {
                lock.unlock();
                Fail("dav1d failed to decode (" + std::to_string(got) + ")");
                lock.lock();
                if (pending.sz == 0 && nextFeed >= Count()) drained = true;
            }
        }
        lock.unlock();
        dav1d_data_unref(&pending);
    }

    FILE* file_ = nullptr;
    Dav1dContext* ctx_ = nullptr;
    std::vector<IvfFrame> frames_;
    uint32_t width_ = 0, height_ = 0;
    double fps_ = 0;
    size_t keys_ = 0;
    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;
    int64_t seekTo_ = 0;    // the worker starts from the first frame
    int64_t seekBase_ = 0;  // the frame decoding last (re)started at
    int64_t highest_ = -1;  // the furthest frame decoded since
    std::deque<std::pair<int64_t, AuroraMovieSource*>> ready_;
    std::atomic<uint64_t> uploadWaits_{0};
    std::string error_;
    std::atomic<uint64_t> seeks_{0};
};

// One player's movie.
struct Playing {
    uint32_t player = 0, handle = 0;
    std::string movie;                // "movie/dm01to02.sfd"
    std::unique_ptr<Stream> stream;   // null: no copy of this movie
    const void* texture = nullptr;    // the game's frame texture, as aurora knows it
    double ratio = 1.0;               // copy frames per movie frame
    bool playing = false;             // status 2 seen: its draws take the copy's pictures
    int32_t gameFrame = -1;           // the movie frame the last draw showed
    uint32_t framesOnMovieFrame = 0;  // game frames since that movie frame first showed
    uint32_t drawnAt = UINT32_MAX;    // VI_HLE_PresentedFrames() at the last draw
    int64_t shown = -1;
    uint64_t pictures = 0, late = 0;
    bool reportedError = false;
    bool ranOut = false;              // the copy ended before the movie
    // A movie started from the beginning has no frame texture yet at its first updates (the player sets it up while
    // the movie prepares): Open looks again each update until it is there.
    bool awaitingTexture = false;
    uint32_t textureWaits = 0, textureWaitsPlaying = 0;
};

std::mutex g_mutex;
std::vector<std::unique_ptr<Playing>> g_playing;   // a player can prepare the next movie while one plays
Playing* g_drawn = nullptr;                        // the playing one whose frame texture aurora replaces
const void* g_published = nullptr;                 // the texture AuroraSetMoviePicture replaces now
std::set<std::string> g_reportedMissing;
std::atomic<int> g_enabled{-1};                    // -1: not read from the config yet

bool LogEveryFrame() {
    static const bool on = std::getenv("OTHERM_LOG_HD_MOVIE") != nullptr;
    return on;
}

std::string ReadName(uint32_t player) {
    uint32_t object = 0, length = 0, text = 0;
    if (!Memory::TryRead32(player + kName, object) || !Memory::TryRead32(object + 4, length) ||
        !Memory::TryRead32(object + 8, text) || length == 0 || length > 96 || !Memory::Contains(text, length)) {
        return {};
    }
    std::string name(length, '\0');
    for (uint32_t i = 0; i < length; ++i) name[i] = static_cast<char>(Memory::Read8(text + i));
    for (char c : name)
        if (c < 0x20 || c > 0x7E) return {};
    return name;
}

// The copy to play for `movie` ("movie/dm01to02.sfd"), or empty.
fs::path FindCopy(const std::string& movie, std::string& note) {
    const fs::path stem = fs::path(movie).stem();
    const fs::path file = fs::path(stem).concat(".ivf");
    std::error_code ec;
    const fs::path disc = RuntimeConfigFile::ResolvedDvdRoot() / "files" / fs::path(movie);
    const std::string servedText = DVD_HLE_HostPath("/" + movie);
    const fs::path served = RuntimeConfigFile::PathFromUtf8(servedText);
    const bool fromDisc = servedText.empty() || fs::equivalent(served, disc, ec);
    if (!fromDisc) {
        // A mod's own cut: only a copy in that mod's folder fits it.
        const fs::path mods = ModInstall::Folder();
        const fs::path relative = fs::relative(served, mods, ec);
        if (!ec && !relative.empty() && relative.native()[0] != '.') {
            const fs::path candidate = mods / *relative.begin() / "movies" / file;
            if (fs::is_regular_file(candidate, ec)) return candidate;
        }
        note = "a mod replaces it and has no copy of its own in its movies folder";
        return {};
    }
    const fs::path own = HdMovie::Folder() / file;
    if (fs::is_regular_file(own, ec)) return own;
    for (const auto& mod : ModInstall::List()) {
        if (!mod.enabled) continue;
        const fs::path candidate = ModInstall::Folder() / RuntimeConfigFile::PathFromUtf8(mod.name) / "movies" / file;
        if (fs::is_regular_file(candidate, ec)) return candidate;
    }
    note = "none in movies/ or an enabled mod's movies/ folder";
    return {};
}

void Discard(AuroraMovieSource* source) {
    if (source != nullptr) AuroraReleaseMovieSource(source);
}

void Finish(Playing& p, const char* why) {
    if (g_drawn == &p) g_drawn = nullptr;
    if (p.stream) {
        if (g_published == p.texture) {
            AuroraSetMoviePicture(nullptr, nullptr, nullptr);
            g_published = nullptr;
        }
        RT_LOGF(RT_TAG_RUNTIME,
                "[movie] HD: %s %s at movie frame %d (copy frame %lld of %lld): %llu pictures, %llu late, %llu seeks, "
                "%llu waits for a staging buffer\n",
                p.movie.c_str(), why, p.gameFrame, static_cast<long long>(p.shown),
                static_cast<long long>(p.stream->Count()), static_cast<unsigned long long>(p.pictures),
                static_cast<unsigned long long>(p.late), static_cast<unsigned long long>(p.stream->Seeks()),
                static_cast<unsigned long long>(p.stream->UploadWaits()));
    }
}

// Opens the copy of p's movie once the player's name and frame texture are there; until then (a movie started from its
// beginning: the player sets its texture up while the movie prepares) awaitingTexture asks for another look at the
// next update. Reported only when the texture is still missing 30 updates into playing.
void Open(Playing& p, int32_t status) {
    p.awaitingTexture = false;
    if (p.movie.empty()) p.movie = ReadName(p.player);
    uint32_t texture = 0, bytes = 0, size = 0;
    if (p.movie.empty() || !Memory::TryRead32(p.player + kTexture, texture) ||
        !Memory::TryRead32(p.player + kTextureBytes, bytes) || !Memory::TryRead32(p.player + kTextureSize, size) ||
        texture == 0 || bytes != (size >> 16) * (size & 0xFFFF) * 4) {
        ++p.textureWaits;
        if (status != 2 || ++p.textureWaitsPlaying < 30) {
            p.awaitingTexture = true;
            return;
        }
        RT_LOGF(RT_TAG_RUNTIME,
                "[movie] HD: %s: the player's frame texture is not where it was expected (0x%08X %u 0x%08X) after %u "
                "updates\n",
                p.movie.empty() ? "a movie" : p.movie.c_str(), texture, bytes, size, p.textureWaits);
        return;
    }
    std::string note;
    const fs::path copy = FindCopy(p.movie, note);
    if (copy.empty()) {
        if (g_reportedMissing.insert(p.movie).second)
            RT_LOGF(RT_TAG_RUNTIME, "[movie] HD: no copy of %s (%s)\n", p.movie.c_str(), note.c_str());
        return;
    }
    std::string error;
    p.stream = Stream::Open(copy, error);
    if (!p.stream) {
        RT_LOGF(RT_TAG_RUNTIME, "[movie] HD: %s can't be used: %s\n", DisplayPath(copy).c_str(), error.c_str());
        return;
    }
    p.texture = GuestToHostPtr(texture, bytes);
    p.ratio = p.stream->Fps() / kSourceFps;
    RT_LOGF(RT_TAG_RUNTIME,
            "[movie] HD: %s plays %s: %ux%u AV1, %lld frames at %.3f FPS (%.2f a movie frame), %zu key frames; the "
            "game's frame texture 0x%08X %ux%u (there after %u update(s) of the movie %s)\n",
            p.movie.c_str(), DisplayPath(copy).c_str(), p.stream->Width(), p.stream->Height(),
            static_cast<long long>(p.stream->Count()), p.stream->Fps(), p.ratio, p.stream->KeyCount(), texture,
            size >> 16, size & 0xFFFF, p.textureWaits, status == 2 ? "playing" : "preparing");
}

std::unique_ptr<Playing> Start(uint32_t player, uint32_t handle, int32_t status) {
    auto p = std::make_unique<Playing>();
    p->player = player;
    p->handle = handle;
    Open(*p, status);
    return p;
}

Playing* Find(uint32_t player) {
    for (auto& p : g_playing)
        if (p->player == player) return p.get();
    return nullptr;
}

// Tests: OTHERM_HD_MOVIE_DUMP=<n> writes the game's own frame texture (decoded from GX RGBA8 tiles) at every n-th game
// frame of a movie, up to 12, to <UserData>/hd_movie_dump/<movie>_<frame read>.ppm: matched against the disc movie's
// frames it shows which frame the game draws when Select reads the number (kShownAhead), within one run.
void DumpGameTexture(const Playing& p, int32_t frame) {
    static const int every = [] {
        const char* v = std::getenv("OTHERM_HD_MOVIE_DUMP");
        return v ? std::max(1, std::atoi(v)) : 0;
    }();
    static int draws = 0, written = 0;
    if (every == 0 || written >= 12 || draws++ % every != 0) return;
    uint32_t texture = 0, size = 0;
    if (!Memory::TryRead32(p.player + kTexture, texture) || !Memory::TryRead32(p.player + kTextureSize, size)) return;
    const uint32_t width = size >> 16, height = size & 0xFFFF;
    if (width == 0 || height == 0 || width % 4 || height % 4 || !Memory::Contains(texture, width * height * 4)) return;
    std::vector<uint8_t> rgb(static_cast<size_t>(width) * height * 3);
    const uint8_t* tiles = Memory::GetPointer(texture, width * height * 4);
    for (uint32_t ty = 0; ty < height / 4; ++ty) {
        for (uint32_t tx = 0; tx < width / 4; ++tx) {
            const uint8_t* tile = tiles + (static_cast<size_t>(ty) * (width / 4) + tx) * 64;
            for (uint32_t i = 0; i < 16; ++i) {
                const size_t at = ((static_cast<size_t>(ty) * 4 + i / 4) * width + tx * 4 + i % 4) * 3;
                rgb[at] = tile[i * 2 + 1];          // AR pairs, then GB pairs
                rgb[at + 1] = tile[32 + i * 2];
                rgb[at + 2] = tile[32 + i * 2 + 1];
            }
        }
    }
    const fs::path folder = RuntimeConfigFile::ApplicationDataDirectory() / "hd_movie_dump";
    std::error_code ec;
    fs::create_directories(folder, ec);
    const std::string name = fs::path(p.movie).stem().string() + "_" + std::to_string(frame) + ".ppm";
    if (FILE* out = OpenWrite(folder / name)) {
        std::fprintf(out, "P6\n%u %u\n255\n", width, height);
        std::fwrite(rgb.data(), 1, rgb.size(), out);
        std::fclose(out);
        ++written;
        RT_LOGF(RT_TAG_RUNTIME, "[movie] HD dump: hd_movie_dump/%s (the game's texture when frame %d was read)\n",
                name.c_str(), frame);
    }
}

// The game is drawing `p`'s frame texture: hand aurora the copy's picture for the movie frame in it. Runs on the game's
// thread inside the draw (aurora's replacement_for), so the frame number read here is the one the game just fetched.
void Select(Playing& p) {
    uint32_t raw = 0;
    if (!p.stream || !Memory::TryRead32(p.player + kFrame, raw)) return;
    const int32_t frame = static_cast<int32_t>(raw) + kShownAhead;
    if (static_cast<uint32_t>(VI_HLE_PresentedFrames()) != p.drawnAt) DumpGameTexture(p, frame);
    const uint32_t drawnAt = VI_HLE_PresentedFrames();
    if (frame != p.gameFrame) {
        p.gameFrame = frame;
        p.framesOnMovieFrame = 0;
    } else if (drawnAt != p.drawnAt) {
        ++p.framesOnMovieFrame;
    }
    p.drawnAt = drawnAt;
    // While a movie plays the game runs at 30 FPS: a new movie frame every game frame. Should it run at 60, a movie
    // frame stays up for two game frames and the second shows the copy's in-between picture (if it has one); past
    // that (the game holding a frame longer) the copy holds too rather than running ahead of the game.
    const double movieTime = std::max(frame, 0) + std::min(0.5 * p.framesOnMovieFrame, 0.5);
    const int64_t unclamped = static_cast<int64_t>(std::floor(movieTime * p.ratio + 1e-3));
    if (unclamped >= p.stream->Count() + static_cast<int64_t>(std::ceil(p.ratio))) {
        // The copy is shorter than the movie (cut off, or made from another cut): the game's own picture from here.
        if (!p.ranOut) {
            p.ranOut = true;
            RT_LOGF(RT_TAG_RUNTIME, "[movie] HD: %s: the copy ends at its frame %lld, before movie frame %d; the game's "
                    "own picture plays on\n", p.movie.c_str(), static_cast<long long>(p.stream->Count()), frame);
            AuroraSetMoviePicture(nullptr, nullptr, nullptr);
            g_published = nullptr;
        }
        return;
    }
    const int64_t wanted = std::clamp<int64_t>(unclamped, 0, p.stream->Count() - 1);
    if (wanted == p.shown) return;
    // A picture the 30 FPS game frames would skip (a 59.94 FPS copy's odd ones) is presented a display period before
    // the frame's own (AuroraSetMoviePicture's `between`).
    const int64_t between = p.shown >= 0 && wanted - 1 > p.shown && wanted - 1 - p.shown <= 2 ? wanted - 1 : -1;
    AuroraMovieSource* betweenPicture = between >= 0 ? p.stream->Take(between) : nullptr;
    AuroraMovieSource* picture = p.stream->Take(wanted);
    if (LogEveryFrame()) {
        RT_LOGF(RT_TAG_RUNTIME, "[movie] HD frame: movie %d (+%u) -> copy %lld%s%s\n", frame, p.framesOnMovieFrame,
                static_cast<long long>(wanted), between < 0 ? "" : betweenPicture ? " after the one before it" : "",
                picture ? "" : " (not decoded yet)");
    }
    if (picture == nullptr) {
        Discard(betweenPicture);
        ++p.late;
        return;
    }
    if (betweenPicture != nullptr) ++p.pictures;
    AuroraSetMoviePicture(p.texture, picture, betweenPicture);
    g_published = p.texture;
    p.shown = wanted;
    ++p.pictures;
}

void ProvidePicture(void*) {
    std::lock_guard lock(g_mutex);
    if (g_drawn != nullptr) Select(*g_drawn);
}


}  // namespace

namespace HdMovie {

bool Enabled() {
    int value = g_enabled.load(std::memory_order_relaxed);
    if (value < 0) {
        value = RuntimeConfigFile::HdMovies(true) ? 1 : 0;
        g_enabled.store(value, std::memory_order_relaxed);
    }
    return value != 0;
}

void SetEnabled(bool enabled) {
    g_enabled.store(enabled ? 1 : 0, std::memory_order_relaxed);
    RuntimeConfigFile::SetHdMovies(enabled);
    RT_LOGF(RT_TAG_RUNTIME, "[settings] HD movies %s\n", enabled ? "on" : "off");
    if (!enabled) StopAll();  // a movie playing now goes back to the game's own picture
}

fs::path Folder() { return RuntimeConfigFile::ApplicationDataDirectory() / "movies"; }

Copies InstalledCopies() {
    static std::mutex mutex;
    static Copies counted;
    static std::chrono::steady_clock::time_point countedAt;
    std::lock_guard lock(mutex);
    const auto now = std::chrono::steady_clock::now();
    if (countedAt != std::chrono::steady_clock::time_point{} && now - countedAt < std::chrono::seconds(2)) return counted;
    Copies copies;
    std::set<std::string> names;
    const auto countIn = [&names](const fs::path& dir) {
        size_t n = 0;
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->path().extension() == ".ivf" && it->is_regular_file(ec)) {
                ++n;
                names.insert(RuntimeConfigFile::PathToUtf8(it->path().stem()));
            }
        }
        return n;
    };
    copies.own = countIn(Folder());
    for (const auto& mod : ModInstall::List()) {
        if (!mod.enabled) continue;
        const size_t n = countIn(ModInstall::Folder() / RuntimeConfigFile::PathFromUtf8(mod.name) / "movies");
        if (n != 0) copies.mods.emplace_back(mod.name, n);
    }
    copies.movies = names.size();
    counted = copies;
    countedAt = now;
    return copies;
}

std::string DescribeSources(const Copies& copies) {
    std::string mods;
    for (const auto& [name, count] : copies.mods) mods += (mods.empty() ? "" : ", ") + name;
    if (!mods.empty()) mods = (copies.mods.size() == 1 ? "the mod " : "the mods ") + mods;
    if (copies.own == 0) return mods;
    return mods.empty() ? "the movies folder" : "the movies folder and " + mods;
}

void LogCopies() {
    const Copies copies = InstalledCopies();
    std::string where = std::to_string(copies.own) + " in the movies folder";
    for (const auto& [name, count] : copies.mods) where += ", " + std::to_string(count) + " in mod \"" + name + "\"";
    RT_LOGF(RT_TAG_RUNTIME, "[movie] HD copies of %zu movie(s): %s; HD movies %s\n", copies.movies, where.c_str(),
            Enabled() ? "on" : "off");
}

void Update(uint32_t player, int32_t status) {
    if (!Enabled()) return;
    uint32_t handle = 0;
    if (!Memory::TryRead32(player + kHandle, handle) || handle == 0) return;
    std::lock_guard lock(g_mutex);
    Playing* p = Find(player);
    if (p != nullptr && p->handle != handle) {  // the player went on to another movie without us seeing the end
        Finish(*p, "replaced");
        g_playing.erase(std::find_if(g_playing.begin(), g_playing.end(), [&](auto& q) { return q.get() == p; }));
        p = nullptr;
    }
    if (p == nullptr) {
        g_playing.push_back(Start(player, handle, status));
        p = g_playing.back().get();
    } else if (p->awaitingTexture) {
        Open(*p, status);
    }
    if (!p->stream || status != 2) return;  // preparing: the worker decodes the first pictures meanwhile

    if (!p->reportedError) {
        if (const std::string error = p->stream->Error(); !error.empty()) {
            p->reportedError = true;
            RT_LOGF(RT_TAG_RUNTIME, "[movie] HD: %s: %s\n", p->movie.c_str(), error.c_str());
        }
    }
    if (!p->playing || g_drawn != p) {
        // From now on aurora asks for this movie's picture each time the game draws its frame texture
        // (ProvidePicture): the frame number is read there, after the game has fetched that frame.
        p->playing = true;
        g_drawn = p;
        static const bool registered = [] {
            AuroraSetMovieProvider(ProvidePicture, nullptr);
            return true;
        }();
        (void)registered;
        AuroraSetMoviePicture(p->texture, nullptr, nullptr);
        g_published = p->texture;
    }
}

void Ended(uint32_t player) {
    std::lock_guard lock(g_mutex);
    const auto it = std::find_if(g_playing.begin(), g_playing.end(), [&](auto& p) { return p->player == player; });
    if (it == g_playing.end()) return;
    Finish(**it, "ended");
    // The worker is joined on this thread: the game waits a moment at the end of a movie, not during it.
    g_playing.erase(it);
}

void StopAll() {
    std::lock_guard lock(g_mutex);
    for (auto& p : g_playing) Finish(*p, "stopped");
    g_playing.clear();
    if (g_published != nullptr) {
        AuroraSetMoviePicture(nullptr, nullptr, nullptr);
        g_published = nullptr;
    }
}

}  // namespace HdMovie
