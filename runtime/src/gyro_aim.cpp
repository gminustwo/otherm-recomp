#include "gyro_aim.h"

#include "hle_stubs.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace GyroAim {
namespace {

constexpr float kDegree = 3.14159265f / 180.0f;
// The first-person view is 45 degrees high (NOTES.md: the cameras' fovy), so 73 wide at 16:9: at 100% the pointer moves as
// far on the screen as the controller turns.
constexpr float kHalfWidth = 36.4f * kDegree;
constexpr float kHalfHeight = 22.5f * kDegree;

// One motion sensor: a pad's, or the device's own.
struct Source {
    std::string name;
    bool device = false;              // Android's own sensors, whose axes stay with the device when it is turned
    float gravity[3] = {0, 1, 0};     // smoothed, about unit length; a pad held flat reads +y
    float bias[3] = {0, 0, 0};        // what the gyro reads standing still
    uint64_t lastNs = 0;
    // The last second's readings, to notice that it stands still.
    float low[3] = {}, high[3] = {}, sum[3] = {};
    int count = 0;
    uint64_t windowNs = 0;
};

std::mutex g_mutex;
std::map<uint64_t, Source> g_sources;  // by joystick id, the device's own under 0
float g_turned[2] = {0.0f, 0.0f};      // yaw (left +), pitch (up +) since the last Offset, radians
bool g_calibrating = false;
std::atomic<bool> g_on{false};

// The device's axes as the screen is held now (SDL leaves them with the device).
void ToScreen(float (&v)[3]) {
    const auto degrees = [](SDL_DisplayOrientation o) {
        return o == SDL_ORIENTATION_LANDSCAPE ? 90 : o == SDL_ORIENTATION_PORTRAIT_FLIPPED ? 180
               : o == SDL_ORIENTATION_LANDSCAPE_FLIPPED ? 270 : 0;
    };
    const SDL_DisplayID display = SDL_GetPrimaryDisplay();
    const int turned = (degrees(SDL_GetCurrentDisplayOrientation(display)) - degrees(SDL_GetNaturalDisplayOrientation(display)) + 360) % 360;
    const float x = v[0], y = v[1];
    if (turned == 90) { v[0] = -y; v[1] = x; }
    else if (turned == 180) { v[0] = -x; v[1] = -y; }
    else if (turned == 270) { v[0] = y; v[1] = -x; }
}

void OnAccel(Source& source, const float* data) {
    float v[3] = {data[0], data[1], data[2]};
    const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (length < 4.0f || length > 16.0f) return;  // thrown about: no use for "up"
    if (source.device) ToScreen(v);
    for (int i = 0; i < 3; ++i) source.gravity[i] += (v[i] / length - source.gravity[i]) * 0.05f;
}

// Standing still for a second (or told so by Calibrate): the mean reading is the sensor's own drift.
void Rest(Source& source, const float* data, uint64_t ns) {
    if (source.count == 0) {
        source.windowNs = ns;
        for (int i = 0; i < 3; ++i) source.low[i] = source.high[i] = data[i], source.sum[i] = 0.0f;
    }
    ++source.count;
    for (int i = 0; i < 3; ++i) {
        source.low[i] = std::min(source.low[i], data[i]);
        source.high[i] = std::max(source.high[i], data[i]);
        source.sum[i] += data[i];
    }
    if (ns - source.windowNs < SDL_NS_PER_SECOND) return;
    bool still = source.count >= 20;
    float mean[3];
    for (int i = 0; i < 3; ++i) {
        mean[i] = source.sum[i] / static_cast<float>(source.count);
        still = still && source.high[i] - source.low[i] < 1.0f * kDegree && std::fabs(mean[i]) < 4.0f * kDegree;
    }
    if (still || g_calibrating) {
        for (int i = 0; i < 3; ++i) source.bias[i] = mean[i];
        if (g_calibrating) {
            g_calibrating = false;
            RT_LOGF(RT_TAG_CONFIG, "[input] gyro of %s calibrated: %.2f, %.2f, %.2f degrees a second at rest\n", source.name.c_str(),
                    mean[0] / kDegree, mean[1] / kDegree, mean[2] / kDegree);
        }
    }
    source.count = 0;
}

void OnGyro(Source& source, const float* data, uint64_t ns) {
    const uint64_t last = std::exchange(source.lastNs, ns);
    Rest(source, data, ns);
    if (last == 0 || ns <= last || ns - last > 100 * SDL_NS_PER_MS) return;
    const float seconds = static_cast<float>(ns - last) / static_cast<float>(SDL_NS_PER_SECOND);
    float v[3] = {data[0] - source.bias[0], data[1] - source.bias[1], data[2] - source.bias[2]};
    if (source.device) ToScreen(v);
    // Turning left and right is turning about "up", however far the controller is tilted toward the player; never more
    // than it really turned about those two axes.
    const float up = v[1] * source.gravity[1] + v[2] * source.gravity[2];
    const float yaw = std::copysign(std::min(std::fabs(up) * 1.41f, std::hypot(v[1], v[2])), up);
    const float pitch = v[0];
    // Below a degree a second it fades out, so a hand holding still does not drift the pointer.
    const float rate = std::hypot(yaw, pitch);
    const float keep = std::min(1.0f, rate / (1.0f * kDegree));
    g_turned[0] += yaw * keep * seconds;
    g_turned[1] += pitch * keep * seconds;
}

// Called wherever SDL hands the event out (aurora's input thread for pads), so no reading between two frames is lost.
bool SDLCALL Watch(void*, SDL_Event* event) {
    if (!g_on.load(std::memory_order_relaxed)) return true;
    if (event->type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE) {
        std::lock_guard lock(g_mutex);
        const auto it = g_sources.find(event->gsensor.which);
        if (it == g_sources.end()) return true;
        const uint64_t ns = event->gsensor.sensor_timestamp != 0 ? event->gsensor.sensor_timestamp : event->gsensor.timestamp;
        if (event->gsensor.sensor == SDL_SENSOR_GYRO) OnGyro(it->second, event->gsensor.data, ns);
        if (event->gsensor.sensor == SDL_SENSOR_ACCEL) OnAccel(it->second, event->gsensor.data);
    } else if (event->type == SDL_EVENT_SENSOR_UPDATE) {
        const SDL_SensorType type = SDL_GetSensorTypeForID(event->sensor.which);
        std::lock_guard lock(g_mutex);
        const auto it = g_sources.find(0);
        if (it == g_sources.end()) return true;
        const uint64_t ns = event->sensor.sensor_timestamp != 0 ? event->sensor.sensor_timestamp : event->sensor.timestamp;
        if (type == SDL_SENSOR_GYRO) OnGyro(it->second, event->sensor.data, ns);
        if (type == SDL_SENSOR_ACCEL) OnAccel(it->second, event->sensor.data);
    }
    return true;
}

// A phone's or handheld's own sensors, used while no connected pad has a gyro.
void UpdateDevice(bool wanted) {
#if defined(__ANDROID__)
    static std::vector<SDL_Sensor*> s_open;
    if (wanted == !s_open.empty()) return;
    if (!wanted) {
        for (SDL_Sensor* sensor : s_open) SDL_CloseSensor(sensor);
        s_open.clear();
        std::lock_guard lock(g_mutex);
        g_sources.erase(0);
        return;
    }
    static bool s_tried = false;
    if (s_tried) return;
    if (!SDL_WasInit(SDL_INIT_SENSOR) && !SDL_InitSubSystem(SDL_INIT_SENSOR)) {
        s_tried = true;
        RT_LOGF(RT_TAG_CONFIG, "[input] this device's motion sensors can't be used: %s\n", SDL_GetError());
        return;
    }
    int count = 0;
    SDL_SensorID* ids = SDL_GetSensors(&count);
    bool gyro = false;
    for (int i = 0; ids != nullptr && i < count; ++i) {
        const SDL_SensorType type = SDL_GetSensorTypeForID(ids[i]);
        if (type != SDL_SENSOR_GYRO && type != SDL_SENSOR_ACCEL) continue;
        if (SDL_Sensor* sensor = SDL_OpenSensor(ids[i])) {
            s_open.push_back(sensor);
            gyro = gyro || type == SDL_SENSOR_GYRO;
        }
    }
    SDL_free(ids);
    if (!gyro) {
        for (SDL_Sensor* sensor : s_open) SDL_CloseSensor(sensor);
        s_open.clear();
        s_tried = true;
        RT_LOGF(RT_TAG_CONFIG, "[input] gyro aiming: this device has no gyro\n");
        return;
    }
    std::lock_guard lock(g_mutex);
    Source& source = g_sources[0];
    source.name = "this device";
    source.device = true;
    RT_LOGF(RT_TAG_CONFIG, "[input] gyro aiming with this device's own gyro\n");
#else
    (void)wanted;
#endif
}

// OTHERM_TEST_GYRO="<yaw>:<pitch>:<from>:<to>" (tests): a virtual gamepad with a gyro, turning that many degrees a second
// (left and up are positive) between two presented frames. Real controllers stay out with SDL_JOYSTICK_HIDAPI=0,
// SDL_XINPUT_ENABLED=0, SDL_DIRECTINPUT_ENABLED=0, SDL_JOYSTICK_RAWINPUT=0 and SDL_JOYSTICK_WGI=0 in the environment.
void StartTestPad() {
    static bool s_started = false;
    const char* script = std::getenv("OTHERM_TEST_GYRO");
    if (s_started || script == nullptr) return;
    s_started = true;
    float yaw = 0.0f, pitch = 0.0f;
    unsigned from = 0, to = 0;
    if (std::sscanf(script, "%f:%f:%u:%u", &yaw, &pitch, &from, &to) != 4) return;
    static const SDL_VirtualJoystickSensorDesc sensors[] = {{SDL_SENSOR_GYRO, 250.0f}, {SDL_SENSOR_ACCEL, 250.0f}};
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.nsensors = 2;
    desc.sensors = sensors;
    desc.name = "Test gyro pad";
    const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    SDL_Joystick* joystick = id != 0 ? SDL_OpenJoystick(id) : nullptr;
    if (joystick == nullptr) {
        RT_LOGF(RT_TAG_CONFIG, "[test] no virtual gyro pad: %s\n", SDL_GetError());
        return;
    }
    std::thread([joystick, yaw, pitch, from, to] {
        for (;;) {
            const uint32_t frame = VI_HLE_PresentedFrames();
            const bool turning = frame >= from && frame < to;
            // A drift of half a degree a second, as a real sensor's.
            const float gyro[3] = {(turning ? pitch : 0.0f) * kDegree + 0.5f * kDegree, (turning ? yaw : 0.0f) * kDegree, 0.0f};
            const float accel[3] = {0.0f, SDL_STANDARD_GRAVITY, 0.0f};
            const Uint64 now = SDL_GetTicksNS();
            SDL_LockJoysticks();
            SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_ACCEL, now, accel, 3);
            SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_GYRO, now, gyro, 3);
            SDL_UnlockJoysticks();
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
    }).detach();
}

}  // namespace

void Update(const std::vector<SDL_Gamepad*>& pads) {
    const bool on = RuntimeConfigFile::GyroAim();
    static bool s_watching = false;
    if (on && !s_watching) s_watching = SDL_AddEventWatch(Watch, nullptr);
    if (on) StartTestPad();
    if (!on && !g_on.load(std::memory_order_relaxed)) return;
    g_on.store(on, std::memory_order_relaxed);

    std::map<uint64_t, SDL_Gamepad*> present;
    for (SDL_Gamepad* pad : pads) {
        if (pad != nullptr && SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO)) present[SDL_GetGamepadID(pad)] = pad;
    }
    std::vector<std::pair<uint64_t, SDL_Gamepad*>> added;
    {
        std::lock_guard lock(g_mutex);
        for (auto it = g_sources.begin(); it != g_sources.end();) {
            it = it->first != 0 && (!on || present.count(it->first) == 0) ? g_sources.erase(it) : std::next(it);
        }
        for (const auto& [id, pad] : present) {
            if (on && g_sources.count(id) == 0) added.emplace_back(id, pad);
        }
    }
    for (const auto& [id, pad] : added) {  // outside the lock: SDL may send a reading from here
        const char* name = SDL_GetGamepadName(pad);
        const bool works = SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_GYRO, true);
        if (works && SDL_GamepadHasSensor(pad, SDL_SENSOR_ACCEL)) SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_ACCEL, true);
        RT_LOGF(RT_TAG_CONFIG, "[input] gyro aiming with '%s'%s%s (%.0f readings a second)\n", name != nullptr ? name : "?",
                works ? "" : " failed: ", works ? "" : SDL_GetError(), SDL_GetGamepadSensorDataRate(pad, SDL_SENSOR_GYRO));
        std::lock_guard lock(g_mutex);
        g_sources[id].name = name != nullptr ? name : "controller";
    }
    if (!on) {
        for (const auto& [id, pad] : present) {
            SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_GYRO, false);
            SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_ACCEL, false);
        }
    }
    UpdateDevice(on && present.empty());
}

void Offset(bool pointing, float (&offset)[2]) {
    static float s_aim[2] = {0.0f, 0.0f};  // yaw, pitch since pointing began, as pointer units
    float turned[2];
    {
        std::lock_guard lock(g_mutex);
        turned[0] = std::exchange(g_turned[0], 0.0f);
        turned[1] = std::exchange(g_turned[1], 0.0f);
    }
    if (!pointing || !g_on.load(std::memory_order_relaxed)) {
        s_aim[0] = s_aim[1] = 0.0f;
    } else {
        const float scale = static_cast<float>(RuntimeConfigFile::GyroSensitivity()) / 100.0f;
        // Held at the edge, so turning back moves the pointer at once.
        s_aim[0] = std::clamp(s_aim[0] - turned[0] * scale / kHalfWidth, -1.0f, 1.0f);
        s_aim[1] = std::clamp(s_aim[1] - turned[1] * scale / kHalfHeight, -1.0f, 1.0f);
    }
    offset[0] = s_aim[0];
    offset[1] = s_aim[1];
}

std::string SourceName() {
    std::lock_guard lock(g_mutex);
    return g_sources.empty() ? std::string() : g_sources.rbegin()->second.name;
}

void Calibrate() {
    std::lock_guard lock(g_mutex);
    g_calibrating = !g_sources.empty();
    for (auto& [id, source] : g_sources) source.count = 0;
}

bool Calibrating() {
    std::lock_guard lock(g_mutex);
    return g_calibrating;
}

}  // namespace GyroAim
