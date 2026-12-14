#include "gx_thread.hpp"

#include "command_processor.hpp"
#include "fifo.hpp"
#include "../gfx/common.hpp"
#include "../internal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>

#if defined(__ANDROID__) || defined(__linux__)
#include <pthread.h>
#endif

namespace aurora::gx::fifo {

void submit() {
  if (async::on()) {
    async::flush();
  } else {
    drain();
  }
}

namespace async {
static Module Log("aurora::gx::thread");

bool g_on = false;

namespace {

enum class Kind : uint8_t {
  Stream,  // register writes and draws the GX calls made, big endian
  List,    // a display list, big endian
  ListLE,
  Raw,   // packed direct vertices (submit_raw_draw)
  Call,  // a CallFn, then its arguments
};

// Every record starts 8 bytes aligned, its payload right after it.
struct Record {
  uint32_t size;  // the payload's
  Kind kind;
  uint8_t drawCommand;  // Raw: primitive | vertex format
  uint16_t vtxCount;    // Raw
};
static_assert(sizeof(Record) == 8);

constexpr uint32_t align8(uint32_t size) noexcept { return (size + 7u) & ~7u; }

struct Batch {
  std::unique_ptr<uint8_t[]> data;
  uint32_t size = 0;
  uint32_t capacity = 0;
};

// Enough for a whole frame. A batch goes out early while the graphics thread has nothing else to do, so that it starts
// on a frame at once and a sync() at the end of one has little left to wait for.
constexpr uint32_t kBatchCount = 256;
constexpr uint32_t kBatchBytes = 32 * 1024;
constexpr uint32_t kEarlyBatchBytes = 4 * 1024;
// How often the graphics thread looks for the next batch before it sleeps (about 0.1 ms; waking it costs the producer
// a system call)
constexpr uint32_t kSpins = 4000;

auto& s_batches = *new std::array<Batch, kBatchCount>;  // never freed: the thread may outlive main()'s statics
std::atomic<uint32_t> s_head{0};  // batches handed over; the producer fills s_batches[s_head]
std::atomic<uint32_t> s_tail{0};  // batches decoded; moved under s_consumer
uint32_t s_lastRecord = 0;        // producer: where the open batch's last record starts
std::mutex s_consumer;            // held while decoding a batch

std::atomic<bool> s_running{false};
std::atomic<bool> s_stop{false};
std::atomic<bool> s_abandon{false};
std::atomic<bool> s_sleeping{false};
std::mutex s_wakeMutex;
std::condition_variable s_wake;
thread_local bool t_worker = false;

inline void relax() noexcept {
#if defined(__aarch64__)
  __asm__ __volatile__("isb");  // a short pause on every core; "yield" is none on a Cortex-A57
#elif defined(__x86_64__) || defined(_M_X64)
  __builtin_ia32_pause();
#else
  std::this_thread::yield();
#endif
}

void decode_commands(const uint8_t* data, uint32_t size, bool bigEndian, std::unique_lock<std::recursive_mutex>& gpuLock) {
  uint32_t consumed = 0;
  bool retried = false;
  for (;;) {
    if (!gpuLock.owns_lock()) gpuLock.lock();
    const uint32_t count = process(data + consumed, size - consumed, bigEndian);
    if (count == 0 && retried) throw gfx::StagingCapacityError("draw does not fit after capacity submission");
    consumed += count;
    if (consumed >= size) return;
    gpuLock.unlock();  // split_staging_batch waits for the frame worker, which needs the lock
    gfx::split_staging_batch();
    retried = true;
  }
}

void decode(const Batch& batch) {
  // AURORA_GX_THREAD_LAG=<microseconds> (tests): the graphics thread falls that far behind with every batch, so that
  // anything the game reuses too early shows in the picture.
  static const int lag = [] {
    const char* value = std::getenv("AURORA_GX_THREAD_LAG");
    return value != nullptr ? std::atoi(value) : 0;
  }();
  if (lag > 0 && t_worker) std::this_thread::sleep_for(std::chrono::microseconds(lag));
  // The frame worker still owns the renderer's state until it has sealed the last frame (fifo::drain waits the same way).
  wait_for_frame_worker_sealed();
  // Held from one command to the next: a frame has thousands of small display lists.
  std::unique_lock gpuLock(renderer_gpu_mutex(), std::defer_lock);
  for (uint32_t pos = 0; pos < batch.size;) {
    const Record& record = *reinterpret_cast<const Record*>(batch.data.get() + pos);
    const uint8_t* payload = batch.data.get() + pos + sizeof(Record);
    pos += align8(static_cast<uint32_t>(sizeof(Record)) + record.size);
    try {
      switch (record.kind) {
      case Kind::Stream:
        decode_commands(payload, record.size, true, gpuLock);
        break;
      case Kind::List:
      case Kind::ListLE:
        g_replayingDisplayList = true;
        decode_commands(payload, record.size, record.kind == Kind::List, gpuLock);
        break;
      case Kind::Raw:
        if (gpuLock.owns_lock()) gpuLock.unlock();
        decode_raw_draw(static_cast<GXPrimitive>(record.drawCommand & ~7u), static_cast<GXVtxFmt>(record.drawCommand & 7u),
                        payload, record.vtxCount, record.size);
        break;
      case Kind::Call: {
        // May need the frame worker (a split before a screen copy), so never under the lock
        if (gpuLock.owns_lock()) gpuLock.unlock();
        CallFn fn;
        std::memcpy(&fn, payload, sizeof(fn));
        fn(payload + sizeof(fn));
        break;
      }
      }
    } catch (const std::exception& e) {
      // As the runtime does with a display list that fails on its own thread: that one is lost, the next ones draw
      static int s_failed = 0;
      if (s_failed++ < 16) Log.error("GX commands dropped: {}", e.what());
    } catch (...) {
      static int s_failed = 0;
      if (s_failed++ < 16) Log.error("GX commands dropped");
    }
    g_replayingDisplayList = false;
  }
}

// Decodes the oldest batch, if there is one. Under s_consumer.
bool decode_next() {
  const uint32_t tail = s_tail.load(std::memory_order_relaxed);
  if (tail == s_head.load(std::memory_order_acquire)) return false;
  Batch& batch = s_batches[tail % kBatchCount];
  decode(batch);
  batch.size = 0;
  s_tail.store(tail + 1, std::memory_order_release);
  return true;
}

bool idle() noexcept { return s_tail.load(std::memory_order_acquire) == s_head.load(std::memory_order_relaxed); }

void thread_main() {
  t_worker = true;
#if defined(__ANDROID__) || defined(__linux__)
  pthread_setname_np(pthread_self(), "gx");
#endif
  for (uint32_t spins = 0;;) {
    if (s_abandon.load(std::memory_order_acquire)) break;
    if (s_tail.load(std::memory_order_acquire) != s_head.load(std::memory_order_acquire)) {
      std::lock_guard consumer(s_consumer);
      decode_next();
      spins = 0;
      continue;
    }
    if (s_stop.load(std::memory_order_acquire)) break;
    if (++spins < kSpins) {
      relax();
      continue;
    }
    // publish() stores s_head, then reads s_sleeping; this stores s_sleeping, then reads s_head: one of the two sees
    // the other's
    std::unique_lock lock(s_wakeMutex);
    s_sleeping.store(true, std::memory_order_seq_cst);
    s_wake.wait(lock, [] {
      return s_stop.load(std::memory_order_acquire) || s_abandon.load(std::memory_order_acquire) ||
             s_tail.load(std::memory_order_acquire) != s_head.load(std::memory_order_seq_cst);
    });
    s_sleeping.store(false, std::memory_order_relaxed);
    spins = 0;
  }
  s_running.store(false, std::memory_order_release);
}

Batch& open_batch() noexcept { return s_batches[s_head.load(std::memory_order_relaxed) % kBatchCount]; }

void grow(Batch& batch, uint32_t needed) {
  const uint32_t capacity = std::max({needed, batch.capacity * 2, kBatchBytes + 4096u});
  std::unique_ptr<uint8_t[]> data(new uint8_t[capacity]);
  if (batch.size != 0) std::memcpy(data.get(), batch.data.get(), batch.size);
  batch.data = std::move(data);
  batch.capacity = capacity;
}

// A new record in the open batch; returns where its payload goes.
uint8_t* begin_record(Kind kind, uint32_t size, uint8_t drawCommand = 0, uint16_t vtxCount = 0) {
  Batch& batch = open_batch();
  const uint32_t start = align8(batch.size);
  const uint32_t end = start + static_cast<uint32_t>(sizeof(Record)) + size;
  if (end > batch.capacity) UNLIKELY { grow(batch, align8(end)); }
  const Record record{size, kind, drawCommand, vtxCount};
  std::memcpy(batch.data.get() + start, &record, sizeof(record));
  s_lastRecord = start;
  batch.size = end;
  return batch.data.get() + start + sizeof(Record);
}

void end_record() {
  const uint32_t size = open_batch().size;
  if (size >= kBatchBytes || (size >= kEarlyBatchBytes && idle())) publish();
}

void stream_bytes(const uint8_t* data, uint32_t size) {
  Batch& batch = open_batch();
  if (batch.size != 0) {
    auto* last = reinterpret_cast<Record*>(batch.data.get() + s_lastRecord);
    if (last->kind == Kind::Stream && batch.size + size <= batch.capacity) {
      std::memcpy(batch.data.get() + batch.size, data, size);
      last->size += size;
      batch.size += size;
      return;
    }
  }
  std::memcpy(begin_record(Kind::Stream, size), data, size);
}

void end_thread(std::atomic<bool>& how) {
  g_on = false;
  {
    std::lock_guard lock(s_wakeMutex);
    how.store(true, std::memory_order_release);
  }
  s_wake.notify_one();
  while (s_running.load(std::memory_order_acquire)) std::this_thread::yield();
}

} // namespace

bool on_worker() noexcept { return t_worker; }

bool pending() noexcept { return detail::sBufferSize != 0 || open_batch().size != 0 || !idle(); }

void flush() {
  if (detail::sBufferSize == 0) return;
  stream_bytes(detail::sBufferData, detail::sBufferSize);
  detail::sBufferSize = 0;
  end_record();
}

void append_stream(const uint8_t* data, uint32_t size) {
  flush();
  stream_bytes(data, size);
  end_record();
}

void submit_list(const uint8_t* data, uint32_t size, bool bigEndian, bool cpWrites) {
  if (size == 0) return;
  flush();
  if (cpWrites) mirror_list(data, size, bigEndian);
  // Matrix loads the game writes straight to the FIFO come here one by one; as stream bytes they cost no record.
  // (What sets a list apart is a genMode write, a BP register.)
  const uint8_t opcode = data[0] & 0xF8u;
  const bool oneLoad = bigEndian && ((size == 5 && opcode >= 0x20 && opcode <= 0x38) ||
                                     (data[0] == 0x10 && size >= 9 &&
                                      size == 5u + (((uint32_t{data[1]} << 8) | data[2]) + 1u) * 4u));
  if (oneLoad) {
    stream_bytes(data, size);
  } else {
    std::memcpy(begin_record(bigEndian ? Kind::List : Kind::ListLE, size), data, size);
  }
  end_record();
}

void submit_raw_draw(GXPrimitive prim, GXVtxFmt fmt, const uint8_t* vertices, uint16_t vtxCount, uint32_t vertexBytes) {
  flush();
  std::memcpy(begin_record(Kind::Raw, vertexBytes, static_cast<uint8_t>(prim | fmt), vtxCount), vertices, vertexBytes);
  end_record();
}

void submit_call(CallFn fn, const void* args, uint32_t size) {
  flush();
  uint8_t* payload = begin_record(Kind::Call, static_cast<uint32_t>(sizeof(fn)) + size);
  std::memcpy(payload, &fn, sizeof(fn));
  std::memcpy(payload + sizeof(fn), args, size);
  end_record();
}

void publish() {
  if (open_batch().size == 0) return;
  const uint32_t head = s_head.load(std::memory_order_relaxed) + 1;
  s_head.store(head, std::memory_order_seq_cst);
  if (s_sleeping.load(std::memory_order_seq_cst)) {
    { std::lock_guard lock(s_wakeMutex); }
    s_wake.notify_one();
  }
  // Every batch is full only if the decoder is a whole frame behind: help it
  while (head - s_tail.load(std::memory_order_acquire) >= kBatchCount) {
    std::lock_guard consumer(s_consumer);
    decode_next();
  }
  s_lastRecord = 0;
}

void sync() {
  flush();
  publish();
  // Even with nothing queued: the caller is about to use what the frame worker may still own. And first, so that this
  // thread's timers are served meanwhile (it never waits for that under s_consumer, where nothing would serve them).
  wait_for_frame_worker_sealed();
  while (!idle()) {
    // The batch being decoded is usually done in well under a millisecond
    uint32_t spins = 0;
    while (!s_consumer.try_lock()) {
      if (++spins < kSpins) {
        relax();
        if (idle()) return;
      } else {
        s_consumer.lock();
        break;
      }
    }
    std::lock_guard consumer(s_consumer, std::adopt_lock);
    decode_next();
  }
}

void set_enabled(bool enabled) noexcept {
  if (enabled == g_on) return;
  if (enabled) {
    drain();
    mirror_vtx_layout();
    s_stop.store(false, std::memory_order_release);
    s_running.store(true, std::memory_order_release);
    std::thread(thread_main).detach();
    g_on = true;
    Log.info("GX commands are decoded on their own thread");
    return;
  }
  sync();
  end_thread(s_stop);
  Log.info("GX commands are decoded on the game's thread");
}

void abandon() noexcept {
  if (g_on) end_thread(s_abandon);
}

} // namespace async
} // namespace aurora::gx::fifo
