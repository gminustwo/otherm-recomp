#pragma once

#include "common.hpp"

#include <memory>

// Other M: HD movie replacement (AuroraUploadMoviePicture / AuroraSetMoviePicture). The runtime's decoder thread copies
// each decoded YUV picture of an upscaled copy of the playing movie into a mapped staging buffer (no GPU lock, no work
// on the game's thread); a draw that samples the game's own movie frame (a 640x480 RGBA8 texture) samples the copy
// instead: the frame's command buffer copies the picture into textures and converts it to RGBA at the start of the
// pass that draws it. A staging buffer is written again only once its map completes, after the GPU has used it.
//
// While a movie plays the game runs at 30 FPS. A copy with more frames than the movie (59.94 FPS) gives each game
// frame two pictures: the frame is presented twice, one display period apart, first with the in-between picture
// (a replay of the sealed frame, aurora.cpp encode_sealed_frame) and then with its own.
namespace aurora::gfx::movie_frame {
struct Lease;  // one uploaded picture, held while anything may still convert it

struct Conv {
  TextureHandle target;           // what the movie draw samples
  std::shared_ptr<Lease> native;  // the picture for the game frame itself
  std::shared_ptr<Lease> between; // the picture presented a display period before it, or null
};

void initialize();
void shutdown();
// The texture to bind in place of the guest texture at `data` (GX format `format`), or null when there is none:
// no movie replacement is up, `data` is not the movie's frame, or no picture has arrived yet. Render thread only;
// takes the pictures handed over since the last call and queues their conversion on the current render pass.
TextureHandle replacement_for(const void* data, u32 format) noexcept;
// Encodes a queued conversion (frame worker): the in-between picture on a replayed slot (when there is one), else the
// native one, copied from its staging buffer the first time a frame uses it.
void run(const wgpu::CommandEncoder& cmd, const Conv& conv, bool replaySlot);
// The sealed frame's command buffers are all submitted: staging buffers copied from in them can be mapped again.
void frame_submitted() noexcept;
} // namespace aurora::gfx::movie_frame
