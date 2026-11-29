#pragma GCC optimize ("no-exceptions")

#include "runtime_mouse_camera.h"
#include "runtime.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <mutex>

namespace {

// Targeted function offsets in Ratchet & Clank PS4 v1.09 (eboot.bin).
// Ghidra image base is 0x01000000; loader image base is 0x0.
constexpr uintptr_t kOffset_Cam3P_Update     = 0x001bcca0; // FUN_011bcca0(float dt, void* cam, void* target)
constexpr uintptr_t kOffset_Cam3P_Integrate  = 0x001bd4b0; // FUN_011bd4b0(float dt, void* cam)
constexpr uintptr_t kOffset_Cam3P_AutoFollow = 0x001bd640; // FUN_011bd640(float dt, void* cam, void* target)
constexpr uintptr_t kOffset_Cam3P_Matrix         = 0x001bf5d0; // FUN_011bf5d0(void* cam)
constexpr uintptr_t kOffset_Cam3P_FollowModifier = 0x001c44c0; // FUN_011c44c0(void* cam, void* target, float a0, float a1, float dt)
constexpr uintptr_t kOffset_Cam3P_WallSteer      = 0x001c47a0; // FUN_011c47a0(float dt, void* cam, void* target)
constexpr uintptr_t kOffset_Cam1P_ReadInput      = 0x001b7f10; // FUN_011b7f10(void* cam)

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
        std::lock_guard<std::mutex> alock(g_auth_mutex);
        g_auth_valid = false;
    }
}

// Atomically pops pending mouse motion and stamps the active-camera heartbeat.
static bool consume_mouse_delta(float *out_dyaw, float *out_dpitch, float zoom_scale,
                                double *out_raw_dx = nullptr, double *out_raw_dy = nullptr) {
    uint64_t now = monotonic_us();
    double dx = 0.0, dy = 0.0;
    float sens = 1.0f;
    int invert_y = 0;
    uint64_t feed_us = 0;

    {
        std::lock_guard<std::mutex> lock(g_mouse_mutex);
        g_last_hook_us = now;
        dx = g_pending_dx;
        dy = g_pending_dy;
        g_pending_dx = 0.0;
        g_pending_dy = 0.0;
        sens = g_sensitivity;
        invert_y = g_invert_y;
        feed_us = g_last_feed_us;
    }

    if (out_raw_dx) *out_raw_dx = dx;
    if (out_raw_dy) *out_raw_dy = dy;

    if ((dx == 0.0 && dy == 0.0) || (feed_us != 0 && now >= feed_us && (now - feed_us > kActiveWindowUs))) {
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

// Ownership comes from host input state (captured mouse & no physical right-stick /
// arrow-look input), NOT cam+0x25c/0x260 because Luna Engine mixes A/D movement
// (0x5404c1eb) into cam+0x25c during normal exploration.
static bool mouse_owns_cam3p(void) {
    std::lock_guard<std::mutex> lock(g_mouse_mutex);
    if (!g_mouse_captured || g_pad_look_active || g_last_feed_us == 0) return false;
    uint64_t now = monotonic_us();
    return (now >= g_last_feed_us) ? (now - g_last_feed_us < 2000000u) : true;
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

static bool create_hook(unsigned char *target, const uint8_t *expected_prologue,
                        void *hook_fn, void **orig_trampoline,
                        uint8_t *tramp_buf, size_t *tramp_used, size_t tramp_cap) {
    if (memcmp(target, expected_prologue, 6) != 0) {
        fprintf(stderr,
                "[MouseCam] Warning: prologue mismatch at %p, expected: %02x %02x %02x %02x %02x %02x, got: %02x %02x %02x %02x %02x %02x\n",
                target,
                expected_prologue[0], expected_prologue[1], expected_prologue[2],
                expected_prologue[3], expected_prologue[4], expected_prologue[5],
                target[0], target[1], target[2], target[3], target[4], target[5]);
        return false;
    }

    if (*tramp_used + 48 > tramp_cap) {
        fprintf(stderr, "[MouseCam] Error: trampoline buffer exhausted!\n");
        return false;
    }

    uint8_t *relay = tramp_buf + *tramp_used;
    *tramp_used += 16;
    relay[0] = 0xff; relay[1] = 0x25;
    relay[2] = 0x00; relay[3] = 0x00; relay[4] = 0x00; relay[5] = 0x00;
    *(uint64_t *)(relay + 6) = (uint64_t)(uintptr_t)hook_fn;

    uint8_t *tramp = tramp_buf + *tramp_used;
    *tramp_used += 24;
    memcpy(tramp, expected_prologue, 6);
    tramp[6] = 0xff; tramp[7] = 0x25;
    tramp[8] = 0x00; tramp[9] = 0x00; tramp[10] = 0x00; tramp[11] = 0x00;
    *(uint64_t *)(tramp + 12) = (uint64_t)(uintptr_t)(target + 6);
    *orig_trampoline = (void *)tramp;

    int64_t rel64 = (int64_t)(uintptr_t)relay - (int64_t)(uintptr_t)(target + 5);
    if (rel64 < -0x7fffffffLL || rel64 > 0x7fffffffLL) {
        fprintf(stderr, "[MouseCam] Error: relay out of 32-bit jump range!\n");
        return false;
    }

    target[0] = 0xe9;
    int32_t rel32 = (int32_t)rel64;
    memcpy(target + 1, &rel32, 4);
    target[5] = 0x90;

    return true;
}

} // namespace

extern "C" {

void runtime_mouse_camera_install(unsigned char *image, size_t size, void *tramp_buf, size_t tramp_cap) {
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

    size_t tramp_used = 0;
    uint8_t *tramp_bytes = (uint8_t *)tramp_buf;

    if (kOffset_Cam3P_Update + 16 > size ||
        kOffset_Cam3P_Integrate + 16 > size ||
        kOffset_Cam3P_AutoFollow + 16 > size ||
        kOffset_Cam3P_Matrix + 16 > size ||
        kOffset_Cam3P_FollowModifier + 16 > size ||
        kOffset_Cam3P_WallSteer + 16 > size ||
        kOffset_Cam1P_ReadInput + 16 > size) {
        fprintf(stderr, "[MouseCam] Image too small for camera offsets.\n");
        return;
    }

    if (!create_hook(image + kOffset_Cam3P_Integrate, kExpected_Cam3P_Integrate,
                     (void *)Hook_Cam3P_Integrate, (void **)&orig_Cam3P_Integrate,
                     tramp_bytes, &tramp_used, tramp_cap)) {
        return;
    }
    bool ok_upd  = create_hook(image + kOffset_Cam3P_Update, kExpected_Cam3P_Update,
                               (void *)Hook_Cam3P_Update, (void **)&orig_Cam3P_Update,
                               tramp_bytes, &tramp_used, tramp_cap);
    bool ok_mat  = create_hook(image + kOffset_Cam3P_Matrix, kExpected_Cam3P_Matrix,
                               (void *)Hook_Cam3P_Matrix, (void **)&orig_Cam3P_Matrix,
                               tramp_bytes, &tramp_used, tramp_cap);
    bool ok_auto = create_hook(image + kOffset_Cam3P_AutoFollow, kExpected_Cam3P_AutoFollow,
                               (void *)Hook_Cam3P_AutoFollow, (void **)&orig_Cam3P_AutoFollow,
                               tramp_bytes, &tramp_used, tramp_cap);
    bool ok_mod  = create_hook(image + kOffset_Cam3P_FollowModifier, kExpected_Cam3P_FollowModifier,
                               (void *)Hook_Cam3P_FollowModifier, (void **)&orig_Cam3P_FollowModifier,
                               tramp_bytes, &tramp_used, tramp_cap);
    bool ok_wall = create_hook(image + kOffset_Cam3P_WallSteer, kExpected_Cam3P_WallSteer,
                               (void *)Hook_Cam3P_WallSteer, (void **)&orig_Cam3P_WallSteer,
                               tramp_bytes, &tramp_used, tramp_cap);
    bool ok_1p   = create_hook(image + kOffset_Cam1P_ReadInput, kExpected_Cam1P_ReadInput,
                               (void *)Hook_Cam1P_ReadInput, (void **)&orig_Cam1P_ReadInput,
                               tramp_bytes, &tramp_used, tramp_cap);

    g_installed = true;
    printf("[MouseCam] Driver installed: Int=1 Upd=%d Mat=%d Auto=%d Mod=%d Wall=%d Cam1P=%d (auto_suppress=%d, debug=%d, scale=%.5f, tramp=%zu/%zu)\n",
           ok_upd ? 1 : 0, ok_mat ? 1 : 0, ok_auto ? 1 : 0, ok_mod ? 1 : 0, ok_wall ? 1 : 0, ok_1p ? 1 : 0,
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
