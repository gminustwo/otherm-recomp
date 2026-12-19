#include "det_clock.h"
#include "display_settings.h"

#include "memory.h"
#include "otherm_widescreen.h"
#include "runtime_log.h"

#include <dolphin/gx/GXAurora.h>
#include <dolphin/vi.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <algorithm>
#include <mutex>

namespace DisplaySettings {
namespace {

constexpr float kLinesPerScale = 480.0f;
constexpr float kRatio16x9 = 16.0f / 9.0f;
// The widest 3D view Fill gives the game (a 6:1 window); otherm_widescreen.cpp has the same cap.
constexpr float kMaxWideAspect = 6.0f;

std::mutex g_mutex;
Settings g_current;
Settings g_pending;
bool g_hasPending = false;
bool g_bootWidescreen = true;
bool g_rendererDirty = true;
uint32_t g_surfaceWidth = 0;
uint32_t g_surfaceHeight = 0;

// The game booted in 4:3: neither widescreen mode exists until the next start.
int32_t EffectiveAspect(int32_t aspect) {
    return g_bootWidescreen ? aspect : kAspect4x3;
}

// Fill draws the game's view in the surface's own shape: wider than 16:9, or taller down to 3:2 (16:10, a Steam Deck;
// Discussion #75). Anything taller keeps 16:9 with bars: too much of the sides would go.
constexpr float kTallestFill = 1.5f;
bool SurfaceFillable() {
    if (g_surfaceWidth == 0 || g_surfaceHeight == 0) return false;
    const float ratio = static_cast<float>(g_surfaceWidth) / static_cast<float>(g_surfaceHeight);
    return ratio > kRatio16x9 || (ratio < kRatio16x9 - 0.01f && ratio >= kTallestFill - 0.001f);
}
bool SurfaceTall() {
    return static_cast<float>(g_surfaceWidth) / static_cast<float>(g_surfaceHeight) < kRatio16x9;
}

// Render scale 0 ("match screen resolution"): exactly as many lines as the picture is tall on the
// surface, so it renders 1:1 (a 2560x1080 surface in Fill renders 2560x1080, with the game's view
// widened to match), not the window size with the EFB's workspace rows squeezed in.
float RenderLines(float renderScale, int32_t aspect) {
    if (renderScale > 0.0f || g_surfaceWidth == 0 || g_surfaceHeight == 0) {
        return LinesForScale(renderScale);
    }
    const float w = static_cast<float>(g_surfaceWidth), h = static_cast<float>(g_surfaceHeight);
    const bool fillsSurface = aspect == kAspectFill && SurfaceFillable();
    const float pictureAspect = aspect == kAspect4x3 ? 4.0f / 3.0f : aspect == kAspectCinematic ? kRatioCinematic : kRatio16x9;
    return fillsSurface ? h : std::min(h, w / pictureAspect);
}

void ApplyRenderer(const Settings& settings) {
    const int32_t aspect = EffectiveAspect(settings.aspect);
    if (aspect == kAspect4x3) {
        AuroraSetViewportPolicy(AURORA_VIEWPORT_FIT);
        VILockAspectRatio(4, 3);
    } else if (aspect == kAspectCinematic) {
        // A 2.39:1 picture, letterboxed on narrower screens; the game draws the wider view into it.
        VIUnlockAspectRatio();
        AuroraSetViewportFixedAspect(kRatioCinematic);
    } else if (aspect == kAspect16x9 || !SurfaceFillable()) {
        // 16:9, or Fill on a surface of 16:9 or a shape it keeps bars on (the picture is never squashed).
        VIUnlockAspectRatio();
        AuroraSetViewportPolicy(AURORA_VIEWPORT_16_9);
    } else {
        // The framebuffer takes the surface's aspect; the game draws the wider view into it.
        VIUnlockAspectRatio();
        AuroraSetViewportPolicy(AURORA_VIEWPORT_STRETCH);
    }
    VISetFrameBufferLines(RenderLines(settings.renderScale, aspect));
    static constexpr const char* kNames[] = {"original 4:3", "16:9", "fill screen", "cinematic 2.39:1"};
    const char* framing = aspect == kAspect4x3                           ? "4:3 with bars at the sides"
                          : aspect == kAspectCinematic                   ? "2.39:1 with bars"
                          : aspect == kAspectFill && SurfaceFillable() ? (SurfaceTall() ? "the whole screen, a little less to the sides"
                                                                                               : "the whole screen, a wider view")
                                                                         : "16:9 with bars on other shapes";
    RT_LOGF(RT_TAG_VI, "display: aspect %s%s (%s), render %.0f lines (%.2gx), surface %ux%u\n",
            kNames[std::clamp(aspect, 0, 3)], aspect != settings.aspect ? " (game booted in 4:3)" : "", framing,
            RenderLines(settings.renderScale, aspect), settings.renderScale, g_surfaceWidth, g_surfaceHeight);
}

// Fill on a surface wider than 16:9: the game draws a wider 3D view itself (Hor+: the same height, more to the
// sides; otherm_widescreen.cpp sets its camera's aspect), its frame is stretched across the surface
// (AURORA_VIEWPORT_STRETCH), and aurora narrows the game's 16:9 2D layers (HUD, menus) back to their shape.
// On a taller one (16:10) the same way with the same height: a little less to the sides, the 2D layers lower.
// Otherwise keep, or put back, the game's own 16:9.
void ApplyGameCanvas(int32_t aspect) {
    const bool widened = aspect == kAspectFill && SurfaceFillable();
    const float wide = aspect == kAspectCinematic ? kRatioCinematic
                       : widened ? std::min(static_cast<float>(g_surfaceWidth) / static_cast<float>(g_surfaceHeight),
                                            kMaxWideAspect)
                                 : 0.0f;
    AuroraSetWideGameNative(true);
    AuroraSetWidePerspectiveAspect(wide);
    OthermWidescreen::Apply(wide);
}

} // namespace

float LinesForScale(float renderScale) {
    return renderScale > 0.0f ? kLinesPerScale * renderScale : 0.0f;
}

// Deterministic mode (network play) keeps every device on the same 16:9 canvas: how wide the game
// draws decides which enemies it wakes, so Fill's screen-dependent width would desync the session.
Settings Lockstep(Settings settings) {
    if (DetClock::Enabled()) {
        settings.aspect = kAspect16x9;
    }
    return settings;
}

void Initialize(const Settings& requested) {
    const Settings settings = Lockstep(requested);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_current = settings;
    g_bootWidescreen = settings.aspect != kAspect4x3;
    g_rendererDirty = true;
}

void Request(const Settings& settings) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pending = Lockstep(settings);
    g_hasPending = true;
}

void OnFrameBoundary(uint32_t surfaceWidth, uint32_t surfaceHeight) {
    Settings settings;
    bool renderer = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_hasPending) {
            g_current = g_pending;
            g_hasPending = false;
            g_rendererDirty = true;
        }
        if (surfaceWidth != 0 && surfaceHeight != 0 &&
            (surfaceWidth != g_surfaceWidth || surfaceHeight != g_surfaceHeight)) {
            const bool wasWide = SurfaceFillable();
            g_surfaceWidth = surfaceWidth;
            g_surfaceHeight = surfaceHeight;
            // Fill switches between stretching and the 16:9 frame as the surface crosses 16:9, and
            // a "match screen" render follows every size.
            if (SurfaceFillable() != wasWide || g_current.renderScale <= 0.0f) {
                g_rendererDirty = true;
            }
        }
        settings = g_current;
        renderer = g_rendererDirty;
        g_rendererDirty = false;
    }
    if (renderer) {
        ApplyRenderer(settings);
    }
    ApplyGameCanvas(EffectiveAspect(settings.aspect));
}

Settings Current() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_current;
}

Settings Latest() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_hasPending ? g_pending : g_current;
}

bool GameWidescreen() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_bootWidescreen;
}

bool SurfaceWide() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return SurfaceFillable() && !SurfaceTall();
}

bool SurfaceFilledTall() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return SurfaceFillable() && SurfaceTall();
}

} // namespace DisplaySettings
