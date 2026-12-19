#ifndef AURORA_GFX_H
#define AURORA_GFX_H

#ifdef __cplusplus
#include <cstddef>
#include <cstdint>

extern "C" {
#else
#include "stddef.h"
#include "stdint.h"
#endif

#ifndef NDEBUG
#define AURORA_GFX_DEBUG_GROUPS
#endif

void aurora_push_debug_group(const char* label);
void aurora_pop_debug_group();

typedef struct {
  uint32_t queuedPipelines;
  uint32_t createdPipelines;
  uint32_t drawCallCount;
  uint32_t mergedDrawCallCount;
  uint32_t lastVertSize;
  uint32_t lastUniformSize;
  uint32_t lastIndexSize;
  uint32_t lastStorageSize;
  uint32_t lastTextureUploadSize;
  uint32_t presentedFrameCount;
  uint32_t interpolatedFrameCount;
} AuroraStats;

typedef struct {
  uint64_t totalPresentCount;
  uint32_t sampleCount;
  double framesPerSecond;
  double averageFrameTimeMs;
  double p95FrameTimeMs;
  double jitterMs;
  // framesPerSecond with duplicated presentation slots scaled out, so this is the rate of frames
  // that carried new motion. Equal to framesPerSecond when every slot replayed real interpolation.
  double effectiveFramesPerSecond;
} AuroraPresentTiming;

const AuroraStats* aurora_get_stats();
void aurora_get_present_timing(AuroraPresentTiming* timing);

// Interpolation health: the per-frame fields describe the last sealed frame, the counters
// accumulate since it was configured. This answers "output FPS dropped but the game held 60".
typedef struct {
  uint32_t targetFps;          // configured target, 0 when interpolation is off
  uint32_t targetSamples;      // slots the pacing controller currently aims for
  uint32_t activeSamples;      // slots latched for the latest sealed frame
  uint32_t candidates;         // perspective draws in the latest sealed frame
  uint32_t matchable;          // candidates whose identity also existed last frame
  uint32_t matches;            // draws matched to the previous frame
  uint32_t eligible;           // latest frame inserted interpolated slots
  uint32_t replaySafe;         // latest frame could replay its command stream
  uint64_t framesSealed;
  uint64_t framesLowMatch;
  uint64_t framesReplayUnsafe;
  uint64_t slotReductions;
  uint64_t lateSealDrops;
} AuroraFrameInterpolationDiagnostics;

void aurora_get_frame_interpolation_diagnostics(AuroraFrameInterpolationDiagnostics* diagnostics);

// Generates transform-interpolated perspective frames between consecutive 60 Hz logical frames.
// Supported targets are 0 (off), 120, 180 and 240. Guest simulation and VI timing are unchanged.
void aurora_set_frame_interpolation_fps(uint32_t targetFps);
// V-Sync on (Fifo) or off (Immediate, else Mailbox); off by default.
void aurora_set_vsync(bool enabled);
bool aurora_get_vsync();
uint32_t aurora_get_frame_interpolation_fps();

// Newly encountered GX pipelines compile on the bounded worker queue. Draws whose pipeline is not
// ready are skipped rather than stalling submission, and pick it up once compilation finishes.
void aurora_set_skip_unready_pipelines(bool enabled);
bool aurora_get_skip_unready_pipelines();
uint32_t aurora_get_queued_pipeline_count();
// True from the startup prewarm of cached pipelines until they are all built and the Vulkan pipeline cache is saved;
// that save can hold the device for a few hundred ms, so a startup cover should stay up until this is false.
bool aurora_pipeline_prewarm_pending();
// How many compiled pipelines stay in memory: 0 automatic (fewer on a PC with less than 14 GB of RAM), 1 all, 2 fewer (those
// this PC has drawn with; the others come from the disk cache when a scene needs them). Set it before aurora_initialize.
void aurora_set_pipeline_memory(int mode);
// Whether fewer are kept, as decided at the start.
bool aurora_few_pipelines();

// Ubershaders (lib/gx/ubershader.hpp). HYBRID: a draw whose GX pipeline is still compiling is drawn by one generic
// shader instead of waiting or being skipped; OFF: aurora_set_skip_unready_pipelines decides; EXCLUSIVE: everything
// the ubershader covers is drawn with it (a test mode). Set it before aurora_initialize: startup compiles the
// ubershader's pipelines only when it is not OFF. AURORA_UBERSHADERS=off|hybrid|exclusive in the environment wins.
typedef enum {
  AURORA_UBERSHADERS_OFF = 0,
  AURORA_UBERSHADERS_HYBRID = 1,
  AURORA_UBERSHADERS_EXCLUSIVE = 2,
} AuroraUbershaderMode;
void aurora_set_ubershader_mode(AuroraUbershaderMode mode);
AuroraUbershaderMode aurora_get_ubershader_mode();
// True once the graphics driver failed to build an ubershader pipeline: they are off for the session, whatever
// aurora_set_ubershader_mode asks.
bool aurora_ubershaders_unavailable();
// Draws recorded with the ubershader since start.
uint64_t aurora_get_ubershader_draw_count();

// Memory now, for the log: the GPU in use (dedicated: its own memory; shared: system memory it uses) and the system's,
// in bytes, 0 where the platform or driver does not say. Windows: DXGI's budget for this process and its use;
// Linux / Steam Deck: amdgpu's counters, the limit being the size; elsewhere RAM only.
typedef struct {
  uint64_t gpuDedicatedUsed;
  uint64_t gpuDedicatedLimit;
  uint64_t gpuSharedUsed;
  uint64_t gpuSharedLimit;
  uint64_t ramTotal;
  uint64_t ramAvailable;
  uint64_t processMemory;  // this process's resident memory (Windows: its working set)
} AuroraMemoryReport;
void aurora_get_memory_report(AuroraMemoryReport* report);

// Controls whether display copies bypass the Wii's vertical copy filter.
void aurora_set_disable_copy_filter(bool disabled);
bool aurora_get_disable_copy_filter();

// How the next GXCopyTex (that one only) is made, for a copy the embedder recognizes, such as a game's bloom: as
// usual (scaled with the internal resolution), at the game's own size, or scaled and then box-blurred by the
// resolution scale. Dolphin's "Native Resolution Bloom" and "Bloom Blurred" graphics mods do the same. BLACK: the copy
// is made (its EFB clear included), but the texture the game samples is opaque black (a glow switched off).
typedef enum {
  AURORA_COPY_AS_USUAL = 0,
  AURORA_COPY_NATIVE_SIZE = 1,
  AURORA_COPY_BLURRED = 2,
  AURORA_COPY_BLACK = 3,
} AuroraCopyStyle;
void aurora_set_next_copy_style(AuroraCopyStyle style);

// Decodes GX commands on a thread of their own, as the console's GPU read them beside the CPU (off by default; from the
// thread that makes the GX calls). For processors whose single cores are slow. What a command points to (textures,
// vertex arrays, indexed matrices) is then read later, so it may only change after GXDrawDone, a draw sync token
// (aurora_gx_store_when_reached) or aurora_gx_finish.
void aurora_set_gx_thread(bool enabled);
bool aurora_gx_thread_on();
// Waits until every GX command made so far is decoded. Cheap with nothing queued.
void aurora_gx_finish();
// Stores `value` when the decoder gets here in the commands: a draw sync token. At once without the thread.
void aurora_gx_store_when_reached(uint16_t* address, uint16_t value);

// Guest-RAM write tracking. `generation` changes whenever guest RAM covering a host range was
// written (or returns AURORA_GUEST_WRITE_UNTRACKED); `notify` reports writes aurora made itself.
#define AURORA_GUEST_WRITE_UNTRACKED UINT64_MAX
typedef uint64_t (*AuroraGuestWriteGenerationCallback)(const void* hostPtr, size_t size);
typedef void (*AuroraGuestWriteNotifyCallback)(const void* hostPtr, size_t size);
void aurora_set_guest_write_hooks(AuroraGuestWriteGenerationCallback generation,
                                  AuroraGuestWriteNotifyCallback notify);

#ifdef __cplusplus
}
#endif

#endif
