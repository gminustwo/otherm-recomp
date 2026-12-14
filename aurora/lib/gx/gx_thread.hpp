#pragma once

// The graphics thread (aurora_set_gx_thread): decoding GX commands on a thread of its own, the way the console's GPU
// read them beside the CPU. Off, every command is decoded on the calling thread as it is made, as before.
//
// One thread makes commands (the game's, "the producer"). They go into batches in the order they were made, display
// lists and direct vertices copied, textures and vertex arrays left where they are until the decoder reads them: the
// game may only change those after GXDrawDone or a draw sync token, as on the console. Whoever holds the consumer's
// lock decodes the next batch: the graphics thread, or the producer itself while it waits in sync().
//
// After sync() returns, and until the producer makes another command, nothing decodes. So code that reads or changes
// decoded state directly (g_gxState, the passes, the staging buffers) is safe after a sync() (fifo::drain() is one),
// and a change that has to happen between two commands goes through apply().

#include <dolphin/gx/GXEnum.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace aurora::gx::fifo::async {

extern bool g_on;  // written by the producer, with nothing queued
inline bool on() noexcept { return g_on; }

// Producer only. Turning it off finishes what is queued and ends the thread.
void set_enabled(bool enabled) noexcept;

// Queues what the GX calls have written to the FIFO buffer so far.
void flush();
// Register commands from outside the FIFO buffer (big endian), after everything made before them.
void append_stream(const uint8_t* data, uint32_t size);
// A display list. cpWrites: it may write the vertex layout (CP registers), so the producer's copy has to follow.
void submit_list(const uint8_t* data, uint32_t size, bool bigEndian, bool cpWrites);
void submit_raw_draw(GXPrimitive prim, GXVtxFmt fmt, const uint8_t* vertices, uint16_t vtxCount, uint32_t vertexBytes);
using CallFn = void (*)(const void* args);
void submit_call(CallFn fn, const void* args, uint32_t size);

// Hands the batch being filled over now, for something the producer is about to wait for.
void publish();
// Returns when every command made so far has been decoded.
void sync();
// Whether any command made so far may not be decoded yet.
bool pending() noexcept;
// For the end of the program: drops what is queued and ends the thread.
void abandon() noexcept;
// Whether the calling thread is the graphics thread.
bool on_worker() noexcept;

// Changes decoded state: at once without the graphics thread, else on it, after the commands made before this one.
template <class F>
void apply(const F& change) {
  if (!on()) {
    change();
    return;
  }
  static_assert(std::is_trivially_copyable_v<F>, "captured by value, without owners");
  static_assert(alignof(F) <= 8);
  submit_call([](const void* args) { (*static_cast<const F*>(args))(); }, &change, sizeof(F));
}

} // namespace aurora::gx::fifo::async

namespace aurora::gx::fifo {

// Decodes what the GX calls have written so far: at once, or on the graphics thread.
void submit();

// The producer's copy of the decoded vertex layout, which GXSetVtxDesc and GXSetVtxAttrFmt compare with. With the
// graphics thread on, g_gxState's own may still be behind.
GXAttrType decoded_vtx_desc(uint32_t attr) noexcept;
bool decoded_vtx_attr_fmt_is(uint32_t fmt, uint32_t attr, GXCompCnt cnt, GXCompType type, uint8_t frac) noexcept;
// Keeps it up to date (command_processor.cpp)
void mirror_vtx_layout() noexcept;  // from g_gxState, with nothing queued
void mirror_cp_write(uint8_t reg, uint32_t value) noexcept;
void mirror_list(const uint8_t* data, uint32_t size, bool bigEndian) noexcept;

} // namespace aurora::gx::fifo
