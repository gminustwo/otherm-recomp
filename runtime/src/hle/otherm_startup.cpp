// The two screens before Metroid: Other M's title (GitHub #23): the wrist-strap screen and the "Hold the Wii Remote in a
// horizontal position" notice. Each waits for the player (the strap screen about 21 s, the notice 1,230 frames) or
// a button; [game] skip_startup_screens (Options > Game > Startup screens, on by default) presses A for the game on
// each, so the game leaves them by its own rules and the title shows about 5 s after the game starts instead of 42 s.
//
// How the game does it (NOTES.md 2026-11-05/06 "the boot scene", 2026-12-09):
//  - The strap screen runs before the boot scene and ends on A.
//  - The boot scene (static object 0x80CC2B2C: +4 its step's object, a heap pointer once it starts; +8 the step) runs
//    0 boot sounds, 1 the save check, 2 the notice (layouts 0x63 / 0x5F; it ends on a button held after 90 frames,
//    or after 1,230), then 4, the title.
// The port presses nothing during the save check (step 1): a press there could answer a save-data message. It stops
// at the title, or after a minute if the boot scene never starts. Nothing is pressed while the startup cover is up
// (it blocks the game's input, and a press would lift it before the shaders are ready).
#include "hle_stubs.h"
#include "memory.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "settings_overlay.h"
#include "virtual_remote.h"

#include <cstdint>

namespace {
constexpr uint32_t kBootScene = 0x80CC2B2Cu;  // +4 the step's object, +8 the step
constexpr uint32_t kStepNotice = 2;
constexpr uint32_t kWpadA = 0x0800u;
constexpr uint32_t kTapRetraces = 4;       // A down this long, then up as long: the strap screen wants a new press
constexpr uint32_t kHoldRetraces = 3;      // a hold renewed each retrace, so a retrace between call and read is covered
constexpr uint32_t kGiveUpRetraces = 3600;  // a minute without the boot scene: something else is on screen

enum class Phase { Strap, BootScene, Done };
Phase g_phase = Phase::Strap;
bool g_started = false;
uint32_t g_startRetrace = 0;
bool g_loggedStrap = false, g_loggedNotice = false;

bool BootSceneStarted() {
    uint32_t object = 0;
    return Memory::TryRead32(kBootScene + 4u, object) && object >= 0x80000000u && object < 0x81800000u;
}
}  // namespace

// No player object while the game's own code runs: the title, its choices and Game Over (and a loading screen between
// them). 0x80C7B06C caches the player (rel_805C4158, otherm_cheats.cpp).
bool OthermOutsidePlay() {
    uint32_t modules = 0, player = 0;
    return Memory::TryRead32(0x800030C8u, modules) && modules != 0 && Memory::TryRead32(0x80C7B06Cu, player) && player == 0;
}

// Each retrace (vi.cpp AdvanceRetrace), before the game reads its controllers for the frame.
void OthermStartupFrame() {
    if (g_phase == Phase::Done) return;
    if (!RuntimeConfigFile::SkipStartupScreens()) {
        g_phase = Phase::Done;
        return;
    }
    const uint32_t retrace = VI_HLE_RetraceCount();
    if (!g_started) {
        g_started = true;
        g_startRetrace = retrace;
    }
    const uint32_t elapsed = retrace >= g_startRetrace ? retrace - g_startRetrace : 0;

    if (g_phase == Phase::Strap) {
        if (BootSceneStarted()) {
            g_phase = Phase::BootScene;
        } else if (elapsed > kGiveUpRetraces) {
            RT_LOGF(RT_TAG_RUNTIME, "[startup] the boot scene did not start within a minute: nothing pressed any more\n");
            g_phase = Phase::Done;
            return;
        } else {
            if (settings_overlay::StartupScreenVisible()) return;
            if (!g_loggedStrap) {
                g_loggedStrap = true;
                RT_LOGF(RT_TAG_RUNTIME, "[startup] wrist-strap screen: A pressed for the game (Options > Game > Startup "
                                        "screens)\n");
            }
            // Down for kTapRetraces, up as long: held until the end of the current down window.
            const uint32_t window = retrace / kTapRetraces;
            if (window % 2 == 0) VirtualRemote::HoldButtonsUntil(kWpadA, (window + 1) * kTapRetraces);
            return;
        }
    }

    uint32_t step = 0;
    if (!Memory::TryRead32(kBootScene + 8u, step)) return;
    if (step == kStepNotice) {
        if (!g_loggedNotice) {
            g_loggedNotice = true;
            RT_LOGF(RT_TAG_RUNTIME, "[startup] controller notice: A held for the game\n");
        }
        VirtualRemote::HoldButtonsUntil(kWpadA, retrace + kHoldRetraces);
    } else if (step > kStepNotice) {
        // Let go at once: A on the title would open its menu.
        VirtualRemote::HoldButtonsUntil(0, retrace);
        RT_LOGF(RT_TAG_RUNTIME, "[startup] the title is next (boot step %u at retrace %u, %.1f s after the first)\n", step,
                retrace, elapsed / 60.0);
        g_phase = Phase::Done;
    }
    // Steps 0 and 1 (boot sounds, the save check): nothing pressed; a save-data message there is the player's to answer.
}
