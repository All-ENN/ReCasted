#pragma GCC optimize ("no-exceptions")

#include "runtime_mouse_camera.h"
#include "runtime.h"
#include "gpu/bbgpu.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <mutex>

namespace {

// AOB signatures for Luna Engine camera hooks (unique 1-hit signatures across 1.09 builds).
constexpr const char *kAob_Cam3P_Update =
    "55 48 89 e5 41 57 41 56 53 48 83 ec ?? 4c 8b 3d ?? ?? ?? ?? "
    "c5 fa 11 ?? ?? 49 89 f6 48 89 fb 49 8b 07 48 89 ?? ?? e8 ?? ?? ?? ?? "
    "84 c0 0f 85 ?? ?? ?? ?? 48 89 df e8 ?? ?? ?? ?? c5 fa 10 93 60 02 00 00";

constexpr const char *kAob_Cam3P_Integrate =
    "55 48 89 e5 53 50 48 89 fb c5 f8 28 d8 c5 e2 59 83 a4 02 00 00 "
    "c5 fa 58 83 9c 02 00 00";

constexpr const char *kAob_Cam3P_AutoFollow =
    "55 48 89 e5 41 57 41 56 41 55 41 54 53 48 81 ec ?? ?? ?? ?? "
    "48 89 fb c5 fa 11 45 9c 48 89 75 90 c5 fa 7e 83 5c 02 00 00 c5 f8 54 05 ?? ?? ?? ??";

constexpr const char *kAob_Cam3P_Matrix =
    "55 48 89 e5 41 57 41 56 41 55 41 54 53 48 81 ec ?? ?? ?? ?? "
    "4c 8b 25 ?? ?? ?? ?? 48 89 fb 4c 8d bd ?? ?? ?? ?? "
    "48 8d b3 e8 01 00 00 4c 89 ff 4c 8d b3 f4 01 00 00";

constexpr const char *kAob_Cam3P_FollowModifier =
    "55 48 89 e5 41 57 41 56 41 55 41 54 53 48 81 ec ?? ?? ?? ?? "
    "4c 8b 35 ?? ?? ?? ?? 48 89 f3 49 89 ff c5 fa 11 95 ?? ?? ?? ??";

constexpr const char *kAob_Cam3P_WallSteer =
    "55 48 89 e5 41 57 41 56 41 55 41 54 53 48 81 ec ?? ?? ?? ?? "
    "48 8b 05 ?? ?? ?? ?? c5 fa 11 85 ?? ?? ?? ?? "
    "49 89 f6 49 89 ff 48 8d 7d c0 48 8b 00 48 89 45 d0 49 8b 06 ff 50 78";

constexpr const char *kAob_Cam1P_ReadInput =
    "55 48 89 e5 41 57 41 56 41 54 53 48 83 ec ?? 4c 8b 25 ?? ?? ?? ?? "
    "48 89 fb 48 8d 3d ?? ?? ?? ?? 49 8b 04 24 48 89 ?? ?? "
    "8b b3 28 01 00 00 e8 ?? ?? ?? ??";

const uint8_t kExpected_Cam3P_Update[6]         = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57}; // push rbp; mov rbp,rsp; push r15
const uint8_t kExpected_Cam3P_Integrate[6]      = {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50}; // push rbp; mov rbp,rsp; push rbx; push rax
const uint8_t kExpected_Cam3P_AutoFollow[6]     = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57}; // push rbp; mov rbp,rsp; push r15
const uint8_t kExpected_Cam3P_Matrix[6]         = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57}; // push rbp; mov rbp,rsp; push r15
const uint8_t kExpected_Cam3P_FollowModifier[6] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57}; // push rbp; mov rbp,rsp; push r15
const uint8_t kExpected_Cam3P_WallSteer[6]      = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57}; // push rbp; mov rbp,rsp; push r15
const uint8_t kExpected_Cam1P_ReadInput[6]      = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57}; // push rbp; mov rbp,rsp; push r15

// Luna Engine camera struct offsets (verified in Ghidra for v1.09)
constexpr size_t kCam3P_ZoomFactor      = 0x234; // float: aiming/FOV zoom scale (~1.0 hipfire, smaller in zoom)
constexpr size_t kCam3P_GravityTag      = 0x258; // int32: DAT_05705500 tag updated when world up-vector changes
constexpr size_t kCam3P_StickYaw        = 0x25c; // float: normalized stick yaw axis
constexpr size_t kCam3P_StickPitch      = 0x260; // float: normalized stick pitch axis
constexpr size_t kCam3P_Yaw             = 0x29c; // float: radians
constexpr size_t kCam3P_Pitch           = 0x2a0; // float: radians
constexpr size_t kCam3P_VelYaw          = 0x2a4; // float: rad/s
constexpr size_t kCam3P_VelPitch        = 0x2a8; // float: rad/s
constexpr size_t kCam3P_PitchMin        = 0x2ac; // float: radians
constexpr size_t kCam3P_PitchMax        = 0x2b0; // float: radians
constexpr size_t kCam3P_YawMin          = 0x2b4; // float: radians
constexpr size_t kCam3P_YawMax          = 0x2b8; // float: radians
constexpr size_t kCam3P_WallSteerActive = 0x36a; // uint8: terrain/obstacle auto-leveling active flag

constexpr size_t kCam1P_Yaw         = 0x150; // float: radians
constexpr size_t kCam1P_Pitch       = 0x154; // float: radians
constexpr size_t kCam1P_VelYaw      = 0x158; // float: rad/s
constexpr size_t kCam1P_VelPitch    = 0x15c; // float: rad/s
constexpr size_t kCam1P_StickYaw    = 0x164; // float
constexpr size_t kCam1P_StickPitch  = 0x168; // float
constexpr size_t kCam1P_YawMinDeg   = 0x198; // float: degrees
constexpr size_t kCam1P_YawMaxDeg   = 0x19c; // float: degrees
constexpr size_t kCam1P_PitchMinDeg = 0x1a0; // float: degrees
constexpr size_t kCam1P_PitchMaxDeg = 0x1a4; // float: degrees
constexpr size_t kCam1P_IdleTimer   = 0x1b4; // float: seconds until auto-center

constexpr float kDeg2Rad           = 0.017453292519943295f;
constexpr float kInvTwoPi          = 0.15915494309189535f;
constexpr float kTwoPi             = 6.283185307179586f;
constexpr float kDefaultRadPerPx   = 0.0022f;
constexpr uint64_t kActiveWindowUs = 500000u; // 500 ms heartbeat for hitch tolerance + stick fallback

typedef void (ABI *Orig_Cam3P_Update_Fn)(float dt, void *cam, void *target);
typedef void (ABI *Orig_Cam3P_Integrate_Fn)(float dt, void *cam);
typedef void (ABI *Orig_Cam3P_AutoFollow_Fn)(float dt, void *cam, void *target);
typedef void (ABI *Orig_Cam3P_Matrix_Fn)(void *cam);
typedef uint8_t (ABI *Orig_Cam3P_FollowModifier_Fn)(void *cam, void *target, float in_a, float in_b, float dt);
typedef void (ABI *Orig_Cam3P_WallSteer_Fn)(float dt, void *cam, void *target);
typedef void (ABI *Orig_Cam1P_ReadInput_Fn)(void *cam);

Orig_Cam3P_Update_Fn         orig_Cam3P_Update         = nullptr;
Orig_Cam3P_Integrate_Fn      orig_Cam3P_Integrate      = nullptr;
Orig_Cam3P_AutoFollow_Fn     orig_Cam3P_AutoFollow     = nullptr;
Orig_Cam3P_Matrix_Fn         orig_Cam3P_Matrix         = nullptr;
Orig_Cam3P_FollowModifier_Fn orig_Cam3P_FollowModifier = nullptr;
Orig_Cam3P_WallSteer_Fn      orig_Cam3P_WallSteer      = nullptr;
Orig_Cam1P_ReadInput_Fn      orig_Cam1P_ReadInput      = nullptr;

bool  g_installed      = false;
bool  g_suppress_auto  = true;
bool  g_debug          = false;
float g_rad_per_px     = kDefaultRadPerPx;

std::mutex g_mouse_mutex;
double   g_pending_dx      = 0.0;
double   g_pending_dy      = 0.0;
float    g_sensitivity     = 1.0f;
int      g_invert_y        = 0;
bool     g_pad_look_active = false;
bool     g_mouse_captured  = false;
uint64_t g_last_feed_us    = 0;
uint64_t g_last_hook_us    = 0;

// Authoritative PC-driven 3P camera orientation. Restored on Integrate/Matrix so
// no game assist or residual velocity can drift or fight the player's mouse aim,
// while automatically resyncing across cutscenes, spline zones, and gravity flips.
std::mutex g_auth_mutex;
void   *g_auth_cam          = nullptr;
int32_t g_auth_grav_tag     = 0;
float   g_auth_yaw          = 0.0f;
float   g_auth_pitch        = 0.0f;
bool    g_auth_valid        = false;
uint64_t g_dbg_last_stat_us = 0;
double   g_dbg_feed_dx_acc  = 0.0;
double   g_dbg_feed_dy_acc  = 0.0;
double   g_dbg_cons_dx_acc  = 0.0;
double   g_dbg_cons_dy_acc  = 0.0;
uint32_t g_dbg_feed_cnt     = 0;
uint32_t g_dbg_int_cnt      = 0;
uint32_t g_dbg_mat_cnt      = 0;
uint32_t g_dbg_drift_cnt    = 0;
uint32_t g_dbg_bypass_cnt   = 0;

thread_local void *t_integrated_cam = nullptr;

static uint64_t monotonic_us() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static inline float read_f32(const void *base, size_t off) {
    float v;
    memcpy(&v, (const uint8_t *)base + off, sizeof(v));
    return v;
}

static inline void write_f32(void *base, size_t off, float v) {
    memcpy((uint8_t *)base + off, &v, sizeof(v));
}

static inline int32_t read_i32(const void *base, size_t off) {
    int32_t v;
    memcpy(&v, (const uint8_t *)base + off, sizeof(v));
    return v;
}

// Matches Luna Engine's vroundss(..., 9) [-pi, pi) angle wrapping.
static inline float wrap_angle_pi(float angle) {
    return angle - floorf(angle * kInvTwoPi + 0.5f) * kTwoPi;
}

static inline float clamp_wrapped_angle(float angle, float min_rad, float max_rad) {
    angle = wrap_angle_pi(angle);
    if (min_rad <= max_rad) {
        if (angle < min_rad) angle = min_rad;
        if (angle > max_rad) angle = max_rad;
    }
    return angle;
}

// Atomically marks direct-camera hooks as alive on this frame so runtime_pad.c
// routes mouse deltas into the direct driver instead of stick emulation.
// When resuming after a gap > kActiveWindowUs (e.g. exiting spaceship/cutscene),
// drop stale pending deltas and resync authoritative 3P angles cleanly.
static void mark_hook_alive(void) {
    uint64_t now = monotonic_us();
    bool resumed = false;
    {
        std::lock_guard<std::mutex> lock(g_mouse_mutex);
        if (g_last_hook_us != 0 && now > g_last_hook_us && (now - g_last_hook_us) > kActiveWindowUs) {
            g_pending_dx = 0.0;
            g_pending_dy = 0.0;
            resumed = true;
        }
        g_last_hook_us = now;
    }
    if (resumed) {
        double drop_dx = 0.0, drop_dy = 0.0;
        bbgpu_mouse_take(&drop_dx, &drop_dy, nullptr, nullptr);
        std::lock_guard<std::mutex> alock(g_auth_mutex);
        g_auth_valid = false;
    }
}

// Atomically pops pending mouse motion directly from WindowSDL (bypassing the
// scePadReadState hop) and stamps the active-camera heartbeat.
static bool consume_mouse_delta(float *out_dyaw, float *out_dpitch, float zoom_scale,
                                double *out_raw_dx = nullptr, double *out_raw_dy = nullptr) {
    uint64_t now = monotonic_us();
    const bool live_captured = !bbgpu_overlay_captures_input() && (bbgpu_mouse_captured() != 0);
    double live_dx = 0.0, live_dy = 0.0;
    bbgpu_mouse_take(&live_dx, &live_dy, nullptr, nullptr);

    double dx = 0.0, dy = 0.0;
    float sens = 1.0f;
    int invert_y = 0;

    {
        std::lock_guard<std::mutex> lock(g_mouse_mutex);
        g_last_hook_us = now;
        if (live_captured) {
            dx = g_pending_dx + live_dx;
            dy = g_pending_dy + live_dy;
        }
        g_pending_dx = 0.0;
        g_pending_dy = 0.0;
        sens = g_sensitivity;
        invert_y = g_invert_y;
    }

    if (out_raw_dx) *out_raw_dx = dx;
    if (out_raw_dy) *out_raw_dy = dy;

    if (!live_captured || (dx == 0.0 && dy == 0.0)) {
        return false;
    }

    float scale = g_rad_per_px * sens * zoom_scale;
    // Camera signs verified in Ghidra (FUN_028491a0 / FUN_011bf5d0 / FUN_011b8b30):
    // mouse right (+dx) decreases yaw (+0x29c / +0x150);
    // mouse down  (+dy) increases pitch (+0x2a0 / +0x154) unless inverted.
    *out_dyaw   = (float)dx * scale;
    *out_dpitch = (float)(invert_y ? -dy : dy) * scale;
    return true;
}

// Ownership comes directly from live host capture state (no stale scePadReadState lag)
// and physical right-stick / arrow-look override, NOT cam+0x25c/0x260 because Luna Engine
// mixes A/D movement (0x5404c1eb) into cam+0x25c during normal exploration.
static bool mouse_owns_cam3p(void) {
    if (bbgpu_overlay_captures_input() || !bbgpu_mouse_captured()) return false;
    std::lock_guard<std::mutex> lock(g_mouse_mutex);
    return !g_pad_look_active;
}

static void ABI Hook_Cam3P_Update(float dt, void *cam, void *target) {
    t_integrated_cam = nullptr;
    orig_Cam3P_Update(dt, cam, target);

    // If FUN_011bd4b0 was bypassed on this frame (e.g. scripted cutscene snap or
    // vtable+0xc0 spline camera override), drop authoritative state so mouse aim
    // resyncs smoothly when manual control resumes.
    if (cam && t_integrated_cam != cam) {
        if (g_debug) {
            std::lock_guard<std::mutex> lock(g_mouse_mutex);
            g_dbg_bypass_cnt++;
        }
        std::lock_guard<std::mutex> lock(g_auth_mutex);
        if (g_auth_cam == cam) {
            g_auth_valid = false;
        }
    }
    t_integrated_cam = nullptr;
}

static void ABI Hook_Cam3P_Integrate(float dt, void *cam) {
    mark_hook_alive();
    t_integrated_cam = cam;
    if (!cam) {
        orig_Cam3P_Integrate(dt, cam);
        return;
    }

    const bool owns = mouse_owns_cam3p();
    const int32_t grav_tag = read_i32(cam, kCam3P_GravityTag);

    if (owns) {
        std::lock_guard<std::mutex> lock(g_auth_mutex);
        if (g_auth_valid && g_auth_cam == cam && g_auth_grav_tag == grav_tag) {
            float cur_yaw   = read_f32(cam, kCam3P_Yaw);
            float cur_pitch = read_f32(cam, kCam3P_Pitch);
            if (g_debug) {
                float dy = wrap_angle_pi(cur_yaw - g_auth_yaw);
                float dp = wrap_angle_pi(cur_pitch - g_auth_pitch);
                if (fabsf(dy) > 0.0005f || fabsf(dp) > 0.0005f) {
                    std::lock_guard<std::mutex> mlock(g_mouse_mutex);
                    g_dbg_drift_cnt++;
                }
            }
            write_f32(cam, kCam3P_Yaw,   g_auth_yaw);
            write_f32(cam, kCam3P_Pitch, g_auth_pitch);
        }
        write_f32(cam, kCam3P_VelYaw,   0.0f);
        write_f32(cam, kCam3P_VelPitch, 0.0f);
    }

    orig_Cam3P_Integrate(dt, cam);

    if (!owns) {
        std::lock_guard<std::mutex> lock(g_auth_mutex);
        g_auth_valid = false;
        return;
    }

    float zoom = read_f32(cam, kCam3P_ZoomFactor);
    if (!isfinite(zoom) || zoom <= 0.0f) zoom = 1.0f;
    if (zoom < 0.15f) zoom = 0.15f;
    if (zoom > 2.0f)  zoom = 2.0f;

    float yaw   = read_f32(cam, kCam3P_Yaw);
    float pitch = read_f32(cam, kCam3P_Pitch);
    const float min_yaw   = read_f32(cam, kCam3P_YawMin);
    const float max_yaw   = read_f32(cam, kCam3P_YawMax);
    const float min_pitch = read_f32(cam, kCam3P_PitchMin);
    const float max_pitch = read_f32(cam, kCam3P_PitchMax);

    double raw_dx = 0.0, raw_dy = 0.0;
    float d_yaw = 0.0f, d_pitch = 0.0f;
    if (consume_mouse_delta(&d_yaw, &d_pitch, zoom, &raw_dx, &raw_dy)) {
        yaw = clamp_wrapped_angle(yaw - d_yaw, min_yaw, max_yaw);
        if (min_pitch <= max_pitch) {
            if (pitch < min_pitch) {
                if (d_pitch > 0.0f) {
                    pitch = wrap_angle_pi(pitch + d_pitch);
                    if (pitch > max_pitch) pitch = max_pitch;
                }
            } else if (pitch > max_pitch) {
                if (d_pitch < 0.0f) {
                    pitch = wrap_angle_pi(pitch + d_pitch);
                    if (pitch < min_pitch) pitch = min_pitch;
                }
            } else {
                pitch = clamp_wrapped_angle(pitch + d_pitch, min_pitch, max_pitch);
            }
        } else {
            pitch = wrap_angle_pi(pitch + d_pitch);
        }
        write_f32(cam, kCam3P_Yaw,   yaw);
        write_f32(cam, kCam3P_Pitch, pitch);
    }

    if (g_debug) {
        std::lock_guard<std::mutex> mlock(g_mouse_mutex);
        g_dbg_int_cnt++;
        g_dbg_cons_dx_acc += raw_dx;
        g_dbg_cons_dy_acc += raw_dy;
        uint64_t now = monotonic_us();
        if (now - g_dbg_last_stat_us >= 250000u) {
            if (fabs(g_dbg_feed_dx_acc) > 0.1 || fabs(g_dbg_cons_dx_acc) > 0.1 ||
                fabs(g_dbg_feed_dy_acc) > 0.1 || fabs(g_dbg_cons_dy_acc) > 0.1 ||
                g_dbg_drift_cnt > 0 || g_dbg_bypass_cnt > 0) {
                fprintf(stderr,
                        "[MouseCamDBG] stat 250ms: feed=(%.1f,%.1f n=%u) cons=(%.1f,%.1f int=%u mat=%u) owns=%d pad=%d cap=%d yaw=%.3f pitch=%.3f drift=%u bypass=%u\n",
                        g_dbg_feed_dx_acc, g_dbg_feed_dy_acc, g_dbg_feed_cnt,
                        g_dbg_cons_dx_acc, g_dbg_cons_dy_acc, g_dbg_int_cnt, g_dbg_mat_cnt,
                        owns ? 1 : 0, g_pad_look_active ? 1 : 0, g_mouse_captured ? 1 : 0,
                        yaw, pitch, g_dbg_drift_cnt, g_dbg_bypass_cnt);
                fflush(stderr);
            }
            g_dbg_last_stat_us = now;
            g_dbg_feed_dx_acc = g_dbg_feed_dy_acc = 0.0;
            g_dbg_cons_dx_acc = g_dbg_cons_dy_acc = 0.0;
            g_dbg_feed_cnt = g_dbg_int_cnt = g_dbg_mat_cnt = 0;
            g_dbg_drift_cnt = g_dbg_bypass_cnt = 0;
        }
    }

    write_f32(cam, kCam3P_VelYaw,   0.0f);
    write_f32(cam, kCam3P_VelPitch, 0.0f);

    {
        std::lock_guard<std::mutex> lock(g_auth_mutex);
        g_auth_cam      = cam;
        g_auth_grav_tag = grav_tag;
        g_auth_yaw      = yaw;
        g_auth_pitch    = pitch;
        g_auth_valid    = true;
    }
}

static void ABI Hook_Cam3P_AutoFollow(float dt, void *cam, void *target) {
    if (!cam || !g_suppress_auto || !mouse_owns_cam3p()) {
        orig_Cam3P_AutoFollow(dt, cam, target);
    }
}

static uint8_t ABI Hook_Cam3P_FollowModifier(void *cam, void *target, float in_a, float in_b, float dt) {
    if (!cam || !g_suppress_auto || !mouse_owns_cam3p()) {
        return orig_Cam3P_FollowModifier(cam, target, in_a, in_b, dt);
    }
    return 0;
}

static void ABI Hook_Cam3P_WallSteer(float dt, void *cam, void *target) {
    if (!cam || !g_suppress_auto || !mouse_owns_cam3p()) {
        orig_Cam3P_WallSteer(dt, cam, target);
        return;
    }
    *((uint8_t *)cam + kCam3P_WallSteerActive) = 0;
}

static void ABI Hook_Cam3P_Matrix(void *cam) {
    if (g_debug) {
        std::lock_guard<std::mutex> mlock(g_mouse_mutex);
        g_dbg_mat_cnt++;
    }
    if (cam && t_integrated_cam == cam && mouse_owns_cam3p()) {
        std::lock_guard<std::mutex> lock(g_auth_mutex);
        if (g_auth_valid && g_auth_cam == cam) {
            write_f32(cam, kCam3P_Yaw,   g_auth_yaw);
            write_f32(cam, kCam3P_Pitch, g_auth_pitch);
        }
    }
    orig_Cam3P_Matrix(cam);
}

static void ABI Hook_Cam1P_ReadInput(void *cam) {
    mark_hook_alive();
    {
        std::lock_guard<std::mutex> alock(g_auth_mutex);
        g_auth_valid = false;
    }
    orig_Cam1P_ReadInput(cam);
    if (!cam) return;

    const bool owns = mouse_owns_cam3p();
    if (owns) {
        write_f32(cam, kCam1P_StickYaw,   0.0f);
        write_f32(cam, kCam1P_StickPitch, 0.0f);
        write_f32(cam, kCam1P_VelYaw,     0.0f);
        write_f32(cam, kCam1P_VelPitch,   0.0f);
        if (g_suppress_auto) {
            write_f32(cam, kCam1P_IdleTimer, 0.0f);
        }
    }

    float d_yaw = 0.0f, d_pitch = 0.0f;
    if (!consume_mouse_delta(&d_yaw, &d_pitch, 1.0f)) return;

    float min_yaw   = read_f32(cam, kCam1P_YawMinDeg)   * kDeg2Rad;
    float max_yaw   = read_f32(cam, kCam1P_YawMaxDeg)   * kDeg2Rad;
    float min_pitch = read_f32(cam, kCam1P_PitchMinDeg) * kDeg2Rad;
    float max_pitch = read_f32(cam, kCam1P_PitchMaxDeg) * kDeg2Rad;

    float yaw   = clamp_wrapped_angle(read_f32(cam, kCam1P_Yaw)   - d_yaw,   min_yaw,   max_yaw);
    float pitch = clamp_wrapped_angle(read_f32(cam, kCam1P_Pitch) + d_pitch, min_pitch, max_pitch);

    write_f32(cam, kCam1P_Yaw,      yaw);
    write_f32(cam, kCam1P_Pitch,    pitch);
    write_f32(cam, kCam1P_VelYaw,   0.0f);
    write_f32(cam, kCam1P_VelPitch, 0.0f);
}

} // namespace

extern "C" {

void runtime_mouse_camera_install(unsigned char *image, size_t size,
                                  const RcRuntimeSegment *segments, uint64_t ns,
                                  void *tramp_buf, size_t tramp_cap) {
    if (!image || !tramp_buf) return;

    const char *env_raw = getenv("RC_MOUSE_RAW");
    if (!env_raw || env_raw[0] != '1') {
        return;
    }

    const char *env_auto = getenv("RC_MOUSE_AUTO_FOLLOW");
    g_suppress_auto = !(env_auto && env_auto[0] == '1');

    const char *env_dbg = getenv("RC_MOUSE_RAW_DEBUG");
    g_debug = (env_dbg && env_dbg[0] == '1');

    const char *env_scale = getenv("RC_MOUSE_RAW_SCALE");
    if (env_scale && *env_scale) {
        float v = strtof(env_scale, nullptr);
        if (v >= 0.0001f && v <= 0.05f) {
            g_rad_per_px = v;
        }
    }

    uint64_t off_update = 0, off_integrate = 0, off_autofollow = 0;
    uint64_t off_matrix = 0, off_followmod = 0, off_wallsteer = 0, off_1p_input = 0;

    if (!rc::hook::FindUniquePattern("MouseCam", "Cam3P_Integrate", image, size, segments, ns, kAob_Cam3P_Integrate, &off_integrate) ||
        !rc::hook::FindUniquePattern("MouseCam", "Cam3P_Update", image, size, segments, ns, kAob_Cam3P_Update, &off_update) ||
        !rc::hook::FindUniquePattern("MouseCam", "Cam3P_Matrix", image, size, segments, ns, kAob_Cam3P_Matrix, &off_matrix) ||
        !rc::hook::FindUniquePattern("MouseCam", "Cam3P_AutoFollow", image, size, segments, ns, kAob_Cam3P_AutoFollow, &off_autofollow) ||
        !rc::hook::FindUniquePattern("MouseCam", "Cam3P_FollowModifier", image, size, segments, ns, kAob_Cam3P_FollowModifier, &off_followmod) ||
        !rc::hook::FindUniquePattern("MouseCam", "Cam3P_WallSteer", image, size, segments, ns, kAob_Cam3P_WallSteer, &off_wallsteer) ||
        !rc::hook::FindUniquePattern("MouseCam", "Cam1P_ReadInput", image, size, segments, ns, kAob_Cam1P_ReadInput, &off_1p_input)) {
        fprintf(stderr, "[MouseCam] Strict AOB verification failed — raw mouse hooks disabled cleanly (falling back to stick emulation).\n");
        return;
    }

    rc::hook::HookTransaction tx("MouseCam", image, size, tramp_buf, tramp_cap);
    tx.Add("Cam3P_Integrate",      off_integrate,  kExpected_Cam3P_Integrate,      6, (void *)Hook_Cam3P_Integrate,      (void **)&orig_Cam3P_Integrate);
    tx.Add("Cam3P_Update",         off_update,     kExpected_Cam3P_Update,         6, (void *)Hook_Cam3P_Update,         (void **)&orig_Cam3P_Update);
    tx.Add("Cam3P_Matrix",         off_matrix,     kExpected_Cam3P_Matrix,         6, (void *)Hook_Cam3P_Matrix,         (void **)&orig_Cam3P_Matrix);
    tx.Add("Cam3P_AutoFollow",     off_autofollow, kExpected_Cam3P_AutoFollow,     6, (void *)Hook_Cam3P_AutoFollow,     (void **)&orig_Cam3P_AutoFollow);
    tx.Add("Cam3P_FollowModifier", off_followmod,  kExpected_Cam3P_FollowModifier, 6, (void *)Hook_Cam3P_FollowModifier, (void **)&orig_Cam3P_FollowModifier);
    tx.Add("Cam3P_WallSteer",      off_wallsteer,  kExpected_Cam3P_WallSteer,      6, (void *)Hook_Cam3P_WallSteer,      (void **)&orig_Cam3P_WallSteer);
    tx.Add("Cam1P_ReadInput",      off_1p_input,   kExpected_Cam1P_ReadInput,      6, (void *)Hook_Cam1P_ReadInput,      (void **)&orig_Cam1P_ReadInput);

    size_t tramp_used = 0;
    if (!tx.Commit(&tramp_used)) {
        fprintf(stderr, "[MouseCam] Transactional commit aborted — raw mouse hooks disabled cleanly.\n");
        return;
    }

    g_installed = true;
    printf("[MouseCam] Driver installed via AOB: Int=+0x%llx Upd=+0x%llx Mat=+0x%llx Auto=+0x%llx Mod=+0x%llx Wall=+0x%llx Cam1P=+0x%llx "
           "(auto_suppress=%d, debug=%d, scale=%.5f, tramp=%zu/%zu)\n",
           static_cast<unsigned long long>(off_integrate),
           static_cast<unsigned long long>(off_update),
           static_cast<unsigned long long>(off_matrix),
           static_cast<unsigned long long>(off_autofollow),
           static_cast<unsigned long long>(off_followmod),
           static_cast<unsigned long long>(off_wallsteer),
           static_cast<unsigned long long>(off_1p_input),
           g_suppress_auto ? 1 : 0, g_debug ? 1 : 0, g_rad_per_px, tramp_used, tramp_cap);
}

void runtime_mouse_camera_feed(double dx, double dy, float sensitivity, int invert_y,
                               int pad_look_active, uint64_t now_us) {
    if (!g_installed) return;
    std::lock_guard<std::mutex> lock(g_mouse_mutex);
    g_pending_dx      += dx;
    g_pending_dy      += dy;
    g_sensitivity      = sensitivity;
    g_invert_y         = invert_y;
    g_pad_look_active  = (pad_look_active != 0);
    g_mouse_captured   = true;
    g_last_feed_us     = now_us;
    if (g_debug) {
        g_dbg_feed_dx_acc += dx;
        g_dbg_feed_dy_acc += dy;
        g_dbg_feed_cnt++;
    }
}

void runtime_mouse_camera_reset(void) {
    if (!g_installed) return;
    {
        std::lock_guard<std::mutex> lock(g_mouse_mutex);
        g_pending_dx      = 0.0;
        g_pending_dy      = 0.0;
        g_pad_look_active = false;
        g_mouse_captured  = false;
        g_last_feed_us    = 0;
    }
    std::lock_guard<std::mutex> alock(g_auth_mutex);
    g_auth_valid = false;
}

int runtime_mouse_camera_is_active(uint64_t now_us) {
    if (!g_installed) return 0;
    std::lock_guard<std::mutex> lock(g_mouse_mutex);
    if (g_last_hook_us == 0) return 0;
    if (now_us <= g_last_hook_us) return 1;
    return (now_us - g_last_hook_us) <= kActiveWindowUs ? 1 : 0;
}

} // extern "C"
