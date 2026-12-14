#include "movie_frame.hpp"

#include "../internal.hpp"
#include "../gx/gx_thread.hpp"
#include "../webgpu/gpu.hpp"
#include "texture.hpp"

#include <dolphin/gx/GXAurora.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace aurora::gfx::movie_frame {
static Module Log("aurora::gfx::movie_frame");

using webgpu::g_device;
using webgpu::g_queue;

// Planar YUV (any 2x2 or 1x1 chroma subsampling) to RGBA, scaled to the output size. Each output pixel averages
// TAPS x TAPS bilinear samples spread over its footprint in the source, so a 4K film shown at 720p is filtered
// instead of skipping texels. Samples are read as integers (R8Uint / R16Uint planes): one path for 8 and 10 bits.
static constexpr std::string_view Shader = R"(
struct VertexOutput {
    @builtin(position) pos: vec4f,
};

var<private> positions: array<vec2f, 3> = array(
    vec2f(-1.0, 1.0),
    vec2f(-1.0, -3.0),
    vec2f(3.0, 1.0),
);

@vertex fn vs_main(@builtin(vertex_index) vi: u32) -> VertexOutput {
    var out: VertexOutput;
    out.pos = vec4f(positions[vi], 0.0, 1.0);
    return out;
}

struct Params {
    rows: array<vec4f, 3>,  // R, G, B = dot(rows[i].xyz, (Y, Cb, Cr)) with Cb, Cr centered on 0
    range: vec4f,           // Y offset, Y scale, C offset, C scale (on samples / max value)
    sizes: vec4f,           // luma width, height; chroma width, height (texels)
    step: vec4f,            // luma texels per output pixel (x, y), taps per axis, 1 / max sample value
};

@group(0) @binding(0) var lumaTex: texture_2d<u32>;
@group(0) @binding(1) var cbTex: texture_2d<u32>;
@group(0) @binding(2) var crTex: texture_2d<u32>;
@group(0) @binding(3) var<uniform> p: Params;

fn texel(t: texture_2d<u32>, at: vec2i, size: vec2i) -> f32 {
    return f32(textureLoad(t, clamp(at, vec2i(0), size - vec2i(1)), 0).r);
}

// pos in texel units (texel i covers [i, i + 1)).
fn bilinear(t: texture_2d<u32>, pos: vec2f, size: vec2i) -> f32 {
    let q = pos - vec2f(0.5);
    let base = floor(q);
    let f = q - base;
    let i = vec2i(base);
    let a = texel(t, i, size);
    let b = texel(t, i + vec2i(1, 0), size);
    let c = texel(t, i + vec2i(0, 1), size);
    let d = texel(t, i + vec2i(1, 1), size);
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let lumaSize = vec2i(p.sizes.xy);
    let chromaSize = vec2i(p.sizes.zw);
    let chromaPerLuma = p.sizes.zw / p.sizes.xy;
    let taps = i32(p.step.z);
    let corner = floor(in.pos.xy);
    var sum = vec3f(0.0);
    for (var j = 0; j < taps; j++) {
        for (var i = 0; i < taps; i++) {
            let at = (corner + (vec2f(f32(i), f32(j)) + vec2f(0.5)) / f32(taps)) * p.step.xy;
            let y = (bilinear(lumaTex, at, lumaSize) * p.step.w - p.range.x) * p.range.y;
            let cb = (bilinear(cbTex, at * chromaPerLuma, chromaSize) * p.step.w - p.range.z) * p.range.w;
            let cr = (bilinear(crTex, at * chromaPerLuma, chromaSize) * p.step.w - p.range.z) * p.range.w;
            let ycc = vec3f(y, cb, cr);
            sum += vec3f(dot(p.rows[0].xyz, ycc), dot(p.rows[1].xyz, ycc), dot(p.rows[2].xyz, ycc));
        }
    }
    return vec4f(clamp(sum / f32(taps * taps), vec3f(0.0), vec3f(1.0)), 1.0);
}
)"sv;

struct Params {
  float rows[3][4];
  float range[4];
  float sizes[4];
  float step[4];
};
static_assert(sizeof(Params) == 96);

struct Plane {
  wgpu::Texture texture;
  wgpu::TextureView view;
  uint32_t width = 0, height = 0;
  wgpu::TextureFormat format = wgpu::TextureFormat::Undefined;
};

// A staging buffer and the textures its picture is copied into. Its life: Writing (the decoder thread fills the mapped
// buffer) -> Filled (unmapped, handed over) -> Copied (a frame's command buffer copies it into the planes) -> Mapping
// (MapAsync once that frame is submitted) -> Free (mapped again: the GPU is done with it). A Filled picture dropped
// before any frame copied it goes straight to Mapping.
enum class State : int { Writing, Filled, Copied, Mapping, Free, Broken };
struct Source {
  wgpu::Buffer staging;
  uint64_t stagingSize = 0;
  uint8_t* mapped = nullptr;  // while Writing / Free
  std::atomic<State> state{State::Writing};
  std::atomic<bool> leased{false};
  // The picture in it.
  uint32_t width = 0, height = 0, chromaWidth = 0, chromaHeight = 0, bits = 8, matrix = 1;
  bool fullRange = false;
  uint64_t offset[3] = {};
  uint32_t pitch[3] = {};
  std::array<Plane, 3> planes;
  wgpu::Buffer params;
  wgpu::BindGroup bindGroup;
  bool copied = false;  // frame worker: this fill's copy into the planes is encoded
};

struct Lease {
  std::shared_ptr<Source> source;
  ~Lease();
};
} // namespace aurora::gfx::movie_frame

struct AuroraMovieSource {
  std::shared_ptr<aurora::gfx::movie_frame::Lease> lease;
};

namespace aurora::gfx::movie_frame {

// Between the runtime's threads and the render thread.
static std::mutex g_mutex;
static const void* g_texture = nullptr;          // the guest texture the pictures replace (host pointer)
static std::shared_ptr<Lease> g_pending;         // newest picture not taken yet
static std::shared_ptr<Lease> g_pendingBetween;  // the one to present a display period before it, if any
static bool g_dropCurrent = false;               // the movie changed: the converted picture is stale
static std::atomic<const void*> g_active{nullptr};
static std::atomic<void (*)(void*)> g_provider{nullptr};  // AuroraSetMovieProvider
static std::atomic<void*> g_providerUser{nullptr};

// Staging buffers (any thread, under g_poolMutex).
static std::mutex g_poolMutex;
static std::vector<std::shared_ptr<Source>> g_pool;
constexpr size_t kMaxSources = 32;  // 6 decoded ahead, 2 a frame on screen and in flight, the rest mapping again

// Render thread.
static wgpu::RenderPipeline g_pipeline;
static wgpu::BindGroupLayout g_layout;
static TextureHandle g_target;  // written inside each frame's command buffers, before the passes that sample it
static Conv g_conv;             // the pictures of the frame being recorded
static uint32_t g_convFrame = UINT32_MAX;
static uint64_t g_logKey = 0;

// Frame worker (and the producer's synchronous EFB-readback split, which also encodes passes).
static std::mutex g_copiedMutex;
static std::vector<std::shared_ptr<Source>> g_copiedThisFrame;

static void map_again(const std::shared_ptr<Source>& source) {
  source->state.store(State::Mapping, std::memory_order_release);
  source->staging.MapAsync(wgpu::MapMode::Write, 0, source->stagingSize, wgpu::CallbackMode::AllowSpontaneous,
                           [source](wgpu::MapAsyncStatus status, wgpu::StringView) {
                             if (status != wgpu::MapAsyncStatus::Success) {
                               source->state.store(State::Broken, std::memory_order_release);
                               return;
                             }
                             source->mapped = static_cast<uint8_t*>(source->staging.GetMappedRange(0, source->stagingSize));
                             source->state.store(source->mapped ? State::Free : State::Broken, std::memory_order_release);
                           });
}

Lease::~Lease() {
  if (!source) return;
  source->leased.store(false, std::memory_order_release);
  // Handed over but never copied by a frame: nothing on the GPU uses it, so it can be mapped again right away.
  State filled = State::Filled;
  if (source->state.compare_exchange_strong(filled, State::Mapping, std::memory_order_acq_rel)) map_again(source);
}

void initialize() {
  wgpu::ShaderSourceWGSL wgsl{};
  wgsl.code = Shader.data();
  const wgpu::ShaderModuleDescriptor moduleDescriptor{.nextInChain = &wgsl, .label = "Movie frame conversion"};
  const auto module = g_device.CreateShaderModule(&moduleDescriptor);

  std::array<wgpu::BindGroupLayoutEntry, 4> entries{};
  for (uint32_t i = 0; i < 3; ++i) {
    entries[i] = wgpu::BindGroupLayoutEntry{
        .binding = i,
        .visibility = wgpu::ShaderStage::Fragment,
        .texture = wgpu::TextureBindingLayout{.sampleType = wgpu::TextureSampleType::Uint,
                                              .viewDimension = wgpu::TextureViewDimension::e2D},
    };
  }
  entries[3] = wgpu::BindGroupLayoutEntry{
      .binding = 3,
      .visibility = wgpu::ShaderStage::Fragment,
      .buffer = wgpu::BufferBindingLayout{.type = wgpu::BufferBindingType::Uniform, .minBindingSize = sizeof(Params)},
  };
  const wgpu::BindGroupLayoutDescriptor layoutDescriptor{
      .label = "Movie frame conversion bind group layout", .entryCount = entries.size(), .entries = entries.data()};
  g_layout = g_device.CreateBindGroupLayout(&layoutDescriptor);
  const wgpu::PipelineLayoutDescriptor pipelineLayoutDescriptor{.bindGroupLayoutCount = 1,
                                                                .bindGroupLayouts = &g_layout};
  const auto pipelineLayout = g_device.CreatePipelineLayout(&pipelineLayoutDescriptor);
  const wgpu::ColorTargetState target{.format = wgpu::TextureFormat::RGBA8Unorm};
  const wgpu::FragmentState fragment{.module = module, .entryPoint = "fs_main", .targetCount = 1, .targets = &target};
  const wgpu::RenderPipelineDescriptor pipelineDescriptor{
      .label = "Movie frame conversion",
      .layout = pipelineLayout,
      .vertex = wgpu::VertexState{.module = module, .entryPoint = "vs_main"},
      .primitive = wgpu::PrimitiveState{.topology = wgpu::PrimitiveTopology::TriangleList},
      .fragment = &fragment,
  };
  g_pipeline = g_device.CreateRenderPipeline(&pipelineDescriptor);
}

void shutdown() {
  {
    std::lock_guard lock(g_mutex);
    g_pending.reset();
    g_pendingBetween.reset();
    g_texture = nullptr;
  }
  g_active.store(nullptr);
  g_conv = {};
  g_target.reset();
  {
    std::lock_guard lock(g_copiedMutex);
    g_copiedThisFrame.clear();
  }
  {
    std::lock_guard lock(g_poolMutex);
    g_pool.clear();
  }
  g_pipeline = {};
  g_layout = {};
}

static void ensure_plane(Plane& plane, uint32_t width, uint32_t height, wgpu::TextureFormat format, const char* label) {
  if (plane.texture && plane.width == width && plane.height == height && plane.format == format) return;
  const wgpu::TextureDescriptor descriptor{
      .label = label,
      .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
      .size = {width, height, 1},
      .format = format,
  };
  plane.texture = g_device.CreateTexture(&descriptor);
  plane.view = plane.texture.CreateView();
  plane.width = width;
  plane.height = height;
  plane.format = format;
}

static TextureHandle make_target(uint32_t width, uint32_t height) {
  const wgpu::TextureDescriptor descriptor{
      .label = "Movie frame",
      .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::RenderAttachment,
      .size = {width, height, 1},
      .format = wgpu::TextureFormat::RGBA8Unorm,
  };
  auto texture = g_device.CreateTexture(&descriptor);
  auto view = texture.CreateView();
  auto ref = std::make_shared<TextureRef>(texture, view, view, wgpu::Extent3D{width, height, 1},
                                          wgpu::TextureFormat::RGBA8Unorm, 1, GX_TF_RGBA8);
  ref->isReplacement = true;  // linear minification, no LOD bias from the game's 640x480 texture object
  return ref;
}

// R'G'B' from Y'CbCr (Cb, Cr centered on 0): BT.601, BT.709, BT.2020 non-constant luminance.
static void matrix_rows(uint32_t matrix, float rows[3][4]) {
  float kr = 0.299f, kb = 0.114f;
  if (matrix == 1) kr = 0.2126f, kb = 0.0722f;
  else if (matrix == 2) kr = 0.2627f, kb = 0.0593f;
  const float kg = 1.f - kr - kb;
  const float r[3][4] = {
      {1.f, 0.f, 2.f * (1.f - kr), 0.f},
      {1.f, -2.f * (1.f - kb) * kb / kg, -2.f * (1.f - kr) * kr / kg, 0.f},
      {1.f, 2.f * (1.f - kb), 0.f, 0.f},
  };
  std::copy(&r[0][0], &r[0][0] + 12, &rows[0][0]);
}

// The film fills the game's 16:9 picture: converting at more than the framebuffer's height (in the film's shape)
// would only be thrown away by the sampler.
static wgpu::Extent3D output_size(const Source& s) {
  const auto& fb = webgpu::g_frameBuffer.size;
  uint32_t height = s.height;
  if (fb.height > 0 && fb.height < height) height = fb.height;
  const uint32_t width = std::max<uint32_t>(
      1, static_cast<uint32_t>(std::lround(static_cast<double>(s.width) * height / std::max<uint32_t>(s.height, 1))));
  return {std::min(width, s.width), std::max<uint32_t>(height, 1), 1};
}

// A staging buffer of at least `size` bytes to write into, or null when every one is still in use.
static std::shared_ptr<Source> acquire(uint64_t size) {
  std::lock_guard lock(g_poolMutex);
  for (auto& source : g_pool) {
    if (source->state.load(std::memory_order_acquire) == State::Free && !source->leased.load() &&
        source->stagingSize >= size) {
      source->state.store(State::Writing, std::memory_order_release);
      source->leased.store(true);
      return source;
    }
  }
  // Out of room: drop a free one of another size (or a broken one) first.
  if (g_pool.size() >= kMaxSources) {
    const auto it = std::find_if(g_pool.begin(), g_pool.end(), [](const auto& source) {
      const State state = source->state.load(std::memory_order_acquire);
      return (state == State::Free || state == State::Broken) && !source->leased.load() && source.use_count() == 1;
    });
    if (it == g_pool.end()) return {};
    g_pool.erase(it);
  }
  auto source = std::make_shared<Source>();
  const wgpu::BufferDescriptor descriptor{
      .label = "Movie picture staging",
      .usage = wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc,
      .size = size,
      .mappedAtCreation = true,
  };
  source->staging = g_device.CreateBuffer(&descriptor);
  source->stagingSize = size;
  source->mapped = static_cast<uint8_t*>(source->staging.GetMappedRange(0, size));
  if (source->mapped == nullptr) return {};
  source->state.store(State::Writing, std::memory_order_release);
  source->leased.store(true);
  const wgpu::BufferDescriptor paramsDescriptor{
      .label = "Movie frame conversion params",
      .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst,
      .size = sizeof(Params),
  };
  source->params = g_device.CreateBuffer(&paramsDescriptor);
  g_pool.push_back(source);
  return source;
}

static void write_params(const Source& s, const wgpu::Extent3D& out) {
  const float stepX = static_cast<float>(s.width) / out.width;
  const float stepY = static_cast<float>(s.height) / out.height;
  const float taps = std::clamp(std::ceil(std::max(stepX, stepY) - 0.01f), 1.f, 4.f);
  Params params{};
  matrix_rows(s.matrix, params.rows);
  const float maxValue = static_cast<float>((1u << s.bits) - 1u);
  const float unit = static_cast<float>(1u << (s.bits - 8)) / maxValue;  // one 8-bit step, normalized
  if (s.fullRange) {
    params.range[0] = 0.f, params.range[1] = 1.f;
    params.range[2] = 128.f * unit, params.range[3] = 1.f;
  } else {
    params.range[0] = 16.f * unit, params.range[1] = 1.f / (219.f * unit);
    params.range[2] = 128.f * unit, params.range[3] = 1.f / (224.f * unit);
  }
  params.sizes[0] = static_cast<float>(s.width), params.sizes[1] = static_cast<float>(s.height);
  params.sizes[2] = static_cast<float>(s.chromaWidth), params.sizes[3] = static_cast<float>(s.chromaHeight);
  params.step[0] = stepX, params.step[1] = stepY, params.step[2] = taps, params.step[3] = 1.f / maxValue;
  g_queue.WriteBuffer(s.params, 0, &params, sizeof(params));

  const uint64_t key = (static_cast<uint64_t>(s.width) << 40) ^ (static_cast<uint64_t>(s.height) << 24) ^
                       (static_cast<uint64_t>(out.width) << 8) ^ (s.bits << 4) ^ (s.matrix << 1) ^
                       (s.fullRange ? 1u : 0u) ^ (static_cast<uint64_t>(out.height) << 52);
  if (key != g_logKey) {
    g_logKey = key;
    static const char* const kMatrices[] = {"BT.601", "BT.709", "BT.2020"};
    Log.info("[movie] HD pictures {}x{}, {}-bit, {} {} range, converted to {}x{} RGBA ({} x {} samples per pixel)",
             s.width, s.height, s.bits, kMatrices[std::min<uint32_t>(s.matrix, 2)], s.fullRange ? "full" : "limited",
             out.width, out.height, taps, taps);
  }
}

TextureHandle replacement_for(const void* data, u32 format) noexcept {
  const void* active = g_active.load(std::memory_order_acquire);
  if (active == nullptr || data != active || format != GX_TF_RGBA8) return {};
  // The runtime picks the picture for the movie frame the game is drawing now (it may call AuroraSetMoviePicture).
  if (const auto provider = g_provider.load(std::memory_order_acquire)) {
    provider(g_providerUser.load(std::memory_order_acquire));
    if (g_active.load(std::memory_order_acquire) != data) return {};
  }
  std::shared_ptr<Lease> native, between;
  {
    std::lock_guard lock(g_mutex);
    native = std::move(g_pending);
    between = std::move(g_pendingBetween);
    if (g_dropCurrent) {
      g_dropCurrent = false;
      g_conv = {};
    }
  }
  const uint32_t frame = current_frame();
  if (native) {
    const auto out = output_size(*native->source);
    if (!g_target || g_target->size.width != out.width || g_target->size.height != out.height)
      g_target = make_target(out.width, out.height);
    write_params(*native->source, out);
    if (between) write_params(*between->source, out);
    g_conv = Conv{g_target, std::move(native), std::move(between)};
  } else if (frame != g_convFrame) {
    g_conv.between.reset();  // no new picture this game frame: present it once, as it is
  }
  g_convFrame = frame;
  if (!g_conv.native) return {};
  queue_movie_conv(g_conv);
  return g_conv.target;
}

void run(const wgpu::CommandEncoder& cmd, const Conv& conv, bool replaySlot) {
  const auto& lease = replaySlot && conv.between ? conv.between : conv.native;
  if (!lease || !lease->source || !conv.target) return;
  Source& s = *lease->source;
  if (!s.bindGroup) return;
  if (!s.copied) {
    for (size_t i = 0; i < 3; ++i) {
      const wgpu::TexelCopyBufferInfo from{
          .layout = {.offset = s.offset[i], .bytesPerRow = s.pitch[i], .rowsPerImage = s.planes[i].height},
          .buffer = s.staging,
      };
      const wgpu::TexelCopyTextureInfo to{.texture = s.planes[i].texture};
      const wgpu::Extent3D size{s.planes[i].width, s.planes[i].height, 1};
      cmd.CopyBufferToTexture(&from, &to, &size);
    }
    s.copied = true;
    s.state.store(State::Copied, std::memory_order_release);
    std::lock_guard lock(g_copiedMutex);
    g_copiedThisFrame.push_back(lease->source);
  }
  const wgpu::RenderPassColorAttachment attachment{
      .view = conv.target->attachmentTextureView,
      .loadOp = wgpu::LoadOp::Clear,
      .storeOp = wgpu::StoreOp::Store,
      .clearValue = {0.0, 0.0, 0.0, 1.0},
  };
  const wgpu::RenderPassDescriptor passDescriptor{
      .label = "Movie frame conversion", .colorAttachmentCount = 1, .colorAttachments = &attachment};
  const auto pass = cmd.BeginRenderPass(&passDescriptor);
  pass.SetPipeline(g_pipeline);
  pass.SetBindGroup(0, s.bindGroup);
  pass.Draw(3);
  pass.End();
}

void frame_submitted() noexcept {
  std::vector<std::shared_ptr<Source>> copied;
  {
    std::lock_guard lock(g_copiedMutex);
    copied.swap(g_copiedThisFrame);
  }
  for (const auto& source : copied) map_again(source);
}
} // namespace aurora::gfx::movie_frame

extern "C" AuroraMovieSource* AuroraUploadMoviePicture(const AuroraMoviePicture* p) {
  using namespace aurora::gfx::movie_frame;
  if (p == nullptr || p->width == 0 || p->height == 0 || p->bitsPerSample < 8 || p->bitsPerSample > 16) return nullptr;
  const uint32_t bytes = p->bitsPerSample > 8 ? 2 : 1;
  const uint32_t chromaWidth = (p->width + (1u << p->chromaShiftX) - 1) >> p->chromaShiftX;
  const uint32_t chromaHeight = (p->height + (1u << p->chromaShiftY) - 1) >> p->chromaShiftY;
  const uint32_t widths[3] = {p->width, chromaWidth, chromaWidth};
  const uint32_t heights[3] = {p->height, chromaHeight, chromaHeight};
  uint64_t offset[3], size = 0;
  uint32_t pitch[3];
  for (int i = 0; i < 3; ++i) {
    pitch[i] = (widths[i] * bytes + 255u) & ~255u;  // CopyBufferToTexture rows are 256-byte aligned
    offset[i] = size;
    size += static_cast<uint64_t>(pitch[i]) * heights[i];
  }
  const auto source = acquire(size);
  if (!source) return nullptr;
  Source& s = *source;
  for (int i = 0; i < 3; ++i) {
    const auto* from = static_cast<const uint8_t*>(p->planes[i]);
    uint8_t* to = s.mapped + offset[i];
    for (uint32_t y = 0; y < heights[i]; ++y)
      std::memcpy(to + static_cast<uint64_t>(y) * pitch[i], from + static_cast<int64_t>(y) * p->strides[i],
                  widths[i] * bytes);
  }
  s.staging.Unmap();
  s.mapped = nullptr;
  const auto format = bytes == 2 ? wgpu::TextureFormat::R16Uint : wgpu::TextureFormat::R8Uint;
  const bool reshaped = s.planes[0].width != p->width || s.planes[0].height != p->height || s.planes[0].format != format ||
                        s.planes[1].width != chromaWidth || s.planes[1].height != chromaHeight || !s.bindGroup;
  ensure_plane(s.planes[0], p->width, p->height, format, "Movie Y");
  ensure_plane(s.planes[1], chromaWidth, chromaHeight, format, "Movie Cb");
  ensure_plane(s.planes[2], chromaWidth, chromaHeight, format, "Movie Cr");
  if (reshaped) {
    const std::array<wgpu::BindGroupEntry, 4> bindings{
        wgpu::BindGroupEntry{.binding = 0, .textureView = s.planes[0].view},
        wgpu::BindGroupEntry{.binding = 1, .textureView = s.planes[1].view},
        wgpu::BindGroupEntry{.binding = 2, .textureView = s.planes[2].view},
        wgpu::BindGroupEntry{.binding = 3, .buffer = s.params, .size = sizeof(Params)},
    };
    const wgpu::BindGroupDescriptor bindGroupDescriptor{
        .layout = g_layout, .entryCount = bindings.size(), .entries = bindings.data()};
    s.bindGroup = g_device.CreateBindGroup(&bindGroupDescriptor);
  }
  s.width = p->width, s.height = p->height, s.chromaWidth = chromaWidth, s.chromaHeight = chromaHeight;
  s.bits = p->bitsPerSample, s.matrix = p->matrix, s.fullRange = p->fullRange;
  for (int i = 0; i < 3; ++i) s.offset[i] = offset[i], s.pitch[i] = pitch[i];
  s.copied = false;
  s.state.store(State::Filled, std::memory_order_release);
  auto* handle = new AuroraMovieSource;
  handle->lease = std::make_shared<Lease>();
  handle->lease->source = source;
  return handle;
}

extern "C" void AuroraReleaseMovieSource(AuroraMovieSource* source) { delete source; }

extern "C" void AuroraSetMoviePicture(const void* guestTexture, AuroraMovieSource* picture, AuroraMovieSource* between) {
  using namespace aurora::gfx::movie_frame;
  std::shared_ptr<Lease> native = picture ? std::move(picture->lease) : nullptr;
  std::shared_ptr<Lease> before = between ? std::move(between->lease) : nullptr;
  delete picture;
  delete between;
  if (guestTexture == nullptr || !native) before.reset();  // an in-between picture only comes with the frame's own
  if (guestTexture == nullptr) native.reset();
  std::shared_ptr<Lease> replaced, replacedBetween;
  {
    std::lock_guard lock(g_mutex);
    if (guestTexture != g_texture) g_dropCurrent = true;
    g_texture = guestTexture;
    if (native || guestTexture == nullptr) {
      replaced = std::move(g_pending);
      replacedBetween = std::move(g_pendingBetween);
      g_pending = std::move(native);
      g_pendingBetween = std::move(before);
    }
  }
  g_active.store(guestTexture, std::memory_order_release);
  // Pictures never taken (`replaced...`) are let go here, outside the lock.
}

extern "C" void AuroraSetMovieProvider(void (*provider)(void* user), void* user) {
  using namespace aurora::gfx::movie_frame;
  // The provider reads what the game just wrote, inside the draw: that only works on the game's own thread.
  if (provider != nullptr) aurora::gx::fifo::async::set_enabled(false);
  g_providerUser.store(user, std::memory_order_release);
  g_provider.store(provider, std::memory_order_release);
}
