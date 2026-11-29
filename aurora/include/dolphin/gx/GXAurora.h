#ifndef DOLPHIN_GXAURORA_H
#define DOLPHIN_GXAURORA_H

#include <dolphin/types.h>

#if __cplusplus
extern "C" {
#endif

//
// Subcommands for GX_LOAD_AURORA.
//

/**
 * Sets the actual render viewport in native framebuffer coordinates.
 * Must be followed by six f32 values: left, top, width, height, nearz, farz.
 */
#define GX_LOAD_AURORA_VIEWPORT_RENDER 0x0001

/**
 * Sets the actual render scissor in native framebuffer coordinates.
 * Must be followed by four u32 values: left, top, width, height.
 */
#define GX_LOAD_AURORA_SCISSOR_RENDER 0x0002

/**
 * Aurora equivalent of CP_REG_ARRAYBASE_ID: sets the base address and size of a vertex array.
 * This command must be followed by a 64-bit memory address, 32-bit size, and 1-byte little-endian flag.
 * The index of the vertex array is given by the lowest 4 bits of the command ID,
 * e.g. writing GX_LOAD_AURORA_ARRAYBASE + 5 will set the vertex array for the sixth vertex attribute.
 * To set strides, use the normal CP_REG_ARRAYSTRIDE_ID register.
 */
#define GX_LOAD_AURORA_ARRAYBASE 0x0010

/**
 * Pushes a debug group to the backend graphics API. These may show in debugging tools such as RenderDoc.
 * Must be followed by a u16 string length and that many UTF-8 characters (no null terminator required).
 * It is considered an error to have unpopped debug groups at the end of the frame. They will be automatically cleared.
 */
#define GX_LOAD_AURORA_DEBUG_GROUP_PUSH 0x0020

/**
 * Pops a previously pushed debug group.
 * Followed by nothing.
 */
#define GX_LOAD_AURORA_DEBUG_GROUP_POP 0x0021

/**
 * Sends a debug marker to the backend graphics API.
 * Must be followed by a u16 string length and that many UTF-8 characters (no null terminator required).
 */
#define GX_LOAD_AURORA_DEBUG_MARKER_INSERT 0x0022

#define GX_LOAD_AURORA_TEXOBJ 0x0030

#define GX_LOAD_AURORA_TLUT 0x0031

#define GX_LOAD_AURORA_DESTROY_TEXOBJ 0x0032

#define GX_LOAD_AURORA_DESTROY_TLUT 0x0033

#define GX_LOAD_AURORA_DESTROY_COPY_TEX 0x0034

#define GX_LOAD_AURORA_INVALIDATE_TEX_ALL 0x0035


/*
 * Debug marker stuff
 */

/**
 * Pushes a debug group to the backend graphics API. These may show in debugging tools such as RenderDoc.
 * It is considered an error to have unpopped debug groups at the end of the frame. They will be automatically cleared.
 */
void GXPushDebugGroup(const char* label);

/**
 * Pop a debug group previously pushed via GXPushDebugGroup().
 */
void GXPopDebugGroup();

/**
 * Sends a debug marker to the backend graphics API. These may show in debugging tools such as RenderDoc.
 */
void GXInsertDebugMarker(const char* label);

typedef enum _AuroraViewportPolicy {
  AURORA_VIEWPORT_FIT = 0,     // Preserve logical aspect in the content framebuffer
  AURORA_VIEWPORT_STRETCH = 1, // Match content framebuffer aspect to the native surface
  AURORA_VIEWPORT_NATIVE = 2,  // Use active framebuffer pixels directly
  AURORA_VIEWPORT_16_9 = 3,    // Fixed 16:9 content with bars on other surfaces
} AuroraViewportPolicy;

/**
 * Configures content framebuffer sizing and how GXSetViewport/GXSetScissor parameters are applied to rendering.
 * When AURORA_VIEWPORT_NATIVE is used, GXSetTexCopySrc/GXSetTexCopyDst will use native framebuffer resolution.
 */
void AuroraSetViewportPolicy(AuroraViewportPolicy policy);
// AURORA_VIEWPORT_16_9 with another fixed content aspect (2.39:1 for a cinematic picture).
void AuroraSetViewportFixedAspect(float aspect);
// Widen cameras (perspective, and screen-sized orthographic) set up for 16:9 to this aspect
// (0 = off), for a screen the picture fills that is wider than 16:9.
void AuroraSetWidePerspectiveAspect(float aspect);
// Other M: the game draws the wider 3D view itself (its camera's aspect is the screen's), so the frame is already
// right in the game's own screen coordinates: AuroraSetWidePerspectiveAspect then only narrows the projections still
// set up for 16:9 (the HUD's layouts) back to their shape, and leaves texture copies and 4:3 effect cameras alone
// (a game whose view is widened only on the GPU has to move those to follow the wider view).
void AuroraSetWideGameNative(bool enabled);
// Other M: a movie is up. A full-screen picture still keeps its 16:9 shape, but the bars beside it are black instead
// of taking its edge columns (which suit a still screen like the wrist-strap one, not a film).
void AuroraSetFullScreenMovie(bool playing);
// Other M: HD movie replacement (aurora/lib/gfx/movie_frame.hpp). A decoded picture of an upscaled copy of the playing
// movie (planar Y'CbCr, 8 bits per sample, or 9-16 stored in 16-bit words) takes the place of the guest texture at
// guestTexture (the game's own movie frame, as a host pointer) in the draws that sample it.
typedef struct AuroraMoviePicture {
  u32 width, height;                 // luma, in samples
  u32 chromaShiftX, chromaShiftY;    // 1, 1 for 4:2:0
  u32 bitsPerSample;                 // 8, or 10 / 12 (16-bit words)
  const void* planes[3];             // Y, Cb, Cr
  long long strides[3];              // bytes per row
  u32 matrix;                        // 0 BT.601, 1 BT.709, 2 BT.2020 non-constant
  bool fullRange;
} AuroraMoviePicture;
typedef struct AuroraMovieSource AuroraMovieSource;
// Any thread (the decoder's): copies the picture into a staging buffer aurora keeps for it, so the planes can be freed
// on return. NULL while every staging buffer is still in use (try again shortly).
AuroraMovieSource* AuroraUploadMoviePicture(const AuroraMoviePicture* picture);
void AuroraReleaseMovieSource(AuroraMovieSource* source);
// Takes over both sources (either may be NULL) for the next draw of guestTexture. `between`, when not NULL, is the
// copy's picture halfway to the previous one (a 59.94 FPS copy of a 29.97 FPS movie, whose scenes run at 30 FPS): that
// frame is then presented twice, one display period apart, first with `between`. guestTexture NULL: no replacement.
void AuroraSetMoviePicture(const void* guestTexture, AuroraMovieSource* picture, AuroraMovieSource* between);
// Called on the drawing thread each time a draw samples the replaced guest texture, before the newest picture is
// taken: the provider may call AuroraSetMoviePicture to hand over the picture for the frame being drawn.
void AuroraSetMovieProvider(void (*provider)(void* user), void* user);
// Copies that patch part of a texture (an atlas updated every frame) on or off.
void AuroraSetTexturePatches(bool enabled);
// GX decoding time, renderer-lock wait and draw count since the last call (profiling).
void AuroraTakeGxStats(uint64_t* processNanos, uint64_t* lockNanos, uint64_t* draws);
// Time spent processing GX commands since start (OTHERM_LOG_FPS only; else 0).
uint64_t AuroraGxProcessNanosTotal(void);
// Work that can stall a frame, totals since start (take deltas): [0] game textures converted and uploaded,
// [1] texture-pack replacements loaded, [2] the CPU waiting for EFB copies. Nanoseconds and event counts.
void AuroraFrameCostTotals(uint64_t nanos[3], uint64_t counts[3]);
// GXCopyTex calls and the new GPU textures they needed, since the last call (profiling).
void AuroraTakeCopyStats(uint64_t* copies, uint64_t* creates);

/**
 * Retrieves the current content framebuffer size.
 */
void AuroraGetRenderSize(u32* width, u32* height);

/** The game's visible picture within the content framebuffer: its visible EFB lines, scaled. */
void AuroraGetPictureSize(u32* width, u32* height);

/** Retrieves the current native presentation-surface size, ignoring the GX sizing policy. */
void AuroraGetSurfaceSize(u32* width, u32* height);

/**
 * Sets the actual render viewport in native framebuffer coordinates.
 * Overrides the automatically scaled values set by the logical GXSetViewport.
 */
void GXSetViewportRender(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz);

/**
 * Sets the actual render scissor in native framebuffer coordinates.
 * Overrides the automatically scaled values set by the logical GXSetScissor.
 */
void GXSetScissorRender(u32 left, u32 top, u32 wd, u32 ht);

/** Maps the logical GX viewport and scissor into a centered safe area, for fixed-aspect UI bridges. */
void GXSetViewportScissorRenderSafeArea(f32 aspect);

/** Restores the viewport and scissor from logical GX state after GXSetViewportScissorRenderSafeArea. */
void GXRestoreViewportScissorRender(void);

/** Sets the texture-copy source in active render-target coordinates, for bridges that already
 *  resolved VI/window scaling. */
void GXSetTexCopySrcRender(u16 left, u16 top, u16 wd, u16 ht);

/**
 * Create an offscreen framebuffer and switch rendering to it.
 * All subsequent GX rendering will target this framebuffer until GXRestoreFrameBuffer() is called.
 * Use GXCopyTex to resolve the offscreen content into a texture.
 */
void GXCreateFrameBuffer(u32 width, u32 height);

/**
 * Restore rendering to the main EFB framebuffer.
 * Must be called after GXCreateFrameBuffer() to resume normal rendering.
 */
void GXRestoreFrameBuffer(void);

void GXApplyBPReg(u8 reg, u32 value);

#if __cplusplus
}
#endif

#endif
