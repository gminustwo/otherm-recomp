#pragma once
// Shared by achievements.cpp and its two login pages (ra_web_login.cpp, ra_phone.cpp).
namespace Achievements {

// A line of the log, tagged [ra]. Never an account's name, a password, a token or an address of this computer.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
void Log(const char* format, ...);
// A test switch from the environment: set and not "0".
bool EnvFlag(const char* name);

}  // namespace Achievements
