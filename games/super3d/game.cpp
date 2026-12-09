// Super Mario 3D World + Bowser's Fury (010028600EBDA000, 1.0.0 / 1.2.1): game-specific hooks for Super3D.
//
// High-FPS support (90 / 120 / 144 / 240 FPS) without changing game speed or physics:
// SM3DW's EAD Tokyo `al::` / `sead::` engine is fixed-timestep 60 Hz. Rather than speeding up the
// simulation, we decouple logic from rendering using a 60 Hz fixed-timestep accumulator:
//   - Game simulation (`GameSystem::movement`) and controller polling (`sead::ControllerMgr::calc`)
//     run at exact 60 Hz so gravity, jump arcs, timers, enemies, and audio remain 100% original.
//   - Rendering (`procDraw_` / `drawMain`) runs at the chosen FPS cap (90/120/144/240 Hz), replaying
//     `al::LiveActorKit`'s per-frame graphics bookkeeping on draw-only frames.
//   - Camera (`sead::LookAtCamera`) and 3D model skeletons (`nn::g3d::SkeletonObj` world matrices)
//     are linearly interpolated between the previous and current 60 Hz logic ticks by `alpha`, and
//     restored immediately after rendering so game logic never observes interpolated values.
#include <nx/game.h>
#include <nx/gamelib.h>
#include <nx/module.h>
#include <nx/runtime.h>
#include "overlay/overlay.h"
#include "platform.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace nx {

namespace nvn {
int frame_cap();
void wait_submits_so_far(int site);
void wait_submits_before_last(int site);
}

namespace {

struct GameOffsets {
    const char* version;
    uint64_t proc_frame;
    uint64_t controller_mgr_calc;
    uint64_t game_system_movement;
    uint64_t model_drawer_draws[11];
    uint64_t live_actor_kit_clear_graphics;
    uint64_t live_actor_kit_update_graphics;
    uint64_t live_actor_kit_pre_draw_graphics;
    uint64_t model_calc_skeleton;
    uint64_t model_calc_shape;
    uint64_t camera_lerp_ro;
    uint64_t camera_speed_ro;
    uint64_t bf_camera_speed_ro;
    uint64_t wiiu_physics_bss;
    uint64_t stick_snap_11_ro;
    uint64_t stick_snap_18_ro;
    uint64_t player_actor_movement;
    uint64_t proj_set;
    uint64_t proj_update;
    uint64_t camera_director_execute;
    uint64_t timer_nrv_countdown;
    uint64_t player_data_get_life;
    uint64_t player_data_add_life;
};

constexpr GameOffsets kOffsets100 = {
    "1.0.0",
    0x964e80,
    0x72fff0,
    0x412f00,
    {0x86ead0, 0x870a20, 0x870d00, 0x870fe0, 0x871180, 0x8717c0, 0x871c60, 0x872180, 0x8724e0, 0x9755b0, 0x975ba0},
    0x82c080,
    0x82c090,
    0x82c0e0,
    0x6d4e50,
    0x6d5000,
    0xd9fb08,
    0x1070218,
    0xda0220,
    0x1a09d98,
    0xd9ec24,
    0xd9ee80,
    0x89e80,
    0x9979a0,
    0x997730,
    0x9140f0,
    0x19ac20,
    0x40bf80,
    0x40bfa0,
};

constexpr GameOffsets kOffsets122 = {
    "1.2.2",
    0x96bd40,
    0x735e40,
    0x418930,
    {0x874c10, 0x876b60, 0x876e40, 0x877120, 0x8772c0, 0x877900, 0x877d40, 0x878260, 0x8785c0, 0x97c4a0, 0x97ca90},
    0x831fa0,
    0x831fb0,
    0x832000,
    0x6dac70,
    0x6dae20,
    0xda7468,
    0x1077b84,
    0xda7b9c,
    0x1a11ee8,
    0xda657c,
    0xda67d8,
    0x8a810,
    0x99e960,
    0x99e6f0,
    0x91a960,
    0x19cd40,
    0x411980,
    0x4119a0,
};

const GameOffsets* g_off = &kOffsets100;

constexpr uint64_t kTickNs = 16'666'667ull;  // 60 Hz logic tick
constexpr float kTeleportDistSq = 1000.0f * 1000.0f;  // 10 m in SM3DW world units (100 units = 1 m)
constexpr float kCameraCutMinDot = 0.8660254f;        // cos(30 deg)

uint64_t g_main_base = 0;
Fn g_orig_proc_frame = nullptr;
Fn g_orig_controller_calc = nullptr;
Fn g_orig_game_system_movement = nullptr;
Fn g_orig_player_actor_movement = nullptr;
Fn g_orig_camera_director_execute = nullptr;
Fn g_orig_angle_ctrl_update = nullptr;
uint64_t g_last_angle_ctrl_ns = 0;
Fn g_orig_timer_nrv_countdown = nullptr;
Fn g_orig_player_data_get_life = nullptr;
Fn g_orig_player_data_add_life = nullptr;
Fn g_orig_get_green_star_num = nullptr;
Fn g_orig_calc_total_green_star_num = nullptr;
Fn g_orig_player_try_damage = nullptr;
Fn g_orig_player_damage_flag_set = nullptr;
Fn g_orig_player_is_damage_invalid = nullptr;
Fn g_orig_rs_player_damage_invalid = nullptr;
Fn g_orig_rs_sensor_damage_invalid = nullptr;
uint64_t g_dmg_blink_lr = 0;
Fn g_orig_model_drawer_draws[11]{};
Fn g_fn_clear_graphics = nullptr;
Fn g_fn_update_graphics = nullptr;
Fn g_fn_pre_draw_graphics = nullptr;
Fn g_fn_model_calc_skeleton = nullptr;
Fn g_fn_model_calc_shape = nullptr;
Fn g_fn_proj_set = nullptr;
Fn g_fn_proj_update = nullptr;

bool g_hooks_installed = false;
bool g_run_calc = true;
int g_ticks_this_frame = 1;
float g_alpha = 1.0f;
uint32_t g_logic_tick = 1;
uint64_t g_last_scene = 0;
uint64_t g_last_ticked_kit = 0;
bool g_interp_was_enabled = false;

uint64_t g_prev_ns = 0;
uint64_t g_accum_ns = 0;

uint64_t g_report_ns = 0;
uint64_t g_report_frames = 0;
uint64_t g_report_ticks = 0;

// ---- Math & Camera Interpolation ----------------------------------------------------------------

struct Vec3 {
    float x, y, z;
};

static inline Vec3 vsub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static inline float vdot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline Vec3 vcross(Vec3 a, Vec3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
static inline Vec3 vnorm(Vec3 v) {
    const float len = std::sqrt(vdot(v, v));
    return len > 1e-6f ? Vec3{v.x / len, v.y / len, v.z / len} : v;
}
static inline Vec3 vlerp(Vec3 a, Vec3 b, float t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
}

// sead::LookAtCamera layout:
//   +0x00: vtable*
//   +0x08: float matrix[3][4] (row-major 3x4 view matrix)
//   +0x38: Vec3 pos
//   +0x44: Vec3 at
//   +0x50: Vec3 up
struct CameraSlot {
    uint64_t cam_addr = 0;
    bool valid = false;
    bool applied = false;
    Vec3 prev_pos{}, prev_at{}, prev_up{};
    Vec3 curr_pos{}, curr_at{}, curr_up{};
    uint8_t saved_state[0x5c - 0x08]{};
};

CameraSlot g_cam_slots[2];

void write_lookat_matrix(uint64_t cam_addr, Vec3 pos, Vec3 at, Vec3 up) {
    const Vec3 z = vnorm(vsub(pos, at));
    const Vec3 x = vnorm(vcross(up, z));
    const Vec3 y = vcross(z, x);
    float m[3][4] = {
        {x.x, x.y, x.z, -vdot(x, pos)},
        {y.x, y.y, y.z, -vdot(y, pos)},
        {z.x, z.y, z.z, -vdot(z, pos)},
    };
    std::memcpy(reinterpret_cast<void*>(cam_addr + 0x08), m, sizeof m);
    std::memcpy(reinterpret_cast<void*>(cam_addr + 0x38), &pos, sizeof pos);
    std::memcpy(reinterpret_cast<void*>(cam_addr + 0x44), &at, sizeof at);
    std::memcpy(reinterpret_cast<void*>(cam_addr + 0x50), &up, sizeof up);
}

void camera_restore() {
    for (CameraSlot& s : g_cam_slots) {
        if (s.applied && s.cam_addr) {
            std::memcpy(reinterpret_cast<void*>(s.cam_addr + 0x08), s.saved_state, sizeof s.saved_state);
            s.applied = false;
        }
    }
}

void camera_reset() {
    camera_restore();
    for (CameraSlot& s : g_cam_slots) s = CameraSlot{};
}

uint64_t get_scene_camera_info(uint64_t kit) {
    if (!kit) return 0;
    const uint64_t cam_dir = ld<uint64_t>(kit + 0x28);
    return cam_dir ? ld<uint64_t>(cam_dir + 0x28) : 0;
}

void camera_capture(uint64_t kit) {
    const uint64_t info = get_scene_camera_info(kit);
    if (!info) return;
    for (int i = 0; i < 2; ++i) {
        const uint64_t cam = ld<uint64_t>(info + 0x20 + uint64_t(i) * 8);
        CameraSlot& s = g_cam_slots[i];
        if (!cam) {
            s = CameraSlot{};
            continue;
        }
        Vec3 pos, at, up;
        std::memcpy(&pos, reinterpret_cast<const void*>(cam + 0x38), sizeof pos);
        std::memcpy(&at, reinterpret_cast<const void*>(cam + 0x44), sizeof at);
        std::memcpy(&up, reinterpret_cast<const void*>(cam + 0x50), sizeof up);

        if (s.valid && s.cam_addr == cam) {
            s.prev_pos = s.curr_pos;
            s.prev_at = s.curr_at;
            s.prev_up = s.curr_up;
        } else {
            s.prev_pos = pos;
            s.prev_at = at;
            s.prev_up = up;
        }
        s.cam_addr = cam;
        s.curr_pos = pos;
        s.curr_at = at;
        s.curr_up = up;
        s.valid = true;
    }
}

void camera_apply(uint64_t kit, float alpha) {
    if (alpha >= 0.999f) return;
    const uint64_t info = get_scene_camera_info(kit);
    if (!info) return;
    for (int i = 0; i < 2; ++i) {
        const uint64_t cam = ld<uint64_t>(info + 0x20 + uint64_t(i) * 8);
        CameraSlot& s = g_cam_slots[i];
        if (!cam || !s.valid || s.cam_addr != cam) continue;

        // Detect camera cut / warp: snap instead of interpolating across a discontinuity.
        const Vec3 dp = vsub(s.curr_pos, s.prev_pos);
        if (vdot(dp, dp) > kTeleportDistSq) continue;
        const Vec3 dir_prev = vnorm(vsub(s.prev_at, s.prev_pos));
        const Vec3 dir_curr = vnorm(vsub(s.curr_at, s.curr_pos));
        if (vdot(dir_prev, dir_curr) < kCameraCutMinDot) continue;

        if (!s.applied) {
            std::memcpy(s.saved_state, reinterpret_cast<const void*>(cam + 0x08), sizeof s.saved_state);
            s.applied = true;
        }
        const Vec3 pos = vlerp(s.prev_pos, s.curr_pos, alpha);
        const Vec3 at = vlerp(s.prev_at, s.curr_at, alpha);
        const Vec3 up = vnorm(vlerp(s.prev_up, s.curr_up, alpha));
        write_lookat_matrix(cam, pos, at, up);
    }
}

// ---- 3D Skeleton / Model Interpolation ----------------------------------------------------------

struct SkelHistory {
    uint32_t tick = 0;
    uint32_t blended_frame = 0;
    uint32_t bones = 0;
    bool has_prev = false;
    bool moving = false;
    bool applied = false;
    uint64_t world_addr = 0;
    std::vector<float> prev;
    std::vector<float> curr;
    std::vector<float> saved;
};

std::unordered_map<uint64_t, SkelHistory> g_skel_history;
std::vector<SkelHistory*> g_blended_skels;
uint32_t g_render_frame = 1;
uint64_t g_prof_move_ns = 0;
uint64_t g_prof_draw_ns = 0;
uint64_t g_prof_interp_ns = 0;

void models_restore() {
    for (SkelHistory* h : g_blended_skels) {
        if (h->applied && h->world_addr) {
            std::memcpy(reinterpret_cast<void*>(h->world_addr), h->saved.data(), h->saved.size() * sizeof(float));
            h->applied = false;
        }
    }
    g_blended_skels.clear();
}

void models_reset() {
    models_restore();
    g_skel_history.clear();
}

void interpolate_model_keeper(CPU& c, uint64_t keeper, int32_t draw_buf_idx) {
    if (!keeper) return;
    const uint64_t ctrl = ld<uint64_t>(keeper + 0x18);
    if (!ctrl) return;
    const uint64_t model_obj = ld<uint64_t>(ctrl + 0x08);
    const uint64_t buf_idx_ptr = ld<uint64_t>(ctrl + 0x38);
    if (!model_obj || !buf_idx_ptr) return;
    const uint64_t skel = ld<uint64_t>(model_obj + 0x38);
    if (!skel) return;
    const uint64_t res_skel = ld<uint64_t>(skel);
    const uint64_t world_addr = ld<uint64_t>(skel + 0x20);
    if (!res_skel || !world_addr) return;
    const uint32_t bones = ld<uint16_t>(res_skel + 0x38);
    if (bones == 0 || bones > 512) return;

    const size_t floats = size_t(bones) * 16;
    const float* world = reinterpret_cast<const float*>(world_addr);
    SkelHistory& h = g_skel_history[skel];
    if (h.tick == g_logic_tick && (!h.moving || h.blended_frame == g_render_frame)) return;

    if (h.tick != g_logic_tick) {
        const uint32_t step = uint32_t(std::max(1, g_ticks_this_frame));
        const bool continuous = (h.tick != 0 && h.tick < g_logic_tick && h.tick + step >= g_logic_tick && h.bones == bones);
        if (h.bones != bones) {
            h.prev.resize(floats);
            h.curr.resize(floats);
            h.saved.resize(floats);
            h.bones = bones;
        }
        if (continuous) {
            h.prev.swap(h.curr);
        }
        std::memcpy(h.curr.data(), world, floats * sizeof(float));
        if (!continuous) {
            std::memcpy(h.prev.data(), world, floats * sizeof(float));
            h.has_prev = false;
        } else {
            // Root bone translation is column 3 (indices 12, 13, 14).
            const float dx = h.curr[12] - h.prev[12];
            const float dy = h.curr[13] - h.prev[13];
            const float dz = h.curr[14] - h.prev[14];
            h.has_prev = (dx * dx + dy * dy + dz * dz) <= kTeleportDistSq;
            bool changed = false;
            if (h.has_prev && std::memcmp(h.prev.data(), h.curr.data(), floats * sizeof(float)) != 0) {
                const float* p = h.prev.data();
                const float* q = h.curr.data();
                for (size_t k = 0; k < floats; ++k) {
                    if (std::fabs(q[k] - p[k]) > 1e-5f) { changed = true; break; }
                }
            }
            h.moving = changed;
        }
        if (!continuous) h.moving = false;
        h.tick = g_logic_tick;
    }

    if (h.moving && h.blended_frame != g_render_frame) {
        const float a = std::clamp(g_alpha, 0.0f, 1.0f);
        if (a < 0.999f) {
            float* dst = reinterpret_cast<float*>(world_addr);
            if (!h.applied) {
                std::memcpy(h.saved.data(), dst, floats * sizeof(float));
                h.world_addr = world_addr;
                h.applied = true;
                g_blended_skels.push_back(&h);
            }
            const float* p = h.prev.data();
            const float* q = h.curr.data();
            for (size_t k = 0; k < floats; ++k) dst[k] = p[k] + (q[k] - p[k]) * a;
        }

        const uint32_t calc_idx = ld<uint32_t>(buf_idx_ptr);
        const uint32_t target_idx = draw_buf_idx >= 0 ? uint32_t(draw_buf_idx) : calc_idx;
        if (a < 0.999f || target_idx != calc_idx) {
            c.x[0] = model_obj;
            c.x[1] = target_idx;
            g_fn_model_calc_skeleton(c);
            c.x[0] = model_obj;
            c.x[1] = target_idx;
            g_fn_model_calc_shape(c);
            if (a < 0.999f && target_idx != calc_idx) {
                c.x[0] = model_obj;
                c.x[1] = calc_idx;
                g_fn_model_calc_skeleton(c);
                c.x[0] = model_obj;
                c.x[1] = calc_idx;
                g_fn_model_calc_shape(c);
            }
        }
        h.blended_frame = g_render_frame;
    }
}

void interpolate_model_drawer(CPU& c, uint64_t drawer) {
    if (!drawer || ld<int32_t>(drawer + 0x24) <= 0) return;

    const int cap = nvn::frame_cap();
    static const bool env_on = [] {
        const char* e = std::getenv("NX_SM3DW_HIGH_FPS");
        return !(e && e[0] == '0');
    }();
    if (!env_on || !plat::high_fps_interp() || cap <= 60 || !g_fn_model_calc_skeleton || !g_fn_model_calc_shape) {
        return;
    }

    int32_t draw_buf_idx = -1;
    const uint64_t gfx_info = ld<uint64_t>(drawer + 0x18);
    const uint64_t view_holder = gfx_info ? ld<uint64_t>(gfx_info + 0xb8) : 0;
    const uint64_t draw_ctx = view_holder ? ld<uint64_t>(view_holder + 0x10) : 0;
    if (draw_ctx) draw_buf_idx = ld<int32_t>(draw_ctx + 0xb0);

    // al::ModelDrawer layout:
    //   drawer + 0x24 -> int32_t m_cnt, + 0x28 -> ModelKeeper** items
    //   drawer + 0x30 -> ModelGroupArray { int32_t count; pad; ModelGroup** items; }
    //   ModelGroup + 0x48 -> int32_t modelCount, + 0x50 -> ModelKeeper** items
    const uint64_t t_interp0 = plat::monotonic_ns();
    const uint64_t saved_x0 = c.x[0], saved_x1 = c.x[1];

    const int32_t direct_cnt = ld<int32_t>(drawer + 0x24);
    const uint64_t direct_items = ld<uint64_t>(drawer + 0x28);
    if (direct_cnt > 0 && direct_cnt <= 4096 && direct_items) {
        for (int32_t m = 0; m < direct_cnt; ++m) {
            interpolate_model_keeper(c, ld<uint64_t>(direct_items + uint64_t(m) * 8), draw_buf_idx);
        }
    }

    const uint64_t grp_arr = ld<uint64_t>(drawer + 0x30);
    const int32_t grp_cnt = grp_arr ? ld<int32_t>(grp_arr) : 0;
    const uint64_t grp_items = grp_arr ? ld<uint64_t>(grp_arr + 8) : 0;

    if (grp_cnt > 0 && grp_cnt <= 256 && grp_items) {
        for (int32_t g = 0; g < grp_cnt; ++g) {
            const uint64_t grp = ld<uint64_t>(grp_items + uint64_t(g) * 8);
            if (!grp) continue;
            const int32_t m_cnt = ld<int32_t>(grp + 0x48);
            const uint64_t m_items = ld<uint64_t>(grp + 0x50);
            if (m_cnt <= 0 || m_cnt > 4096 || !m_items) continue;

            for (int32_t m = 0; m < m_cnt; ++m) {
                interpolate_model_keeper(c, ld<uint64_t>(m_items + uint64_t(m) * 8), draw_buf_idx);
            }
        }
    }
    c.x[0] = saved_x0;
    c.x[1] = saved_x1;
    g_prof_interp_ns += plat::monotonic_ns() - t_interp0;
}

template <size_t I>
void hook_model_drawer_draw(CPU& c) {
    interpolate_model_drawer(c, c.x[0]);
    if (g_orig_model_drawer_draws[I]) g_orig_model_drawer_draws[I](c);
}

constexpr Fn kModelDrawerHooks[] = {
    &hook_model_drawer_draw<0>, &hook_model_drawer_draw<1>, &hook_model_drawer_draw<2>,
    &hook_model_drawer_draw<3>, &hook_model_drawer_draw<4>, &hook_model_drawer_draw<5>,
    &hook_model_drawer_draw<6>, &hook_model_drawer_draw<7>, &hook_model_drawer_draw<8>,
    &hook_model_drawer_draw<9>, &hook_model_drawer_draw<10>,
};

// ---- Core 60 Hz Fixed-Timestep Loop Hooks -------------------------------------------------------

bool high_fps_interp_enabled() {
    return plat::high_fps_interp() && nvn::frame_cap() > 60;
}

void hook_proc_frame(CPU& c) {
    const uint64_t now = plat::monotonic_ns();
    if (!high_fps_interp_enabled()) {
        if (g_interp_was_enabled) {
            camera_reset();
            models_reset();
            g_last_ticked_kit = 0;
            g_interp_was_enabled = false;
        }
        g_run_calc = true;
        g_alpha = 1.0f;
        int ticks = 1;
        const bool ff = plat::fast_forward();
        if (ff || nvn::frame_cap() <= 60) {
            if (!g_prev_ns) {
                g_prev_ns = now;
                g_accum_ns = 0;
            } else {
                uint64_t dt = now > g_prev_ns ? now - g_prev_ns : 0;
                g_prev_ns = now;
                if (dt > 100'000'000ull) dt = 2 * kTickNs;
                if (ff) dt *= 4;
                g_accum_ns += dt;
                ticks = 0;
                const int max_ticks = ff ? 8 : 3;
                while (g_accum_ns >= kTickNs && ticks < max_ticks) {
                    g_accum_ns -= kTickNs;
                    ++ticks;
                }
                if (ticks == 0) {
                    ticks = 1;
                    g_accum_ns = 0;
                }
                if (g_accum_ns >= kTickNs) g_accum_ns = kTickNs - 1;
            }
        }
        g_ticks_this_frame = ticks;
        ++g_render_frame;
        const uint64_t t_proc0 = plat::monotonic_ns();
        g_orig_proc_frame(c);
        g_prof_draw_ns += plat::monotonic_ns() - t_proc0;

        static uint64_t speed_ns_low = 0;
        static uint32_t speed_ticks_low = 0;
        if (!speed_ns_low) speed_ns_low = now;
        speed_ticks_low += uint32_t(g_ticks_this_frame);
        if (now - speed_ns_low >= 1'000'000'000ull) {
            const double sec = double(now - speed_ns_low) / 1e9;
            plat::overlay_game_speed(double(speed_ticks_low) / sec / 60.0 * 100.0);
            speed_ns_low = now;
            speed_ticks_low = 0;
        }
        return;
    }
    g_interp_was_enabled = true;

    if (!g_prev_ns) {
        g_prev_ns = now;
        g_report_ns = now;
        g_run_calc = true;
        g_alpha = 1.0f;
    } else {
        uint64_t dt = now > g_prev_ns ? now - g_prev_ns : 0;
        g_prev_ns = now;
        // Clamp large hitches/pauses so we never burst too many ticks or corrupt the accumulator.
        if (dt > 100'000'000ull) dt = kTickNs;
        const bool ff = plat::fast_forward();
        if (ff) dt *= 4;
        g_accum_ns += dt;
        int ticks = 0;
        const int max_ticks = ff ? 8 : 3;
        while (g_accum_ns >= kTickNs && ticks < max_ticks) {
            g_accum_ns -= kTickNs;
            ++ticks;
        }
        if (g_accum_ns >= 2 * kTickNs) g_accum_ns = kTickNs;
        if (ticks > 0) {
            g_run_calc = true;
            g_ticks_this_frame = ticks;
            g_logic_tick += uint32_t(ticks);
        } else {
            g_run_calc = false;
            g_ticks_this_frame = 0;
        }
        g_alpha = float(double(g_accum_ns) / double(kTickNs));
    }

    ++g_render_frame;
    const uint64_t t_proc0 = plat::monotonic_ns();
    g_orig_proc_frame(c);
    g_prof_draw_ns += plat::monotonic_ns() - t_proc0;

    ++g_report_frames;
    g_report_ticks += uint64_t(g_ticks_this_frame);
    static uint64_t speed_ns = 0;
    static uint32_t speed_ticks = 0;
    if (!speed_ns) speed_ns = now;
    speed_ticks += uint32_t(g_ticks_this_frame);
    if (now - speed_ns >= 1'000'000'000ull) {
        const double sec = double(now - speed_ns) / 1e9;
        plat::overlay_game_speed(double(speed_ticks) / sec / 60.0 * 100.0);
        speed_ns = now;
        speed_ticks = 0;
    }
    if (now - g_report_ns >= 5'000'000'000ull) {
        const double sec = double(now - g_report_ns) / 1e9;
        const double render_fps = double(g_report_frames) / sec;
        const double logic_hz = double(g_report_ticks) / sec;
        log("sm3dw: high-fps render=%.1f fps, logic=%.1f Hz (cap=%d, proc=%.2fms, move=%.2fms, interp=%.2fms)",
            render_fps, logic_hz, nvn::frame_cap(),
            g_report_frames ? double(g_prof_draw_ns) / 1e6 / double(g_report_frames) : 0.0,
            g_report_ticks ? double(g_prof_move_ns) / 1e6 / double(g_report_ticks) : 0.0,
            g_report_frames ? double(g_prof_interp_ns) / 1e6 / double(g_report_frames) : 0.0);
        static const bool prof_guest = std::getenv("NX_PROFILE_GUEST") != nullptr;
        if (prof_guest && g_report_frames) {
            extern uint64_t g_prof_wait_ns, g_prof_predraw_ns;
            log("sm3dw: profile wait=%.2fms, predraw=%.2fms, guest_draw=%.2fms",
                double(g_prof_wait_ns) / 1e6 / double(g_report_frames),
                double(g_prof_predraw_ns) / 1e6 / double(g_report_frames),
                double(g_prof_draw_ns - std::min(g_prof_draw_ns, g_prof_wait_ns + g_prof_predraw_ns)) / 1e6 / double(g_report_frames));
            g_prof_wait_ns = 0;
            g_prof_predraw_ns = 0;
        }
        g_prof_draw_ns = 0;
        g_prof_move_ns = 0;
        g_prof_interp_ns = 0;
        g_report_ns = now;
        g_report_frames = 0;
        g_report_ticks = 0;
    }
}

void hook_controller_calc(CPU& c) {
    if (g_run_calc) g_orig_controller_calc(c);
}

uint64_t g_prof_wait_ns = 0;
uint64_t g_prof_predraw_ns = 0;

void run_pre_draw_graphics(CPU& c, uint64_t kit) {
    if (!g_fn_pre_draw_graphics || !kit) return;
    static const bool prof_guest = std::getenv("NX_PROFILE_GUEST") != nullptr;
    const uint64_t t0 = prof_guest ? plat::monotonic_ns() : 0;
    const uint64_t gfx = ld<uint64_t>(kit + 0x20);
    const uint64_t light_keeper = gfx ? ld<uint64_t>(gfx + 0xb8) : 0;
    const uint64_t light_impl = light_keeper ? ld<uint64_t>(light_keeper + 0x8) : 0;
    const uint32_t saved_light_idx = light_impl ? ld<uint32_t>(light_impl + 0x174c) : 0;

    const uint64_t saved_x0 = c.x[0];
    c.x[0] = kit;
    g_fn_pre_draw_graphics(c);
    c.x[0] = saved_x0;

    if (light_impl) st<uint32_t>(light_impl + 0x174c, saved_light_idx);
    if (prof_guest) g_prof_predraw_ns += plat::monotonic_ns() - t0;
}

void apply_direct_mouse_camera(uint64_t ctrl) {
    int dx = 0, dy = 0;
    float sens = 1.0f;
    auto valid_guest_ptr = [](uint64_t p) { return p >= 0x4000000000ull && p < 0x8000000000ull && (p & 3) == 0; };
    if (!valid_guest_ptr(ctrl) || !plat::take_mouse_camera_delta(dx, dy, sens)) return;

    static uint64_t s_last_log_ns = 0;
    const uint64_t now_ns = plat::monotonic_ns();
    const bool do_log = (now_ns - s_last_log_ns) >= 500'000'000ull;

    const uint8_t ctrl_69 = ld<uint8_t>(ctrl + 0x69);
    if (ctrl_69 != 0) {
        if (do_log) {
            s_last_log_ns = now_ns;
            log("sm3dw: mouse camdx=%d dy=%d skip c69=%u", dx, dy, ctrl_69);
        }
        return;
    }

    // Respect the game's camera inversion flags (ptr to uint8_t at +0x70 = H, +0x78 = V).
    const uint64_t inv_h_ptr = ld<uint64_t>(ctrl + 0x70);
    const uint64_t inv_v_ptr = ld<uint64_t>(ctrl + 0x78);
    if (!valid_guest_ptr(inv_h_ptr) || !valid_guest_ptr(inv_v_ptr)) {
        if (do_log) {
            s_last_log_ns = now_ns;
            log("sm3dw: mouse camdx=%d dy=%d inv_h=%llx inv_v=%llx",
                dx, dy, (unsigned long long)inv_h_ptr, (unsigned long long)inv_v_ptr);
        }
        return;
    }
    const float inv_h = (ld<uint8_t>(inv_h_ptr) != 0) ? -1.0f : 1.0f;
    const float inv_v = (ld<uint8_t>(inv_v_ptr) != 0) ? -1.0f : 1.0f;

    // Direct 1:1 degrees per raw mouse count (0.18 deg/count @ 100%).
    constexpr float kDegPerCount = 0.18f;
    const float d_yaw = -float(dx) * kDegPerCount * sens * inv_h;
    const float d_pitch = float(dy) * kDegPerCount * sens * inv_v;

    const float v_step = ld<float>(ctrl + 0x38);
    const float h_min = ld<float>(ctrl + 0x30);
    const float h_max = ld<float>(ctrl + 0x34);
    const float h_step = ld<float>(ctrl + 0x3c);

    float target_v = ld<float>(ctrl + 0x48) + d_pitch;
    if (v_step > 0.0f) target_v = std::clamp(target_v, -v_step, v_step);

    float target_h = ld<float>(ctrl + 0x4c) + d_yaw;
    const float h_lo = std::max(h_min, -h_step);
    const float h_hi = std::min(h_max, h_step);
    if (h_lo < h_hi) target_h = std::clamp(target_h, h_lo, h_hi);

    // Update both target (+0x48/+0x4c) and current (+0x20/+0x24) so the 0.10 lerp has zero lag.
    st<float>(ctrl + 0x48, target_v);
    st<float>(ctrl + 0x20, target_v);
    st<float>(ctrl + 0x4c, target_h);
    st<float>(ctrl + 0x24, target_h);

    if (do_log) {
        s_last_log_ns = now_ns;
        log("sm3dw: mouse dx=%d dy=%d sens=%.2f v=%.2f (step=%.1f) h=%.2f (lo=%.1f hi=%.1f)",
            dx, dy, sens, target_v, v_step, target_h, h_lo, h_hi);
    }
}

void apply_camera_sensitivity() {
    if (!g_main_base || !g_off || !g_off->camera_speed_ro) return;
    const int pct = overlay::camera_sensitivity();
    static int s_last_pct = -1;
    if (s_last_pct == pct) return;
    s_last_pct = pct;
    const float mult = (pct <= 100) ? (float(pct) / 100.0f) : (1.0f + float(pct - 100) * 0.03f);
    const float fast[5] = {1.76f * mult, 2.88f * mult, 4.00f * mult, 5.08f * mult, 6.20f * mult};
    const float bf_fast[3] = {1.30f * mult, 1.80f * mult, 2.30f * mult};
#ifdef _WIN32
    DWORD old_prot = 0;
    VirtualProtect(reinterpret_cast<void*>(g_main_base + g_off->camera_speed_ro), 40, PAGE_READWRITE, &old_prot);
    if (g_off->bf_camera_speed_ro) {
        VirtualProtect(reinterpret_cast<void*>(g_main_base + g_off->bf_camera_speed_ro), 12, PAGE_READWRITE, &old_prot);
    }
#endif
    for (size_t i = 0; i < 5; ++i) {
        st<float>(g_main_base + g_off->camera_speed_ro + i * 4, fast[i]);
        st<float>(g_main_base + g_off->camera_speed_ro + 20 + i * 4, fast[i]);
    }
    if (g_off->bf_camera_speed_ro) {
        for (size_t i = 0; i < 3; ++i) {
            st<float>(g_main_base + g_off->bf_camera_speed_ro + i * 4, bf_fast[i]);
        }
    }
    log("sm3dw: camera_sensitivity=%d%% (mult=%.2f, bf=%.2f, s2=%.2f)", pct, mult, bf_fast[1], fast[2]);
}

uint64_t g_bf_cam = 0;
std::vector<uint64_t> g_bf_cams_active;
std::vector<uint64_t> g_bf_cams_calced;
float g_bf_pending_dyaw = 0.0f;
float g_bf_pending_dpitch = 0.0f;

void apply_bf_cam_deltas(uint64_t bf_cam, float dyaw, float dpitch) {
    float yaw = ld<float>(bf_cam + 0x1b8) + dyaw;
    while (yaw >= 360.0f) yaw -= 360.0f;
    while (yaw < 0.0f) yaw += 360.0f;
    st<float>(bf_cam + 0x1b8, yaw);
    st<float>(bf_cam + 0x1bc, yaw);
    st<float>(bf_cam + 0x1e4, 0.0f);
    st<uint32_t>(bf_cam + 0x220, 2);

    const uint64_t pitch_obj = ld<uint64_t>(bf_cam + 0x150);
    float pitch = ld<float>(bf_cam + 0x1e0) + dpitch;
    pitch = std::clamp(pitch, -35.0f, 75.0f);
    st<float>(bf_cam + 0x1e0, pitch);
    st<uint8_t>(bf_cam + 0x213, 1);
    if (pitch_obj >= 0x100000000ull) {
        st<float>(pitch_obj + 0xc8, pitch);
        st<float>(pitch_obj + 0xcc, pitch);
        st<float>(pitch_obj + 0xd8, pitch);
        st<float>(pitch_obj + 0xdc, pitch);
        st<float>(pitch_obj + 0xe0, pitch);
        const uint64_t p_arr = ld<uint64_t>(pitch_obj + 0x90);
        if (p_arr >= 0x100000000ull) st<float>(p_arr, pitch);
    }
    st<float>(bf_cam + 0x1e8, 0.0f);
}

void record_bf_cam(uint64_t bf_cam) {
    if (bf_cam < 0x100000000ull) return;
    g_bf_cam = bf_cam;
    for (uint64_t p : g_bf_cams_active)
        if (p == bf_cam) return;
    if (g_bf_cams_active.size() < 4) {
        g_bf_cams_active.push_back(bf_cam);
        log("sm3dw: bf_cam registered %llx (count=%zu)", (unsigned long long)bf_cam, g_bf_cams_active.size());
    }
}

constexpr size_t kMaxBfNerves = 8;
Fn g_orig_bf_nerves[kMaxBfNerves] = {};

template <size_t I>
void hook_bf_nerve(CPU& c) {
    const uint64_t bf_cam = (c.x[1] >= 0x100000000ull) ? ld<uint64_t>(c.x[1]) : 0;
    record_bf_cam(bf_cam);
    if (g_orig_bf_nerves[I]) g_orig_bf_nerves[I](c);
}

constexpr Fn kBfNerveHooks[kMaxBfNerves] = {
    &hook_bf_nerve<0>, &hook_bf_nerve<1>, &hook_bf_nerve<2>, &hook_bf_nerve<3>,
    &hook_bf_nerve<4>, &hook_bf_nerve<5>, &hook_bf_nerve<6>, &hook_bf_nerve<7>,
};

Fn g_orig_bf_cam_update = nullptr;
Fn g_orig_bf_cam_calc = nullptr;

void hook_bf_cam_update(CPU& c) {
    record_bf_cam(c.x[0]);
    if (g_orig_bf_cam_update) g_orig_bf_cam_update(c);
}

void hook_bf_cam_calc(CPU& c) {
    const uint64_t bf_cam = c.x[0];
    record_bf_cam(bf_cam);
    const bool has_d = (g_bf_pending_dyaw != 0.0f || g_bf_pending_dpitch != 0.0f) && bf_cam >= 0x100000000ull;
    uint8_t saved_2a9 = 0;
    if (has_d) {
        apply_bf_cam_deltas(bf_cam, g_bf_pending_dyaw, g_bf_pending_dpitch);
        saved_2a9 = ld<uint8_t>(bf_cam + 0x2a9);
        st<uint8_t>(bf_cam + 0x2a9, 1);
        g_bf_cams_calced.push_back(bf_cam);
    }
    if (g_orig_bf_cam_calc) g_orig_bf_cam_calc(c);
    if (has_d) st<uint8_t>(bf_cam + 0x2a9, saved_2a9);
}

uint64_t find_bf_cam_calc_off() {
    if (!g_main_base || !g_off || !g_off->bf_camera_speed_ro) return 0;
    const uint64_t target = g_off->bf_camera_speed_ro;
    const uint64_t target_page = target & ~0xfffull;
    const uint32_t target_lo = uint32_t(target & 0xfffu);
    for (uint64_t off = 0x1000; off < 0xd00000; off += 4) {
        const uint32_t insn = ld<uint32_t>(g_main_base + off);
        if ((insn & 0x9f000000u) != 0x90000000u) continue;
        int32_t imm = int32_t(((insn >> 29) & 3u) | (((insn >> 5) & 0x7ffffu) << 2));
        if (imm & (1 << 20)) imm -= (1 << 21);
        const uint64_t page = (off & ~0xfffull) + (int64_t(imm) << 12);
        if (page != target_page) continue;
        const uint32_t i2 = ld<uint32_t>(g_main_base + off + 4);
        if ((i2 & 0xff800000u) != 0x91000000u || ((i2 >> 10) & 0xfffu) != target_lo) continue;
        for (uint64_t back = 0x1000; back <= 0x4000 && back <= off; back += 4) {
            const uint64_t p = off - back;
            if (ld<uint32_t>(g_main_base + p) == 0xfc160feeu &&
                ld<uint32_t>(g_main_base + p + 4) == 0x6d0133edu &&
                ld<uint32_t>(g_main_base + p + 8) == 0x6d022bebu &&
                ld<uint32_t>(g_main_base + p + 12) == 0x6d0323e9u) {
                return p;
            }
        }
    }
    return 0;
}

uint64_t find_bf_cam_update_off() {
    if (!g_main_base || !g_off || !g_off->bf_camera_speed_ro) return 0;
    const uint64_t target = g_off->bf_camera_speed_ro;
    const uint64_t target_page = target & ~0xfffull;
    const uint32_t target_lo = uint32_t(target & 0xfffu);
    for (uint64_t off = 0x1000; off < 0xd00000; off += 4) {
        const uint32_t insn = ld<uint32_t>(g_main_base + off);
        if ((insn & 0x9f000000u) != 0x90000000u) continue;
        int32_t imm = int32_t(((insn >> 29) & 3u) | (((insn >> 5) & 0x7ffffu) << 2));
        if (imm & (1 << 20)) imm -= (1 << 21);
        const uint64_t page = (off & ~0xfffull) + (int64_t(imm) << 12);
        if (page != target_page) continue;
        const uint32_t i2 = ld<uint32_t>(g_main_base + off + 4);
        if ((i2 & 0xff800000u) != 0x91000000u || ((i2 >> 10) & 0xfffu) != target_lo) continue;
        for (uint64_t back = 0x100; back <= 0x1400 && back <= off; back += 4) {
            const uint64_t p = off - back;
            if (ld<uint32_t>(g_main_base + p) == 0xa9be4ff4u &&
                ld<uint32_t>(g_main_base + p + 4) == 0xa9017bfdu &&
                ld<uint32_t>(g_main_base + p + 8) == 0x910043fdu &&
                ld<uint32_t>(g_main_base + p + 12) == 0xaa0103f3u &&
                ld<uint32_t>(g_main_base + p + 16) == 0xaa0003f4u) {
                return p;
            }
        }
    }
    return 0;
}

std::vector<uint64_t> find_bf_cam_nerve_offs() {
    std::vector<uint64_t> offs;
    if (!g_main_base || !g_off || !g_off->bf_camera_speed_ro) return offs;
    const uint64_t target = g_off->bf_camera_speed_ro;
    const uint64_t target_page = target & ~0xfffull;
    const uint32_t target_lo = uint32_t(target & 0xfffu);
    for (uint64_t off = 0x1000; off < 0xd00000; off += 4) {
        const uint32_t insn = ld<uint32_t>(g_main_base + off);
        if ((insn & 0x9f000000u) != 0x90000000u) continue;
        int32_t imm = int32_t(((insn >> 29) & 3u) | (((insn >> 5) & 0x7ffffu) << 2));
        if (imm & (1 << 20)) imm -= (1 << 21);
        const uint64_t page = (off & ~0xfffull) + (int64_t(imm) << 12);
        if (page != target_page) continue;
        const uint32_t i2 = ld<uint32_t>(g_main_base + off + 4);
        if ((i2 & 0xff800000u) != 0x91000000u || ((i2 >> 10) & 0xfffu) != target_lo) continue;
        // Scan forward for the Nerve execute thunks: ldr x0, [x1] (0xf9400020) + b <imm>
        for (uint64_t fwd = 0; fwd <= 0x1300 && offs.size() < kMaxBfNerves; fwd += 4) {
            if (ld<uint32_t>(g_main_base + off + fwd) == 0xf9400020u &&
                (ld<uint32_t>(g_main_base + off + fwd + 4) & 0xfc000000u) == 0x14000000u) {
                offs.push_back(off + fwd);
            }
        }
        if (!offs.empty()) break;
    }
    return offs;
}

uint64_t find_angle_ctrl_update_off() {
    if (!g_main_base || !g_off || !g_off->camera_lerp_ro) return 0;
    const uint64_t target = g_off->camera_lerp_ro;
    const uint64_t target_page = target & ~0xfffull;
    const uint32_t target_lo = uint32_t(target & 0xfffu);
    for (uint64_t off = 0x1000; off < 0xd00000; off += 4) {
        const uint32_t insn = ld<uint32_t>(g_main_base + off);
        if ((insn & 0x9f000000u) != 0x90000000u) continue;
        int32_t imm = int32_t(((insn >> 29) & 3u) | (((insn >> 5) & 0x7ffffu) << 2));
        if (imm & (1 << 20)) imm -= (1 << 21);
        const uint64_t page = (off & ~0xfffull) + (int64_t(imm) << 12);
        if (page != target_page) continue;
        const uint32_t i2 = ld<uint32_t>(g_main_base + off + 4);
        if ((i2 & 0xff800000u) != 0x91000000u || ((i2 >> 10) & 0xfffu) != target_lo) continue;
        for (uint64_t back = 0x100; back <= 0x800 && back <= off; back += 4) {
            const uint64_t p = off - back;
            if ((ld<uint32_t>(g_main_base + p) & 0xffc003ffu) == 0xd10003ffu &&
                ld<uint32_t>(g_main_base + p + 4) == 0x6d032bebu &&
                ld<uint32_t>(g_main_base + p + 8) == 0x6d0423e9u &&
                ld<uint32_t>(g_main_base + p + 12) == 0xa9056ffcu) {
                return p;
            }
        }
    }
    return 0;
}

void hook_angle_ctrl_update(CPU& c) {
    g_last_angle_ctrl_ns = plat::monotonic_ns();
    if (g_bf_cams_active.empty()) apply_direct_mouse_camera(c.x[0]);
    g_orig_angle_ctrl_update(c);
}

uint64_t find_get_green_star_num_off() {
    if (!g_main_base) return 0;
    static constexpr uint32_t kTail[7] = {
        0xb9401808u, 0x11000509u, 0x7103fd3fu, 0x32001fe9u, 0x1a88a528u, 0xb9001808u, 0xd65f03c0u,
    };
    for (uint64_t off = 0x1000; off < 0xc00000; off += 4) {
        if (ld<uint32_t>(g_main_base + off) != 0x91005000u) continue;
        if ((ld<uint32_t>(g_main_base + off + 4) & 0xfc000000u) != 0x14000000u) continue;
        if (ld<uint32_t>(g_main_base + off + 8) != 0u || ld<uint32_t>(g_main_base + off + 12) != 0u) continue;
        bool match = true;
        for (size_t i = 0; i < std::size(kTail); ++i) {
            if (ld<uint32_t>(g_main_base + off + 16 + i * 4) != kTail[i]) {
                match = false;
                break;
            }
        }
        if (match) return off;
    }
    return 0;
}

uint64_t find_player_try_damage_off() {
    if (!g_main_base) return 0;
    static constexpr uint32_t kSig[9] = {
        0xa9be4ff4u, 0xa9017bfdu, 0x910043fdu, 0xf940e408u, 0xf9414109u,
        0xb9401d2au, 0x7100015fu, 0x540000cdu, 0x2a1f03e8u,
    };
    for (uint64_t off = 0x1000; off < 0xc00000; off += 4) {
        bool match = true;
        for (size_t i = 0; i < std::size(kSig); ++i) {
            if (ld<uint32_t>(g_main_base + off + i * 4) != kSig[i]) {
                match = false;
                break;
            }
        }
        if (match) return off;
    }
    return 0;
}

uint64_t find_player_damage_flag_set_off() {
    if (!g_main_base) return 0;
    static constexpr uint32_t kSig[6] = {
        0xb9400009u, 0x320003e8u, 0x1ac12108u, 0x2a080128u, 0xb9000008u, 0xd65f03c0u,
    };
    for (uint64_t off = 0x1000; off < 0xc00000; off += 4) {
        bool match = true;
        for (size_t i = 0; i < std::size(kSig); ++i) {
            if (ld<uint32_t>(g_main_base + off + i * 4) != kSig[i]) {
                match = false;
                break;
            }
        }
        if (match) return off;
    }
    return 0;
}

uint64_t find_calc_total_green_star_num_off() {
    if (!g_main_base) return 0;
    static constexpr uint32_t kPart1[7] = {
        0xf81c0ff7u, 0xa90157f6u, 0xa9024ff4u, 0xa9037bfdu, 0x9100c3fdu, 0xaa0003f3u, 0xf9400400u,
    };
    static constexpr uint32_t kPart2[8] = {
        0x7100041fu, 0x5400056bu, 0x2a1f03f4u, 0x11000416u, 0x320003f5u, 0x321e0bf7u, 0xf9400660u, 0x2a1503e1u,
    };
    for (uint64_t off = 0x1000; off < 0xc00000; off += 4) {
        bool match = true;
        for (size_t i = 0; i < std::size(kPart1); ++i) {
            if (ld<uint32_t>(g_main_base + off + i * 4) != kPart1[i]) {
                match = false;
                break;
            }
        }
        if (!match) continue;
        for (size_t i = 0; i < std::size(kPart2); ++i) {
            if (ld<uint32_t>(g_main_base + off + 32 + i * 4) != kPart2[i]) {
                match = false;
                break;
            }
        }
        if (match) return off;
    }
    return 0;
}

uint64_t find_player_damage_blink_ret_off() {
    if (!g_main_base) return 0;
    static constexpr uint32_t kSig[16] = {
        0xd100c3ffu, 0xa9014ff4u, 0xa9027bfdu, 0x910083fdu,
        0xaa0003f3u, 0xf9400000u, 0xf9400008u, 0xf9401d08u,
        0xd63f0100u, 0x36000400u, 0xf9400260u, 0xf9400008u,
        0xf9402508u, 0xd63f0100u, 0x36000360u, 0xf9400660u,
    };
    for (uint64_t off = 0x1000; off < 0xc00000; off += 4) {
        bool match = true;
        for (size_t i = 0; i < std::size(kSig); ++i) {
            if (ld<uint32_t>(g_main_base + off + i * 4) != kSig[i]) {
                match = false;
                break;
            }
        }
        if (match) return off + 0x24u;  // LR right after blr x8 (0x3911e4 on v1.2.2)
    }
    return 0;
}

uint64_t find_rs_player_damage_invalid_off() {
    if (!g_main_base) return 0;
    static constexpr uint32_t kPart1[3] = {0xa9bf7bfdu, 0x910003fdu, 0xf940e400u};
    static constexpr uint32_t kPart2[4] = {0xf9400008u, 0xf9401d01u, 0xa8c17bfdu, 0xd61f0020u};
    for (uint64_t off = 0x1000; off < 0xc00000; off += 4) {
        bool match = true;
        for (size_t i = 0; i < std::size(kPart1); ++i) {
            if (ld<uint32_t>(g_main_base + off + i * 4) != kPart1[i]) {
                match = false;
                break;
            }
        }
        if (!match) continue;
        for (size_t i = 0; i < std::size(kPart2); ++i) {
            if (ld<uint32_t>(g_main_base + off + 16 + i * 4) != kPart2[i]) {
                match = false;
                break;
            }
        }
        if (match) return off;
    }
    return 0;
}

uint64_t find_player_is_damage_invalid_off() {
    if (!g_main_base) return 0;
    static constexpr uint32_t kSig[12] = {
        0x39402008u, 0x34000068u, 0x320003e0u, 0xd65f03c0u,
        0x39402408u, 0x34000068u, 0x320003e0u, 0xd65f03c0u,
        0x39402808u, 0x34000068u, 0x320003e0u, 0xd65f03c0u,
    };
    for (uint64_t off = 0x1000; off < 0xc00000; off += 4) {
        bool match = true;
        for (size_t i = 0; i < std::size(kSig); ++i) {
            if (ld<uint32_t>(g_main_base + off + i * 4) != kSig[i]) {
                match = false;
                break;
            }
        }
        if (match) return off;
    }
    return 0;
}

uint64_t find_player_receive_msg_damage_off() {
    if (!g_main_base) return 0;
    static constexpr uint32_t kSig[12] = {
        0xd102c3ffu, 0x6d042bebu, 0xf90033f9u, 0x6d0523e9u,
        0xa9075ff8u, 0xa90857f6u, 0xa9094ff4u, 0xa90a7bfdu,
        0x910283fdu, 0xaa0003f3u, 0xaa0103e0u, 0xaa0303f5u,
    };
    for (uint64_t off = 0x1000; off < 0xc00000; off += 4) {
        bool match = true;
        for (size_t i = 0; i < std::size(kSig); ++i) {
            if (ld<uint32_t>(g_main_base + off + i * 4) != kSig[i]) {
                match = false;
                break;
            }
        }
        if (match) return off;
    }
    return 0;
}

void hook_rs_player_damage_invalid(CPU& c) {
    if (overlay::cheat_invincibility()) {
        c.x[0] = 1;
        return;
    }
    if (g_orig_rs_player_damage_invalid) g_orig_rs_player_damage_invalid(c);
}

void hook_player_is_damage_invalid(CPU& c) {
    if (overlay::cheat_invincibility() && (!g_dmg_blink_lr || c.x[30] != g_dmg_blink_lr)) {
        c.x[0] = 1;
        return;
    }
    if (g_orig_player_is_damage_invalid) g_orig_player_is_damage_invalid(c);
}

uint64_t find_rs_sensor_damage_invalid_off() {
    if (!g_main_base) return 0;
    static constexpr uint32_t kPart1[4] = {0xf81e0ff3u, 0xa9017bfdu, 0x910043fdu, 0xaa0003f3u};
    static constexpr uint32_t kPart2[5] = {0xf9400008u, 0xf9401d01u, 0xa9417bfdu, 0xf84207f3u, 0xd61f0020u};
    for (uint64_t off = 0x1000; off < 0xc00000; off += 4) {
        bool match = true;
        for (size_t i = 0; i < std::size(kPart1); ++i) {
            if (ld<uint32_t>(g_main_base + off + i * 4) != kPart1[i]) {
                match = false;
                break;
            }
        }
        if (!match) continue;
        for (size_t i = 0; i < std::size(kPart2); ++i) {
            if (ld<uint32_t>(g_main_base + off + 36 + i * 4) != kPart2[i]) {
                match = false;
                break;
            }
        }
        if (match) return off;
    }
    return 0;
}

void hook_rs_sensor_damage_invalid(CPU& c) {
    if (overlay::cheat_invincibility()) {
        c.x[0] = 1;
        return;
    }
    if (g_orig_rs_sensor_damage_invalid) g_orig_rs_sensor_damage_invalid(c);
}

void hook_get_green_star_num(CPU& c) {
    if (overlay::cheat_max_green_stars()) {
        const int32_t max_stars = static_cast<int32_t>(c.x[1]);
        c.x[0] = max_stars > 0 ? std::min<uint32_t>(uint32_t(max_stars), 32u) : 0u;
        return;
    }
    if (g_orig_get_green_star_num) g_orig_get_green_star_num(c);
}

void hook_calc_total_green_star_num(CPU& c) {
    if (overlay::cheat_max_green_stars()) {
        c.x[0] = 380;
        return;
    }
    if (g_orig_calc_total_green_star_num) g_orig_calc_total_green_star_num(c);
}

void hook_player_try_damage(CPU& c) {
    if (overlay::cheat_invincibility()) {
        c.x[0] = 0;
        return;
    }
    if (g_orig_player_try_damage) g_orig_player_try_damage(c);
}

void hook_player_damage_flag_set(CPU& c) {
    if (overlay::cheat_invincibility() && static_cast<uint32_t>(c.x[1]) == 0u) {
        return;
    }
    if (g_orig_player_damage_flag_set) g_orig_player_damage_flag_set(c);
}



void hook_camera_director_execute(CPU& c) {
    const uint64_t cam_mgr = c.x[0];
    g_orig_camera_director_execute(c);
    const int fov_pct = overlay::fov_scale();
    if (fov_pct == 100 || cam_mgr < 0x100000000ull || !g_fn_proj_set || !g_fn_proj_update) return;
    const uint64_t view_arr = ld<uint64_t>(cam_mgr + 0x28);
    const uint64_t view0 = (view_arr >= 0x100000000ull) ? ld<uint64_t>(view_arr) : 0;
    const uint64_t proj = (view0 >= 0x100000000ull) ? ld<uint64_t>(view0 + 0xb8) : 0;
    if (proj < 0x100000000ull) return;
    const float znear = ld<float>(proj + 0x1c8);
    const float zfar = ld<float>(proj + 0x1d4);
    const float fovy = ld<float>(proj + 0x1d8);
    const float aspect = ld<float>(proj + 0x1e0);
    if (fovy <= 0.01f || aspect <= 0.01f) return;
    const float new_fovy = std::clamp(fovy * (float(fov_pct) / 100.0f), 0.15f, 2.20f);

    const uint64_t saved_x0 = c.x[0];
    const V128 saved_v[4] = {c.v[0], c.v[1], c.v[2], c.v[3]};
    c.x[0] = proj;
    c.v[0] = vzero(); c.v[0].f32[0] = znear;
    c.v[1] = vzero(); c.v[1].f32[0] = zfar;
    c.v[2] = vzero(); c.v[2].f32[0] = new_fovy;
    c.v[3] = vzero(); c.v[3].f32[0] = aspect;
    g_fn_proj_set(c);
    c.x[0] = proj;
    g_fn_proj_update(c);
    c.x[0] = saved_x0;
    for (int i = 0; i < 4; ++i) c.v[i] = saved_v[i];
}

void hook_game_system_movement(CPU& c) {
    // Ensure the async NVN replay thread has finished reading the previous frame's guest UBOs
    // before restoring/mutating camera and skeleton matrices (gpu_present + pace_present still overlap).
    if (high_fps_interp_enabled()) {
        static const bool prof_guest = std::getenv("NX_PROFILE_GUEST") != nullptr;
        static const bool before_last = std::getenv("NX_WAIT_BEFORE_LAST") != nullptr;
        const uint64_t tw0 = prof_guest ? plat::monotonic_ns() : 0;
        if (before_last)
            nvn::wait_submits_before_last(0);
        else
            nvn::wait_submits_so_far(0);
        if (prof_guest) g_prof_wait_ns += plat::monotonic_ns() - tw0;
    }
    // Always restore true camera and skeleton state before simulation or graphics replay.
    camera_restore();
    models_restore();

    const uint64_t game_sys = c.x[0];
    const uint64_t seq = game_sys ? ld<uint64_t>(game_sys + 0x10) : 0;
    const uint64_t scene = seq ? ld<uint64_t>(seq + 0x78) : 0;
    const bool scene_alive = scene && ld<uint8_t>(scene + 0x80) != 0;
    const uint64_t kit = scene_alive ? ld<uint64_t>(scene + 0x90) : 0;

    if (scene != g_last_scene) {
        camera_reset();
        models_reset();
        g_last_scene = scene;
        g_last_ticked_kit = 0;
        g_bf_cam = 0;
        g_bf_cams_active.clear();
        g_bf_pending_dyaw = 0.0f;
        g_bf_pending_dpitch = 0.0f;
    }

    // Never run a draw-only frame on a newly created/entered scene before its first logic tick:
    // static shadows, PrePassLightKeeper, and cameras are only initialized on the first movement tick.
    if (!g_run_calc && kit && kit != g_last_ticked_kit) {
        g_run_calc = true;
        g_accum_ns = 0;
        g_alpha = 1.0f;
    }

    if (g_run_calc) {
        if (g_main_base && g_off && g_off->wiiu_physics_bss) {
            const uint8_t want = overlay::wiiu_physics() ? 1u : 0u;
            static int s_logged_wiiu = -1;
            if (s_logged_wiiu != int(want)) {
                s_logged_wiiu = int(want);
                log("sm3dw: wiiu_physics=%d", int(want));
            }
            st<uint8_t>(g_main_base + g_off->wiiu_physics_bss, want);
        }
        if (g_main_base && g_off && g_off->stick_snap_11_ro && g_off->stick_snap_18_ro) {
            const bool want_360 = overlay::analog_360();
            static int s_logged_360 = -1;
            if (s_logged_360 != int(want_360)) {
                s_logged_360 = int(want_360);
#ifdef _WIN32
                DWORD old_prot = 0;
                VirtualProtect(reinterpret_cast<void*>(g_main_base + g_off->stick_snap_11_ro), 4, PAGE_READWRITE, &old_prot);
                VirtualProtect(reinterpret_cast<void*>(g_main_base + g_off->stick_snap_18_ro), 4, PAGE_READWRITE, &old_prot);
#endif
                st<float>(g_main_base + g_off->stick_snap_11_ro, want_360 ? 0.0f : 0.20420352f);
                st<float>(g_main_base + g_off->stick_snap_18_ro, want_360 ? 0.0f : 0.31415927f);
                log("sm3dw: analog_360=%d", want_360 ? 1 : 0);
            }
        }
        const uint64_t t_m0 = plat::monotonic_ns();
        apply_camera_sensitivity();
        const bool bf_active = !g_bf_cams_active.empty();
        plat::set_bf_item_bar_enabled(bf_active);
        const bool direct_cam =
            bf_active || (g_last_angle_ctrl_ns != 0 && (t_m0 - g_last_angle_ctrl_ns) < 200'000'000ull);
        plat::set_direct_mouse_camera(direct_cam);
        if (bf_active) {
            int dx = 0, dy = 0;
            float sens = 1.0f;
            if (plat::take_mouse_camera_delta(dx, dy, sens)) {
                constexpr float kDegPerCount = 0.18f;
                g_bf_pending_dyaw += -float(dx) * kDegPerCount * sens;
                g_bf_pending_dpitch += float(dy) * kDegPerCount * sens;
            }
        }
        g_bf_cams_calced.clear();
        g_orig_game_system_movement(c);
        if (g_bf_pending_dyaw != 0.0f || g_bf_pending_dpitch != 0.0f) {
            for (uint64_t b : g_bf_cams_active) {
                bool seen = false;
                for (uint64_t c_cam : g_bf_cams_calced) {
                    if (c_cam == b) { seen = true; break; }
                }
                if (!seen) apply_bf_cam_deltas(b, g_bf_pending_dyaw, g_bf_pending_dpitch);
            }
        }
        g_bf_cams_calced.clear();
        g_bf_pending_dyaw = 0.0f;
        g_bf_pending_dpitch = 0.0f;
        for (int t = 1; t < g_ticks_this_frame; ++t) {
            if (g_fn_clear_graphics && kit) {
                const uint64_t saved_x0 = c.x[0];
                c.x[0] = kit;
                g_fn_clear_graphics(c);
                c.x[0] = saved_x0;
            }
            c.x[0] = game_sys;
            apply_camera_sensitivity();
            g_orig_game_system_movement(c);
        }
        g_prof_move_ns += plat::monotonic_ns() - t_m0;
        if (kit) g_last_ticked_kit = kit;
        if (high_fps_interp_enabled() && kit) {
            camera_capture(kit);
            camera_apply(kit, g_alpha);
            // Re-run preDrawGraphics so GPU camera/view UBOs match g_alpha instead of staying at alpha=1.0.
            if (g_alpha < 0.999f) run_pre_draw_graphics(c, kit);
        }
        return;
    }

    if (!kit) return;

    // Draw-only frame: apply interpolated camera, then run preDrawGraphics (so DynamicTextureAllocator
    // frees stay balanced) while preserving PrePassLightKeeper->impl+0x174c. Skip updateGraphics
    // so light/shadow/graphics request lists from the last 60 Hz tick are not cleared or rotated.
    camera_apply(kit, g_alpha);
    run_pre_draw_graphics(c, kit);
}

bool install_hook(const LoadedModule* lm, uint64_t off, Fn hook, Fn& orig) {
    if (!lm || !lm->table || (off & 3) || off >= lm->info->text_size) return false;
    Fn cur = lm->table[off / 4];
    if (!cur) return false;
    orig = cur;
    lm->table[off / 4] = hook;
    return true;
}

void patch_camera_constants() {
    if (!g_main_base) return;
    auto write_floats = [](uint64_t addr, const float* vals, size_t n) {
#ifdef _WIN32
        DWORD old_prot = 0;
        VirtualProtect(reinterpret_cast<void*>(addr), n * sizeof(float), PAGE_READWRITE, &old_prot);
#endif
        for (size_t i = 0; i < n; ++i) st<float>(addr + i * 4, vals[i]);
    };

    // 0xd9fb08 (1.0.0) / 0xda7468 (1.2.2): camera angle lerp factors (0.70f, 0.10f -> 1.0f, 1.0f).
    const float l0 = ld<float>(g_main_base + g_off->camera_lerp_ro);
    const float l1 = ld<float>(g_main_base + g_off->camera_lerp_ro + 4);
    bool patched_lerp = false;
    if (std::fabs(l0 - 0.70f) < 0.01f && std::fabs(l1 - 0.10f) < 0.01f) {
        const float one[2] = {1.0f, 1.0f};
        write_floats(g_main_base + g_off->camera_lerp_ro, one, 2);
        patched_lerp = true;
    }

    // 0x1070218 (1.0.0) / 0x1077b84 (1.2.2): two back-to-back 5-float camera speed tables (0.44..1.55 -> 4x).
    const float s2 = ld<float>(g_main_base + g_off->camera_speed_ro + 8);
    bool patched_speed = false;
    if (std::fabs(s2 - 1.0f) < 0.01f) {
        const float fast[10] = {1.76f, 2.88f, 4.00f, 5.08f, 6.20f, 1.76f, 2.88f, 4.00f, 5.08f, 6.20f};
        write_floats(g_main_base + g_off->camera_speed_ro, fast, 10);
        patched_speed = true;
    }
    log("sm3dw: camera mouse patch lerp=%d (was %.2f,%.2f) speed=%d (was %.2f)",
        patched_lerp ? 1 : 0, l0, l1, patched_speed ? 1 : 0, s2);
}

void noop_ret_122(CPU&) {}

void vsnprintf_putc_122(CPU& c) {
    const uint64_t buf = c.x[1];
    const uint64_t pos = ld<uint64_t>(buf + 8);
    const uint64_t end = ld<uint64_t>(buf + 16);
    if (pos >= end) {
        c.x[0] = 0xffffffffull;
        return;
    }
    const uint64_t ptr = ld<uint64_t>(buf);
    const uint8_t ch = uint8_t(c.x[0] & 0xffu);
    st<uint8_t>(ptr, ch);
    st<uint64_t>(buf, ptr + 1);
    st<uint64_t>(buf + 8, pos + 1);
    c.x[0] = ch;
}

Fn g_fn_curl_getaddr_4eea1c = nullptr;
Fn g_fn_curl_errno_9c2de0 = nullptr;
Fn g_fn_curl_lock_9c2ed0 = nullptr;
Fn g_fn_curl_unlock_9c2ee0 = nullptr;
Fn g_fn_curl_free_4ed054 = nullptr;
Fn g_fn_curl_done_511d90 = nullptr;
Fn g_fn_curl_calloc_511dc0 = nullptr;
Fn g_fn_curl_51fbb8 = nullptr;
Fn g_fn_curl_4f49e4 = nullptr;
Fn g_fn_curl_ssl_write_9c3140 = nullptr;
Fn g_fn_curl_ssl_read_9c3150 = nullptr;
Fn g_fn_curl_res_fail_9c3000 = nullptr;
Fn g_fn_curl_res_eq_5126c0 = nullptr;
Fn g_orig_curl_perform_4e8b40 = nullptr;

void curl_4f70f4_122(CPU& c) {
    const uint64_t x8 = uint64_t(int64_t(ld<int32_t>(c.x[0])));
    c.x[0] = c.x[2] ? (x8 % c.x[2]) : 0;
}
void curl_4f7104_122(CPU& c) { c.x[0] = (ld<uint32_t>(c.x[0]) == ld<uint32_t>(c.x[2])) ? 1u : 0u; }
void curl_4f711c_122(CPU& c) {
    st<uint64_t>(c.x[0] + 0x10, 0);
    if (g_fn_curl_4f49e4) g_fn_curl_4f49e4(c);
}

void hook_curl_perform_4e8b40(CPU& c) {
    if (g_orig_curl_perform_4e8b40) g_orig_curl_perform_4e8b40(c);
    if (std::getenv("NX_TRACE_NET")) log("sm3dw: curl_easy_perform -> %llu", (unsigned long long)uint32_t(c.x[0]));
}

void curl_thunk_51fe08_122(CPU& c) {
    c.x[0] = c.x[1];
    if (g_fn_curl_51fbb8) g_fn_curl_51fbb8(c);
}

void curl_clear_660_122(CPU& c) { st<uint64_t>(c.x[1] + 0x660, 0); }
void curl_ret_zero_122(CPU& c) { c.x[0] = 0; }
void curl_4ef768_122(CPU& c) {
    const int64_t x8 = ld<int64_t>(c.x[1] + 8);
    if (!x8) {
        c.x[0] = 0;
        return;
    }
    const int64_t x9 = ld<int64_t>(c.x[0]);
    const int64_t x10 = ld<int64_t>(c.x[0] + 8);
    c.x[0] = ((x10 - x8) >= x9) ? 1u : 0u;
}

void curl_4ebe44_122(CPU& c) {
    if (ld<uint64_t>(c.x[1]) == c.x[0]) {
        st<uint8_t>(c.x[1] + 8, 1);
        c.x[0] = 1;
    } else {
        c.x[0] = 0;
    }
}

Fn g_fn_curl_malloc_511d80 = nullptr;
Fn g_fn_curl_realloc_511da0 = nullptr;
void curl_alloc_addbyter_4f403c_122(CPU& c) {
    const uint8_t ch = uint8_t(c.x[0]);
    const uint64_t data = c.x[1];
    uint64_t buf = ld<uint64_t>(data);
    uint64_t len = 0;
    if (!buf) {
        if (g_fn_curl_malloc_511d80) {
            c.x[0] = 0x20;
            g_fn_curl_malloc_511d80(c);
            buf = c.x[0];
        }
        if (!buf) {
            st<uint32_t>(data + 0x18, 1);
            c.x[0] = uint64_t(-1);
            return;
        }
        st<uint64_t>(data, buf);
        st<uint64_t>(data + 8, 0);
        st<uint64_t>(data + 0x10, 0x20);
    } else {
        len = ld<uint64_t>(data + 8);
        const uint64_t alloc = ld<uint64_t>(data + 0x10);
        if (len + 1 >= alloc) {
            const uint64_t new_alloc = alloc * 2;
            uint64_t new_buf = 0;
            if (new_alloc > alloc && g_fn_curl_realloc_511da0) {
                c.x[0] = buf;
                c.x[1] = new_alloc;
                g_fn_curl_realloc_511da0(c);
                new_buf = c.x[0];
            }
            if (!new_buf) {
                st<uint32_t>(data + 0x18, 1);
                c.x[0] = uint64_t(-1);
                return;
            }
            buf = new_buf;
            st<uint64_t>(data, buf);
            st<uint64_t>(data + 0x10, new_alloc);
        }
    }
    st<uint8_t>(buf + len, ch);
    st<uint64_t>(data + 8, len + 1);
    c.x[0] = ch;
}

static void curl_ssl_io_122(CPU& c, Fn fn_io, uint32_t err_other) {
    const uint64_t conn = c.x[0];
    const int32_t sockidx = int32_t(c.x[1]);
    const uint64_t buf = c.x[2];
    const uint64_t err_out = c.x[4];
    if (!conn || !err_out || !buf || !fn_io) {
        c.x[0] = uint64_t(-1);
        return;
    }
    const uint64_t ssl_conn = ld<uint64_t>(conn + int64_t(sockidx) * 0x18 + 0x298);
    if (!ssl_conn) {
        c.x[0] = uint64_t(-1);
        return;
    }
    const uint64_t orig_sp = c.x[31];
    c.x[31] -= 0x10;
    const uint64_t out_bytes_addr = c.x[31];
    st<uint32_t>(out_bytes_addr, 0);

    c.x[0] = ssl_conn;
    c.x[1] = buf;
    c.x[2] = out_bytes_addr;
    // c.x[3] already holds len
    fn_io(c);
    const uint32_t res = uint32_t(c.x[0]);

    bool failed = false;
    if (g_fn_curl_res_fail_9c3000) {
        c.x[0] = res;
        g_fn_curl_res_fail_9c3000(c);
        failed = (c.x[0] & 1) != 0;
    }
    if (failed) {
        bool is_wb = false;
        if (g_fn_curl_res_eq_5126c0) {
            c.x[0] = res;
            c.x[1] = 0x1987b;
            g_fn_curl_res_eq_5126c0(c);
            is_wb = (c.x[0] & 1) != 0;
        }
        st<uint32_t>(err_out, is_wb ? 0x51u : err_other);
        c.x[31] = orig_sp;
        c.x[0] = uint64_t(-1);
        return;
    }
    const int64_t n = int64_t(ld<int32_t>(out_bytes_addr));
    c.x[31] = orig_sp;
    c.x[0] = uint64_t(n);
}

void curl_ssl_send_51272c_122(CPU& c) { curl_ssl_io_122(c, g_fn_curl_ssl_write_9c3140, 0x38u); }
void curl_ssl_recv_5127cc_122(CPU& c) { curl_ssl_io_122(c, g_fn_curl_ssl_read_9c3150, 0x17u); }

void curl_hash_dtor_4ee4d4_122(CPU& c) {
    const uint64_t hash = c.x[0];
    const uint64_t elem = c.x[1];
    const uint64_t ptr = ld<uint64_t>(elem + 0x18);
    if (ptr) {
        const uint64_t dtor = ld<uint64_t>(hash + 0x18);
        if (dtor) {
            c.x[0] = ptr;
            guest_call(c, dtor);
        }
        st<uint64_t>(elem + 0x18, 0);
    }
    st<uint64_t>(elem + 0x20, 0);
    c.x[0] = elem;
    if (g_fn_curl_done_511d90) g_fn_curl_done_511d90(c);
}

void curl_alloc16_122(CPU& c) {
    const uint64_t out_ptr = c.x[1];
    c.x[0] = 1;
    c.x[1] = 0x10;
    if (g_fn_curl_calloc_511dc0) g_fn_curl_calloc_511dc0(c);
    const uint64_t p = c.x[0];
    st<uint64_t>(out_ptr, p);
    c.x[0] = p ? 0u : 0x1bu;
}

void curl_getaddrinfo_thread_122(CPU& c) {
    const uint64_t tsd = c.x[0];
    const uint64_t x20 = ld<uint64_t>(tsd + 0x70);
    const uint64_t orig_sp = c.x[31];
    c.x[31] -= 0x60;
    const uint64_t hints = c.x[31];
    std::memcpy(reinterpret_cast<void*>(hints), reinterpret_cast<const void*>(tsd + 0x28), 0x48);

    c.x[0] = ld<uint64_t>(tsd + 0x10);
    c.x[1] = ld<uint32_t>(tsd + 0x18);
    c.x[2] = hints;
    c.x[3] = 3;
    if (g_fn_curl_getaddr_4eea1c) g_fn_curl_getaddr_4eea1c(c);
    const uint64_t res = c.x[0];
    if (std::getenv("NX_TRACE_NET")) {
        const uint64_t host_p = ld<uint64_t>(tsd + 0x10);
        log("sm3dw: 0x4ed0a4 getaddr(%s, port=%u) -> res=%#llx",
            host_p ? reinterpret_cast<const char*>(host_p) : "(null)", ld<uint32_t>(tsd + 0x18),
            (unsigned long long)res);
    }
    st<uint64_t>(tsd + 0x20, res);
    if (!res && g_fn_curl_errno_9c2de0) {
        g_fn_curl_errno_9c2de0(c);
        const uint32_t err = uint32_t(c.x[0]);
        st<uint32_t>(tsd + 0x1c, err == 0 ? 0xcu : err);
    }

    c.x[0] = ld<uint64_t>(tsd);
    if (g_fn_curl_lock_9c2ed0) g_fn_curl_lock_9c2ed0(c);
    if (ld<uint32_t>(tsd + 8) != 0) {
        c.x[0] = ld<uint64_t>(tsd);
        if (g_fn_curl_unlock_9c2ee0) g_fn_curl_unlock_9c2ee0(c);
        c.x[0] = tsd;
        if (g_fn_curl_free_4ed054) g_fn_curl_free_4ed054(c);
        c.x[0] = x20;
        if (g_fn_curl_done_511d90) g_fn_curl_done_511d90(c);
    } else {
        st<uint32_t>(tsd + 8, 1u);
        c.x[0] = ld<uint64_t>(tsd);
        if (g_fn_curl_unlock_9c2ee0) g_fn_curl_unlock_9c2ee0(c);
    }

    c.x[31] = orig_sp;
    c.x[0] = 0;
}

void hook_player_actor_movement(CPU& c) {
    const uint64_t pi = c.x[0] ? ld<uint64_t>(c.x[0] + 0x1d8) : 0;
    if (pi) st<uint8_t>(pi + 0xa0, overlay::analog_360() ? 1u : 0u);
    g_orig_player_actor_movement(c);
}

void hook_timer_nrv_countdown(CPU& c) {
    if (overlay::cheat_inf_time()) {
        const uint64_t keeper = c.x[1];
        const uint64_t actor = keeper ? ld<uint64_t>(keeper) : 0;
        const uint64_t timer = actor ? ld<uint64_t>(actor + 0x138) : 0;
        if (timer) {
            st<int32_t>(timer + 0x38, ld<int32_t>(timer + 0x38) + 1);
        }
    }
    if (g_orig_timer_nrv_countdown) g_orig_timer_nrv_countdown(c);
}

void hook_player_data_get_life(CPU& c) {
    if (overlay::cheat_999_lives()) {
        const uint64_t self = c.x[0];
        if (self) {
            st<int32_t>(self + 0x80, 999);
            st<uint8_t>(self + 0xf2, 0);
        }
        c.x[0] = 999;
        return;
    }
    if (g_orig_player_data_get_life) g_orig_player_data_get_life(c);
}

void hook_player_data_add_life(CPU& c) {
    if (overlay::cheat_999_lives()) {
        const uint64_t self = c.x[0];
        if (self) {
            st<int32_t>(self + 0x80, 999);
            st<uint8_t>(self + 0xf2, 0);
        }
        return;
    }
    if (g_orig_player_data_add_life) g_orig_player_data_add_life(c);
}

void install_high_fps_hooks() {
    const ModuleInfo* main_info = game_lib().main;
    if (!main_info) return;
    const LoadedModule* lm = module_at(main_info->base);
    if (!lm) return;
    g_off = (main_info->text_size == 0x9c4a90 && main_info->ro_size == 0x8a2e84) ? &kOffsets122 : &kOffsets100;
    overlay::set_game_version(g_off->version);
    g_main_base = lm->base;
    g_fn_clear_graphics = lm->table[g_off->live_actor_kit_clear_graphics / 4];
    g_fn_update_graphics = lm->table[g_off->live_actor_kit_update_graphics / 4];
    g_fn_clear_graphics = lm->table[g_off->live_actor_kit_clear_graphics / 4];
    g_fn_pre_draw_graphics = lm->table[g_off->live_actor_kit_pre_draw_graphics / 4];
    g_fn_model_calc_skeleton = lm->table[g_off->model_calc_skeleton / 4];
    g_fn_model_calc_shape = lm->table[g_off->model_calc_shape / 4];
    g_fn_proj_set = lm->table[g_off->proj_set / 4];
    g_fn_proj_update = lm->table[g_off->proj_update / 4];

    if (g_off == &kOffsets122) {
        if (0x4f3ec0 < main_info->text_size && !lm->table[0x4f3ec0 / 4])
            lm->table[0x4f3ec0 / 4] = &vsnprintf_putc_122;
        if (0x50d8d4 < main_info->text_size && !lm->table[0x50d8d4 / 4])
            lm->table[0x50d8d4 / 4] = &noop_ret_122;
        if (0x51fe04 < main_info->text_size && !lm->table[0x51fe04 / 4])
            lm->table[0x51fe04 / 4] = &noop_ret_122;
        if (0x51fe08 < main_info->text_size && !lm->table[0x51fe08 / 4]) {
            g_fn_curl_51fbb8 = lm->table[0x51fbb8 / 4];
            lm->table[0x51fe08 / 4] = &curl_thunk_51fe08_122;
        }
        if (0x4ec980 < main_info->text_size && !lm->table[0x4ec980 / 4])
            lm->table[0x4ec980 / 4] = &curl_clear_660_122;
        if (0x4ec988 < main_info->text_size && !lm->table[0x4ec988 / 4])
            lm->table[0x4ec988 / 4] = &curl_ret_zero_122;
        if (0x4ec990 < main_info->text_size && !lm->table[0x4ec990 / 4]) {
            g_fn_curl_calloc_511dc0 = lm->table[0x511dc0 / 4];
            lm->table[0x4ec990 / 4] = &curl_alloc16_122;
        }
        if (0x4ec9c8 < main_info->text_size && !lm->table[0x4ec9c8 / 4])
            lm->table[0x4ec9c8 / 4] = lm->table[0x511d90 / 4];
        if (0x4ec9cc < main_info->text_size && !lm->table[0x4ec9cc / 4]) {
            g_fn_curl_calloc_511dc0 = lm->table[0x511dc0 / 4];
            lm->table[0x4ec9cc / 4] = &curl_alloc16_122;
        }
        if (0x4ee4d4 < main_info->text_size && !lm->table[0x4ee4d4 / 4])
            lm->table[0x4ee4d4 / 4] = &curl_hash_dtor_4ee4d4_122;
        if (0x4ec148 < main_info->text_size && !lm->table[0x4ec148 / 4])
            lm->table[0x4ec148 / 4] = lm->table[0x4ec3f8 / 4];
        if (0x4f4364 < main_info->text_size && !lm->table[0x4f4364 / 4])
            lm->table[0x4f4364 / 4] = &noop_ret_122;
        if (0x4ef768 < main_info->text_size && !lm->table[0x4ef768 / 4])
            lm->table[0x4ef768 / 4] = &curl_4ef768_122;
        if (0x4ebe44 < main_info->text_size && !lm->table[0x4ebe44 / 4])
            lm->table[0x4ebe44 / 4] = &curl_4ebe44_122;
        if (0x4f403c < main_info->text_size && !lm->table[0x4f403c / 4]) {
            g_fn_curl_malloc_511d80 = lm->table[0x511d80 / 4];
            g_fn_curl_realloc_511da0 = lm->table[0x511da0 / 4];
            lm->table[0x4f403c / 4] = &curl_alloc_addbyter_4f403c_122;
        }
        if (0x51272c < main_info->text_size && !lm->table[0x51272c / 4]) {
            g_fn_curl_ssl_write_9c3140 = lm->table[0x9c3140 / 4];
            g_fn_curl_res_fail_9c3000 = lm->table[0x9c3000 / 4];
            g_fn_curl_res_eq_5126c0 = lm->table[0x5126c0 / 4];
            lm->table[0x51272c / 4] = &curl_ssl_send_51272c_122;
        }
        if (0x5127cc < main_info->text_size && !lm->table[0x5127cc / 4]) {
            g_fn_curl_ssl_read_9c3150 = lm->table[0x9c3150 / 4];
            g_fn_curl_res_fail_9c3000 = lm->table[0x9c3000 / 4];
            g_fn_curl_res_eq_5126c0 = lm->table[0x5126c0 / 4];
            lm->table[0x5127cc / 4] = &curl_ssl_recv_5127cc_122;
        }
        if (0x4f70f4 < main_info->text_size && !lm->table[0x4f70f4 / 4])
            lm->table[0x4f70f4 / 4] = &curl_4f70f4_122;
        if (0x4f7104 < main_info->text_size && !lm->table[0x4f7104 / 4])
            lm->table[0x4f7104 / 4] = &curl_4f7104_122;
        if (0x4f7118 < main_info->text_size && !lm->table[0x4f7118 / 4])
            lm->table[0x4f7118 / 4] = lm->table[0x511d90 / 4];
        if (0x4f711c < main_info->text_size && !lm->table[0x4f711c / 4]) {
            g_fn_curl_4f49e4 = lm->table[0x4f49e4 / 4];
            lm->table[0x4f711c / 4] = &curl_4f711c_122;
        }
        if (0x4ed0a4 < main_info->text_size && !lm->table[0x4ed0a4 / 4]) {
            g_fn_curl_getaddr_4eea1c = lm->table[0x4eea1c / 4];
            g_fn_curl_errno_9c2de0 = lm->table[0x9c2de0 / 4];
            g_fn_curl_lock_9c2ed0 = lm->table[0x9c2ed0 / 4];
            g_fn_curl_unlock_9c2ee0 = lm->table[0x9c2ee0 / 4];
            g_fn_curl_free_4ed054 = lm->table[0x4ed054 / 4];
            g_fn_curl_done_511d90 = lm->table[0x511d90 / 4];
            lm->table[0x4ed0a4 / 4] = &curl_getaddrinfo_thread_122;
        }
        install_hook(lm, 0x4e8b40, &hook_curl_perform_4e8b40, g_orig_curl_perform_4e8b40);
    }
    const bool ok1 = install_hook(lm, g_off->proc_frame, &hook_proc_frame, g_orig_proc_frame);
    const bool ok2 = install_hook(lm, g_off->controller_mgr_calc, &hook_controller_calc, g_orig_controller_calc);
    const bool ok3 = install_hook(lm, g_off->game_system_movement, &hook_game_system_movement, g_orig_game_system_movement);
    int model_ok = 0;
    for (size_t i = 0; i < std::size(g_off->model_drawer_draws); ++i) {
        if (install_hook(lm, g_off->model_drawer_draws[i], kModelDrawerHooks[i], g_orig_model_drawer_draws[i]))
            ++model_ok;
    }
    const bool ok4 = model_ok > 0;
    g_hooks_installed = ok1 && ok2 && ok3 && ok4;
    plat::set_direct_mouse_camera(false);
    patch_camera_constants();
    if (g_main_base && g_off && g_off->wiiu_physics_bss) {
        st<uint8_t>(g_main_base + g_off->wiiu_physics_bss, overlay::wiiu_physics() ? 1u : 0u);
    }
    const bool ok_pi =
        install_hook(lm, g_off->player_actor_movement, &hook_player_actor_movement, g_orig_player_actor_movement);
    const bool ok_cd =
        install_hook(lm, g_off->camera_director_execute, &hook_camera_director_execute, g_orig_camera_director_execute);
    const uint64_t bf_upd_off = find_bf_cam_update_off();
    const bool ok_bf_upd = bf_upd_off && install_hook(lm, bf_upd_off, &hook_bf_cam_update, g_orig_bf_cam_update);
    const uint64_t bf_calc_off = find_bf_cam_calc_off();
    const bool ok_bf_calc = bf_calc_off && install_hook(lm, bf_calc_off, &hook_bf_cam_calc, g_orig_bf_cam_calc);
    const uint64_t angle_ctrl_off = find_angle_ctrl_update_off();
    const bool ok_angle_ctrl =
        angle_ctrl_off && install_hook(lm, angle_ctrl_off, &hook_angle_ctrl_update, g_orig_angle_ctrl_update);
    const std::vector<uint64_t> bf_nerves = find_bf_cam_nerve_offs();
    int bf_ok = 0;
    for (size_t i = 0; i < bf_nerves.size(); ++i) {
        if (install_hook(lm, bf_nerves[i], kBfNerveHooks[i], g_orig_bf_nerves[i])) ++bf_ok;
    }
    const bool ok_tm = install_hook(lm, g_off->timer_nrv_countdown, &hook_timer_nrv_countdown,
                                    g_orig_timer_nrv_countdown);
    const bool ok_lf1 =
        install_hook(lm, g_off->player_data_get_life, &hook_player_data_get_life, g_orig_player_data_get_life);
    const bool ok_lf2 =
        install_hook(lm, g_off->player_data_add_life, &hook_player_data_add_life, g_orig_player_data_add_life);
    const uint64_t gs_off = find_get_green_star_num_off();
    const bool ok_gs = gs_off && install_hook(lm, gs_off, &hook_get_green_star_num, g_orig_get_green_star_num);
    const uint64_t gs_tot_off = find_calc_total_green_star_num_off();
    const bool ok_gs_tot = gs_tot_off && install_hook(lm, gs_tot_off, &hook_calc_total_green_star_num,
                                                      g_orig_calc_total_green_star_num);
    const uint64_t dmg1_off = find_player_try_damage_off();
    const bool ok_dmg1 = dmg1_off && install_hook(lm, dmg1_off, &hook_player_try_damage, g_orig_player_try_damage);
    const uint64_t dmg2_off = find_player_damage_flag_set_off();
    const bool ok_dmg2 =
        dmg2_off && install_hook(lm, dmg2_off, &hook_player_damage_flag_set, g_orig_player_damage_flag_set);
    const uint64_t dmg3_off = find_player_is_damage_invalid_off();
    const uint64_t blink_ret_off = find_player_damage_blink_ret_off();
    g_dmg_blink_lr = (g_main_base && blink_ret_off) ? (g_main_base + blink_ret_off) : 0;
    const bool ok_dmg3 =
        dmg3_off && install_hook(lm, dmg3_off, &hook_player_is_damage_invalid, g_orig_player_is_damage_invalid);
    const uint64_t dmg4_off = find_rs_player_damage_invalid_off();
    const bool ok_dmg4 =
        dmg4_off && install_hook(lm, dmg4_off, &hook_rs_player_damage_invalid, g_orig_rs_player_damage_invalid);
    const uint64_t dmg5_off = find_rs_sensor_damage_invalid_off();
    const bool ok_dmg5 =
        dmg5_off && install_hook(lm, dmg5_off, &hook_rs_sensor_damage_invalid, g_orig_rs_sensor_damage_invalid);
    log("sm3dw: high-fps hooks %s (v%s procFrame=%d ctrl=%d move=%d model=%d/%zu pm=%d cd=%d bf_cam=%d/%zu upd=%d@0x%llx calc=%d@0x%llx angle=%d@0x%llx cheats=%d/%d/%d/%d/%d/%d/%d/%d/%d/%d)",
        g_hooks_installed ? "installed" : "FAILED", g_off->version, ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0,
        model_ok, std::size(g_off->model_drawer_draws), ok_pi ? 1 : 0, ok_cd ? 1 : 0, bf_ok, bf_nerves.size(),
        ok_bf_upd ? 1 : 0, (unsigned long long)bf_upd_off, ok_bf_calc ? 1 : 0, (unsigned long long)bf_calc_off,
        ok_angle_ctrl ? 1 : 0, (unsigned long long)angle_ctrl_off,
        ok_tm ? 1 : 0, ok_lf1 ? 1 : 0, ok_lf2 ? 1 : 0, ok_gs ? 1 : 0, ok_gs_tot ? 1 : 0,
        ok_dmg1 ? 1 : 0, ok_dmg2 ? 1 : 0, ok_dmg3 ? 1 : 0, ok_dmg4 ? 1 : 0, ok_dmg5 ? 1 : 0);
}

}  // namespace

namespace game {

const Info kInfo = {
    "sm3dw",
    "Super Mario 3D World + Bowser's Fury",
    0x010028600EBDA000ull,
    "com.super3d.sm3dw",
    "private/sm3dw",
    0,  // main.npdm META +0x14: system_resource_size = 0
};

void after_init() {
    log("sm3dw: after_init (Super3D)");
    install_high_fps_hooks();
}

void renderer_start() {
    log("sm3dw: renderer_start");
}

void first_frame() {
    log("sm3dw: first_frame presented!");
}

void frame_presented(uint64_t /*now_ns*/, int /*present_interval*/) {}

void file_opened(const char* /*path*/) {}

}  // namespace game

}  // namespace nx
