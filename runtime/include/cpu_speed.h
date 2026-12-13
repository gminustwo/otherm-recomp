#pragma once

// Full CPU speed on SteamOS (Options > Game > Full CPU speed, Config.toml [game] full_cpu_speed). SteamOS's
// default CPU policy holds a Steam Deck's cores at their 2.4 GHz base clock even when one is the limit (3.5 GHz with
// boost). steamos-manager lets a player's own programs choose the policy without a password (steamosctl):
// "performance" while the game runs, what it was before when it ends. Only where steamosctl is, and only with the
// setting on; elsewhere these do nothing.
#include <string>

namespace CpuSpeed {

// Whether the setting does anything on this system.
bool Available();

// At the start, after the settings are read: logs the CPU policy and applies the setting.
void Start();

// Turns the setting on or off (Options), at once.
void SetEnabled(bool on);

// Puts back the policy found at the start. Every way out of the process calls it; more than once is fine. Before the
// process replaces itself (a restart), `forRestart` leaves the policy alone and hands the new process the old one.
void Restore(bool forRestart = false);

// For Options: what it is doing now.
std::string Status();

} // namespace CpuSpeed
