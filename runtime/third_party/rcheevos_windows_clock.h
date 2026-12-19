/* Forced into rc_client.c on Windows (runtime/CMakeLists.txt): MinGW defines CLOCK_MONOTONIC, and rcheevos then takes
 * clock_gettime from libwinpthread-1.dll, which the port does not ship. Without it, it uses QueryPerformanceCounter. */
#include <time.h>
#undef CLOCK_MONOTONIC
