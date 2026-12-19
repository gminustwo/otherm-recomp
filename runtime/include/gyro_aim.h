#pragma once

#include <SDL3/SDL_gamepad.h>

#include <string>
#include <vector>

// Gyro aiming for the first-person view (Discussion #76): while the remote points at the screen, turning the controller
// (or, on Android, the phone or handheld itself) moves the pointer from where the stick holds it. Every press of the
// first-person button starts from the middle again, so it needs no button of its own to recenter.
// Options > Controls > Gyro aiming ([controller] gyro_aim, gyro_sensitivity).
namespace GyroAim {

// Turns the motion sensors of these pads on or off with the setting. Holds no lock of its own: call it where SDL's
// gamepads may be used (VirtualRemote's ProfileIntent, under the controller gate).
void Update(const std::vector<SDL_Gamepad*>& pads);
// The pointer's offset from turning since `pointing` began, in KPAD units (-1..1, y down); 0 while not pointing or off.
void Offset(bool pointing, float (&offset)[2]);
// The sensor in use, for Options ("DualSense Wireless Controller", "this device"), empty with none.
std::string SourceName();
// Takes the next second's readings as standing still.
void Calibrate();
bool Calibrating();

}  // namespace GyroAim
