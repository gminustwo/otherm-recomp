#pragma once

// The per-controller button prompts, drawn by the program itself:
// <UserData>/button_icons/<xbox|playstation|nintendo|keyboard> (aurora's texture_replacement.cpp shows the set of the
// controller in use, the keyboard's while keys or the mouse were used last or no pad is connected; GitHub #10, #44).
// Every picture of the game that names a Wii Remote button the profile binds (Metroid.ini) is redrawn with that
// controller button, or for the keyboard with the first key of its action (Config.toml [keyboard]) on a key cap or a
// mouse, from the player's own disc: the message-text icons, the menu badges, the pause frame's tabs and the title's
// "PLEASE PRESS (2)". The same pictures the former tools/make-button-icons.py drew at build time on Windows only, so an
// AppImage or any fresh folder has them too.
namespace ButtonIcons {
// Draws the sets on a worker thread when they are missing or were drawn for other bindings (`force`: always), then
// has aurora read them again. Needs the game's files (RuntimeConfigFile::ResolvedDvdRoot). Any thread.
void Refresh(bool force = false);
} // namespace ButtonIcons
