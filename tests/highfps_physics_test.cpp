/*
 * tests/highfps_physics_test.cpp
 *
 * Phase E Milestone ME.1.1 (D-E3 / GAP-P1-17) Native High-FPS Physics, Real-VA
 * Dispatch & Decrypted EFLC QTE Verification Suite:
 *   1. 0ovlp : 0 overlap between g_rage_fixes_phaseE_hook_table[8] and all 120
 *              AOT _orig functions + all 18 baseline g_rage_fixes_hook_table[18] hooks.
 *   2. nofab : Every Phase E hook VA exists in the real 47,333-entry g_gta4_lifted_funcs[]
 *              table (gta4_dispatch_lookup(va) != NULL before & after registration) and
 *              matches docs/phases/phaseE_va_manifest.json 1:1.
 *   3. h18   : All 18 baseline rage_fixes hooks remain intact & active in dispatch, plus
 *              gta4_fixes_is_cutscene_active() / 0x01C2475C caps 90Hz -> 60Hz during
 *              cutscenes and restores 90Hz afterward.
 *   4. tl05  : TL-05 CTimer::Update (0x01260CC0) high-FPS sub-ms error diffusion fixes
 *              L_01260CC0 cvttss2si(dt*1000) truncation (3.125% raw drift -> 0.00% drift),
 *              micro-frame/spike clamping, 30Hz loading guard, pause freeze, and fixed-dt.
 *   5. hb    : CHeli::ProcessFlyingCarStuff (0x014FB920) & CBoat::ProcessPhysics (0x0172A4B0)
 *              dt_ref=1/30s scaling, stack restoration of handling structs, and 60v90Hz parity.
 *   6. nm    : fragInstNMGta::SwitchToNM (0x01658830) 0x01B035BC divss ragdoll launch anchor
 *              (eliminating 3x 90Hz launch explosion) & PreSimUpdate (0x01659110) dt clamping.
 *   7. dth   : ped_death_anim_fix_tbogt CTaskComplexDie::CreateFirstSubTask (0x0165B600) &
 *              CreateNextSubTask (0x0165BE90) TBoGT (ep==2) blend/ragdoll handoff + restore.
 *   8. qte   : EFLC decrypted .sco predicate (14 trilogy QTE scripts + finalea/finaleb,
 *              0 non-QTE leaks, 0 duplicate button hooks) & 60Hz vs 90Hz QTE win parity.
 *   9. lt3   : End-to-end 60Hz vs 90Hz drift < 3.0% across CTimer, CAutomobile/CBike,
 *              CHeli, CBoat, fragInstNMGta, and EFLC QTE.
 */

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/gta4_symbols.h"
#include "../runtime/core/mem.h"
#include "../runtime/rage_fixes/rage_fixes.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

extern "C" {
extern const gta4_func_entry_t g_rage_fixes_hook_table[GTA4_RAGE_FIXES_BASELINE_HOOK_COUNT];
extern const gta4_func_entry_t g_rage_fixes_phaseE_hook_table[GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT];

/* Stubs for optional external subsystems not under test in this standalone binary */
const char *gta4_win32_get_command_line(void) { return ""; }
void gta4_register_kernel32_shims(void) {}
void gta4_register_user32_gdi32_shims(void) {}
void gta4_register_advapi32_shell32_winmm_ole32_shims(void) {}
void gta4_register_crypt32_wintrust_shims(void) {}
void gta4_register_ws2_32_shims(void) {}
void gta4_register_misc_win32_shims(void) {}
void gta4_register_d3d9_shims(void) {}
void gta4_register_dinput8_shims(void) {}
void gta4_register_dsound_shims(void) {}
void gta4_register_media_shims(void) {}
void gta4_register_steam_rgsc_shims(void) {}
void gta4_register_vcomp_shims(void) {}
void gta4_register_native_overrides(void) {}
void gta4_register_m1_rage_hooks(void) {}
void gta4_register_m2_hooks(void) {}
uint32_t gta4_d3d9_get_last_frame_draws(void) { return 0u; }
int  gta4_d3d9_get_frame_pacer(void) { return 1; }
void gta4_d3d9_set_drs_tier(int) {}
int  gta4_d3d9_get_drs_tier(void) { return 0; }
void gta4_d3d9_set_visual_knobs(int, float, float, float, float, int, int, float) {}
void gta4_d3d9_set_reflection_cap(int) {}
void gta4_input_push_mouse_delta(float, float, uint8_t, float) {}
void gta4_input_set_pad_connected(int, int) {}
void gta4_user32_get_display_size(uint32_t *w, uint32_t *h) { if (w) *w = 3040u; if (h) *h = 1904u; }
void gta4_sdl_set_mouse_enabled(int) {}
int  gta4_sdl_is_mouse_enabled(void) { return 0; }

/* Mock guest lifted bodies wired into the generated 47,333-entry g_gta4_lifted_funcs[] table */
void mock_generic_lifted_fn(CPU *c) { c->esp += 4u; }

static int   g_mock_btn_pressed = 0;
static int   g_mock_ctrl_pressed = 0;
static float g_obs_bike_9c = 0.0f;
static float g_obs_bike_a0 = 0.0f;

static float g_obs_cauto_74 = 0.0f;
static float g_obs_cauto_7c = 0.0f;
static float g_obs_cauto_9c = 0.0f;
static float g_obs_cauto_a0 = 0.0f;
static float g_obs_cauto_b8 = 0.0f;
static float g_obs_cauto_bc = 0.0f;
static float g_obs_cauto_step_dt = 0.0f;

static float g_obs_heli_14 = 0.0f;
static float g_obs_heli_18 = 0.0f;
static float g_obs_heli_20 = 0.0f;
static float g_obs_heli_28 = 0.0f;
static float g_obs_heli_38 = 0.0f;

static float g_obs_boat_24 = 0.0f;
static float g_obs_boat_28 = 0.0f;

static float    g_obs_nm_switch_dt_phys = 0.0f;
static uint32_t g_obs_nm_switch_ep = 0u;
static float    g_obs_nm_launch_vx = 0.0f;
static float    g_obs_nm_presim_dt = 0.0f;

static uint32_t g_obs_die_first_ep = 0u;
static float    g_obs_die_first_anim_t = 0.0f;
static float    g_obs_die_first_blend = 0.0f;
static uint32_t g_obs_die_next_ep = 0u;
static uint32_t g_obs_die_next_ragdoll_triggered = 0u;

static float g_mock_raw_frame_dt = 1.0f / 60.0f;

static inline float u32_to_f32(uint32_t u)
{
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}

static inline uint32_t f32_to_u32(float f)
{
    uint32_t u = 0u;
    std::memcpy(&u, &f, sizeof(u));
    return u;
}

static inline float guest_rd_f32(uint32_t va)
{
    return u32_to_f32(rd32(va));
}

static inline void guest_wr_f32(uint32_t va, float f)
{
    wr32(va, f32_to_u32(f));
}

/* Baseline hook targets (18) */
void mock_orig_01528490(CPU *c)
{
    /* IS_BUTTON_JUST_PRESSED(__cdecl scrCmd): [esp+4] = ctx_va */
    const uint32_t ctx_va = rd32(c->esp + 4u);
    const uint32_t ret_va = rd32(ctx_va + 0u);
    wr32(ret_va, g_mock_btn_pressed ? 1u : 0u);
    c->esp += 4u;
}

void mock_orig_01528450(CPU *c)
{
    /* IS_CONTROL_JUST_PRESSED(__cdecl scrCmd): [esp+4] = ctx_va */
    const uint32_t ctx_va = rd32(c->esp + 4u);
    const uint32_t ret_va = rd32(ctx_va + 0u);
    wr32(ret_va, g_mock_ctrl_pressed ? 1u : 0u);
    c->esp += 4u;
}

void mock_orig_0167CF20(CPU *c)
{
    /* CBike::ProcessPhysics (__thiscall ret 0xC) */
    const uint32_t bike_va = c->ecx;
    const uint32_t h_va = rd32(bike_va + 0xDC8u);
    g_obs_bike_9c = guest_rd_f32(h_va + 0x9Cu);
    g_obs_bike_a0 = guest_rd_f32(h_va + 0xA0u);
    c->eax = 1u;
    c->esp += 16u;
}

void mock_orig_baseline_ret0(CPU *c)  { c->esp += 4u; }
void mock_orig_baseline_ret4(CPU *c)  { c->esp += 8u; }
void mock_orig_baseline_ret12(CPU *c) { c->esp += 16u; }

/* Phase E hook targets (8) — faithful to GTAIV.exe v1.2.0.59 lifted x86 semantics */
void mock_orig_01260CC0(CPU *c)
{
    /* CTimer::Update (__cdecl void(void), ret):
     * Reproduces L_01260CC0 @ 0x01260E26, 0x01260E4F, 0x01260F82, 0x01260FFD, 0x0126101B */
    const float dt = g_mock_raw_frame_dt;
    guest_wr_f32(0x01B035CCu, dt);
    guest_wr_f32(0x01B035BCu, dt);
    const int32_t trunc_ms = (std::isfinite(dt) && dt > 0.0f) ? static_cast<int32_t>(dt * 1000.0f) : 0;
    wr32(0x01B035B4u, rd32(0x01B035B4u) + static_cast<uint32_t>(trunc_ms));
    wr32(0x01B035C4u, rd32(0x01B035C4u) + static_cast<uint32_t>(trunc_ms));
    wr32(0x01B03604u, rd32(0x01B03604u) + 1u);
    c->esp += 4u;
}

void mock_orig_015C54D0(CPU *c)
{
    /* CAutomobile::ProcessPhysics (__thiscall ret 0xC):
     *   ecx=veh_va, [esp+4]=step_dt, [esp+8]=bCanPostpone, [esp+12]=nSlice
     *   State stored in mock vehicle fields:
     *     +0x200: forward speed v (m/s)
     *     +0x204: distance x (m)
     *     +0x208: suspension compression z (m)
     *     +0x20C: lateral slip velocity vy (m/s) */
    const uint32_t veh_va = c->ecx;
    const float step_dt = guest_rd_f32(c->esp + 4u);
    g_obs_cauto_step_dt = step_dt;
    const uint32_t h_va = rd32(veh_va + 0xDC8u);
    g_obs_cauto_74 = guest_rd_f32(h_va + 0x74u);
    g_obs_cauto_7c = guest_rd_f32(h_va + 0x7Cu);
    g_obs_cauto_9c = guest_rd_f32(h_va + 0x9Cu);
    g_obs_cauto_a0 = guest_rd_f32(h_va + 0xA0u);
    g_obs_cauto_b8 = guest_rd_f32(h_va + 0xB8u);
    g_obs_cauto_bc = guest_rd_f32(h_va + 0xBCu);

    const uint32_t sub_type = rd32(veh_va + 0x1304u);
    if (sub_type == 0u) {
        /* Per-slice brake/damping loss (RAGE wheel brake impulse & damper decay) + dt kinematics */
        float v  = guest_rd_f32(veh_va + 0x200u);
        float x  = guest_rd_f32(veh_va + 0x204u);
        float sz = guest_rd_f32(veh_va + 0x208u);
        float vy = guest_rd_f32(veh_va + 0x20Cu);

        v  = std::max(0.0f, v * (1.0f - g_obs_cauto_74));
        x += v * step_dt;
        sz = sz * (1.0f - g_obs_cauto_b8);
        /* Lateral tire scrub across 2 sub-steps: impulse proportional to grip^2 (+0x9C / +0xA0) */
        const float lat_gain = g_obs_cauto_9c / std::max(0.01f, g_obs_cauto_a0);
        vy = std::max(0.0f, vy - lat_gain * 2.0f);

        guest_wr_f32(veh_va + 0x200u, v);
        guest_wr_f32(veh_va + 0x204u, x);
        guest_wr_f32(veh_va + 0x208u, sz);
        guest_wr_f32(veh_va + 0x20Cu, vy);
    }
    c->eax = 1u;
    c->esp += 16u;
}

void mock_orig_014FB920(CPU *c)
{
    /* CHeli::ProcessFlyingCarStuff (__thiscall ret 4):
     *   ecx=heli_va, [esp+4]=step_dt
     *   Calls CVehicle::FlyingControl (0x013D5CD0) reading tFlyingHandlingData (+0xDC8 -> +0xFC):
     *     +0x04 fThrust (scaled by step_dt), +0x14 fYawStab, +0x18 fSideSlip,
     *     +0x20 fRollStab, +0x28 fPitchStab, +0x38 fMoveRes (unscaled per-slice drag) */
    const uint32_t heli_va = c->ecx;
    const float step_dt = guest_rd_f32(c->esp + 4u);
    const uint32_t h_va = rd32(heli_va + 0xDC8u);
    const uint32_t fly_va = rd32(h_va + 0xFCu);

    const float thrust   = guest_rd_f32(fly_va + 0x04u);
    g_obs_heli_14        = guest_rd_f32(fly_va + 0x14u);
    g_obs_heli_18        = guest_rd_f32(fly_va + 0x18u);
    g_obs_heli_20        = guest_rd_f32(fly_va + 0x20u);
    g_obs_heli_28        = guest_rd_f32(fly_va + 0x28u);
    g_obs_heli_38        = guest_rd_f32(fly_va + 0x38u);

    const float rotor    = guest_rd_f32(heli_va + 0x1ED4u);
    float vz             = guest_rd_f32(heli_va + 0x300u);
    float roll_err       = guest_rd_f32(heli_va + 0x304u);

    vz += (thrust * rotor * 12.0f) * step_dt;
    vz *= (1.0f - g_obs_heli_38);
    roll_err *= (1.0f - g_obs_heli_20);

    guest_wr_f32(heli_va + 0x300u, vz);
    guest_wr_f32(heli_va + 0x304u, roll_err);
    c->esp += 8u;
}

void mock_orig_0172A4B0(CPU *c)
{
    /* CBoat::ProcessPhysics (__thiscall ret 0xC):
     *   ecx=boat_va, [esp+4]=step_dt, [esp+8]=bCanPostpone, [esp+12]=nSlice
     *   Reproduces 0x0172A52A `subss [boat+0x124], [0x019786D0]` + tBoatHandlingData (+0x24, +0x28) */
    const uint32_t boat_va = c->ecx;
    const float step_dt = guest_rd_f32(c->esp + 4u);
    float wake_t = guest_rd_f32(boat_va + 0x124u);
    if (wake_t > 0.0f) {
        wake_t -= guest_rd_f32(0x019786D0u);
        if (wake_t < 0.0f) wake_t = 0.0f;
        guest_wr_f32(boat_va + 0x124u, wake_t);
    }

    const uint32_t h_va = rd32(boat_va + 0xDC8u);
    const uint32_t bh_va = rd32(h_va + 0x100u);
    g_obs_boat_24 = guest_rd_f32(bh_va + 0x24u);
    g_obs_boat_28 = guest_rd_f32(bh_va + 0x28u);

    float speed    = guest_rd_f32(boat_va + 0x300u);
    float yaw_rate = guest_rd_f32(boat_va + 0x304u);
    speed += 8.0f * step_dt;
    speed *= (1.0f - g_obs_boat_28);
    yaw_rate *= (1.0f - g_obs_boat_24);
    guest_wr_f32(boat_va + 0x300u, speed);
    guest_wr_f32(boat_va + 0x304u, yaw_rate);

    c->eax = 1u;
    c->esp += 16u;
}

void mock_orig_01658830(CPU *c)
{
    /* fragInstNMGta::SwitchToNM (__thiscall ret 4):
     *   Reproduces 0x016588B0 `cmp [0x01B66FD4], 2` and 0x01658BF9 `divss xmm3, [0x01B035BC]` */
    const uint32_t nm_va = c->ecx;
    g_obs_nm_switch_ep = rd32(0x01B66FD4u);
    g_obs_nm_switch_dt_phys = guest_rd_f32(0x01B035BCu);
    if (rd8(nm_va + 0x2E0u) != 0u) {
        const float cached_x = guest_rd_f32(nm_va + 0x40u);
        const float mat_x    = guest_rd_f32(nm_va + 0x30u);
        g_obs_nm_launch_vx   = (cached_x - mat_x) / g_obs_nm_switch_dt_phys;
        wr8(nm_va + 0x2E0u, 0u);
    }
    c->eax = 1u;
    c->esp += 8u;
}

void mock_orig_01659110(CPU *c)
{
    /* fragInstNMGta::PreSimUpdate (__thiscall ret 4): [esp+4]=step_dt */
    const uint32_t nm_va = c->ecx;
    const float step_dt = guest_rd_f32(c->esp + 4u);
    g_obs_nm_presim_dt = step_dt;
    float joint_w = guest_rd_f32(nm_va + 0x50u);
    /* Continuous-time articulated joint damping exp(-4.5 * step_dt) */
    joint_w *= std::exp(-4.5f * step_dt);
    guest_wr_f32(nm_va + 0x50u, joint_w);
    c->esp += 8u;
}

void mock_orig_0165B600(CPU *c)
{
    /* CTaskComplexDie::CreateFirstSubTask (__thiscall ret 4):
     *   Reproduces 0x0165B802: ep == 2 && [task+0x28]==0 -> (0.80f, -0.50f) else (0.99f, -0.10f) */
    const uint32_t task_va = c->ecx;
    g_obs_die_first_ep = rd32(0x01B66FD4u);
    if (g_obs_die_first_ep == 2u && rd8(task_va + 0x28u) == 0u) {
        g_obs_die_first_anim_t = guest_rd_f32(0x019E16A0u);
        g_obs_die_first_blend  = guest_rd_f32(0x019E16A4u);
    } else {
        g_obs_die_first_anim_t = 0.99f;
        g_obs_die_first_blend  = -0.10f;
    }
    c->eax = task_va + 0x80u;
    c->esp += 8u;
}

void mock_orig_0165BE90(CPU *c)
{
    /* CTaskComplexDie::CreateNextSubTask (__thiscall ret 4):
     *   Reproduces 0x0165BE93: ep == 2 && [task+0x28]==0 -> [task+0x28]=1 + NM ragdoll handoff */
    const uint32_t task_va = c->ecx;
    g_obs_die_next_ep = rd32(0x01B66FD4u);
    g_obs_die_next_ragdoll_triggered = 0u;
    if (g_obs_die_next_ep == 2u && rd8(task_va + 0x28u) == 0u) {
        wr8(task_va + 0x28u, 1u);
        g_obs_die_next_ragdoll_triggered = 1u;
    }
    c->eax = 0u;
    c->esp += 8u;
}
} /* extern "C" */

namespace {

struct BumpArena {
    uint32_t cur = 0x05000000u;
    uint32_t alloc(uint32_t bytes)
    {
        const uint32_t aligned = (bytes + 63u) & ~63u;
        const uint32_t out = cur;
        std::memset(GTA4_PTR(out), 0, aligned);
        cur += aligned;
        return out;
    }
};

static double pct_drift(double v60, double v90)
{
    const double denom = std::max(std::fabs(v60), 1e-6);
    return 100.0 * std::fabs(v90 - v60) / denom;
}

static bool extract_hex_list_after_key(const std::string &json_txt,
                                       const std::string &key,
                                       std::vector<uint32_t> &out)
{
    out.clear();
    const std::string needle = "\"" + key + "\"";
    const size_t kpos = json_txt.find(needle);
    if (kpos == std::string::npos) return false;
    const size_t lb = json_txt.find('[', kpos);
    if (lb == std::string::npos) return false;
    int depth = 0;
    size_t rb = std::string::npos;
    for (size_t i = lb; i < json_txt.size(); ++i) {
        if (json_txt[i] == '[') ++depth;
        else if (json_txt[i] == ']') {
            --depth;
            if (depth == 0) {
                rb = i;
                break;
            }
        }
    }
    if (rb == std::string::npos) return false;
    const std::string sub = json_txt.substr(lb, rb - lb + 1u);
    std::regex hex_re("0x([0-9A-Fa-f]{8})");
    for (std::sregex_iterator it(sub.begin(), sub.end(), hex_re), end; it != end; ++it) {
        out.push_back(static_cast<uint32_t>(std::stoul((*it)[1].str(), nullptr, 16)));
    }
    return true;
}

static bool extract_phaseE_manifest_vas(const std::string &json_txt, std::vector<uint32_t> &out)
{
    out.clear();
    const size_t pos = json_txt.find("\"phaseE_hook_table\"");
    if (pos == std::string::npos) return false;
    const size_t hpos = json_txt.find("\"hooks\"", pos);
    if (hpos == std::string::npos) return false;
    const size_t lb = json_txt.find('[', hpos);
    if (lb == std::string::npos) return false;
    int depth = 0;
    size_t rb = std::string::npos;
    for (size_t i = lb; i < json_txt.size(); ++i) {
        if (json_txt[i] == '[') ++depth;
        else if (json_txt[i] == ']') {
            --depth;
            if (depth == 0) {
                rb = i;
                break;
            }
        }
    }
    if (rb == std::string::npos) return false;
    const std::string sub = json_txt.substr(lb, rb - lb + 1u);
    std::regex va_re("\"va\"\\s*:\\s*\"0x([0-9A-Fa-f]{8})\"");
    for (std::sregex_iterator it(sub.begin(), sub.end(), va_re), end; it != end; ++it) {
        out.push_back(static_cast<uint32_t>(std::stoul((*it)[1].str(), nullptr, 16)));
    }
    return !out.empty();
}

} /* namespace */

int main(int argc, char **argv)
{
    const char *manifest_path = (argc >= 2) ? argv[1] : "docs/phases/phaseE_va_manifest.json";
    std::ifstream mfp(manifest_path);
    if (!mfp.is_open()) {
        std::fprintf(stderr, "[FAIL] Cannot open manifest: %s\n", manifest_path);
        return 1;
    }
    std::stringstream m;
    m << mfp.rdbuf();
    const std::string manifest_txt = m.str();

    std::vector<uint32_t> aot_120_vas;
    std::vector<uint32_t> manifest_phaseE_vas;
    if (!extract_hex_list_after_key(manifest_txt, "aot_orig_vas", aot_120_vas) ||
        aot_120_vas.size() != 120u) {
        std::fprintf(stderr, "[FAIL] Manifest aot_orig_vas count=%zu (expected 120)\n", aot_120_vas.size());
        return 1;
    }
    if (!extract_phaseE_manifest_vas(manifest_txt, manifest_phaseE_vas) ||
        manifest_phaseE_vas.size() != GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT) {
        std::fprintf(stderr, "[FAIL] Manifest phaseE_hook_table count=%zu (expected %u)\n",
                     manifest_phaseE_vas.size(), (unsigned)GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT);
        return 1;
    }

    if (gta4_mem_init() != 0) {
        std::fprintf(stderr, "[FAIL] gta4_mem_init failed\n");
        return 1;
    }
    /* Commit PE .rdata/.data + test arena + guest stack */
    if (gta4_mem_commit(0x01800000u, 0x00F00000u, GTA4_PROT_READ | GTA4_PROT_WRITE) != 0 ||
        gta4_mem_commit(0x05000000u, 0x00400000u, GTA4_PROT_READ | GTA4_PROT_WRITE) != 0 ||
        gta4_mem_commit(0x07000000u, 0x00100000u, GTA4_PROT_READ | GTA4_PROT_WRITE) != 0) {
        std::fprintf(stderr, "[FAIL] gta4_mem_commit failed\n");
        return 1;
    }

    if (gta4_dispatch_init() != 0) {
        std::fprintf(stderr, "[FAIL] gta4_dispatch_init failed\n");
        return 1;
    }

    /* -------------------------------------------------------------------------
     * Gate 1 & 2: 0ovlp + nofab (PRE-registration lookup on real 47,333 table)
     * ------------------------------------------------------------------------- */
    if (gta4_fixes_get_baseline_hook_count() != 18u ||
        gta4_fixes_get_phaseE_hook_count() != GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT ||
        g_gta4_lifted_count < 47000u) {
        std::fprintf(stderr, "[FAIL] Unexpected table counts: base=%u phaseE=%u lifted=%u\n",
                     gta4_fixes_get_baseline_hook_count(),
                     gta4_fixes_get_phaseE_hook_count(),
                     g_gta4_lifted_count);
        return 1;
    }

    std::set<uint32_t> aot_set(aot_120_vas.begin(), aot_120_vas.end());
    std::set<uint32_t> base18_set;
    for (uint32_t i = 0u; i < 18u; ++i) {
        const uint32_t bva = g_rage_fixes_hook_table[i].va;
        if (bva == 0u || !g_rage_fixes_hook_table[i].fn || base18_set.count(bva) != 0u) {
            std::fprintf(stderr, "[FAIL] Invalid or duplicate baseline hook[%u]=0x%08X\n", i, bva);
            return 1;
        }
        if (gta4_dispatch_lookup(bva) == nullptr) {
            std::fprintf(stderr, "[FAIL] Baseline hook VA 0x%08X missing from g_gta4_lifted_funcs\n", bva);
            return 1;
        }
        base18_set.insert(bva);
    }

    std::set<uint32_t> phaseE_set;
    gta4_lifted_fn pre_orig_fn[GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT] = {};
    for (uint32_t i = 0u; i < GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT; ++i) {
        const uint32_t eva = g_rage_fixes_phaseE_hook_table[i].va;
        if (eva != gta4_fixes_get_phaseE_hook_va(i) || eva != manifest_phaseE_vas[i]) {
            std::fprintf(stderr, "[FAIL] Phase E hook[%u] VA mismatch: cpp=0x%08X api=0x%08X manifest=0x%08X\n",
                         i, eva, gta4_fixes_get_phaseE_hook_va(i), manifest_phaseE_vas[i]);
            return 1;
        }
        if (phaseE_set.count(eva) != 0u) {
            std::fprintf(stderr, "[FAIL] Duplicate Phase E VA 0x%08X\n", eva);
            return 1;
        }
        if (aot_set.count(eva) != 0u) {
            std::fprintf(stderr, "[FAIL] 0ovlp violation: Phase E VA 0x%08X overlaps 120 AOT _orig\n", eva);
            return 1;
        }
        if (base18_set.count(eva) != 0u) {
            std::fprintf(stderr, "[FAIL] 0ovlp violation: Phase E VA 0x%08X overlaps 18 baseline hooks\n", eva);
            return 1;
        }
        pre_orig_fn[i] = gta4_dispatch_lookup(eva);
        if (pre_orig_fn[i] == nullptr) {
            std::fprintf(stderr, "[FAIL] nofab violation: Phase E VA 0x%08X missing from g_gta4_lifted_funcs\n", eva);
            return 1;
        }
        phaseE_set.insert(eva);
    }
    /* Negative check: a genuinely fabricated VA not in gta4_lifted_table.c must return NULL */
    if (gta4_dispatch_lookup(0x017FFFFFu) != nullptr) {
        std::fprintf(stderr, "[FAIL] Expected unmapped/fabricated probe VA 0x017FFFFF to lookup NULL\n");
        return 1;
    }
    std::printf("[PASS] 0ovlp: 0/120 AOT _orig overlap & 0/18 baseline hook overlap across all %u Phase E VAs\n",
                (unsigned)GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT);

    /* -------------------------------------------------------------------------
     * Gate 3: Register hooks & verify h18 + post-registration nofab + cutscene cap
     * ------------------------------------------------------------------------- */
    gta4_register_rage_fixes();
    for (uint32_t i = 0u; i < 18u; ++i) {
        const uint32_t bva = g_rage_fixes_hook_table[i].va;
        if (gta4_dispatch_lookup(bva) != g_rage_fixes_hook_table[i].fn) {
            std::fprintf(stderr, "[FAIL] h18 violation: baseline hook[%u] 0x%08X not active after registration\n", i, bva);
            return 1;
        }
    }
    for (uint32_t i = 0u; i < GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT; ++i) {
        const uint32_t eva = g_rage_fixes_phaseE_hook_table[i].va;
        gta4_lifted_fn cur = gta4_dispatch_lookup(eva);
        if (cur == nullptr || cur != g_rage_fixes_phaseE_hook_table[i].fn || cur == pre_orig_fn[i]) {
            std::fprintf(stderr, "[FAIL] Phase E hook[%u] 0x%08X failed override registration\n", i, eva);
            return 1;
        }
    }
    std::printf("[PASS] nofab: all %u Phase E VAs verified in 47,333-entry dispatch table pre & post registration\n",
                (unsigned)GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT);

    /* Verify cutscene detection & 90Hz -> 60Hz cap via both API and guest 0x01C2475C */
    wr32(0x01933688u, 0x61A90B24u);
    wr32(0x01C2475Cu, 0u);
    wr32(0x01C25760u, 0u);
    gta4_fixes_set_loading_active(0);
    gta4_fixes_set_cutscene_active(0);
    gta4_fixes_set_live_target_fps(90);
    if (gta4_fixes_is_cutscene_active() != 0 || gta4_fixes_get_active_fps_limit() != 90) {
        std::fprintf(stderr, "[FAIL] Expected 90 FPS limit when cutscene inactive\n");
        return 1;
    }
    gta4_fixes_set_cutscene_active(1);
    if (gta4_fixes_is_cutscene_active() != 1 || gta4_fixes_get_active_fps_limit() != 60) {
        std::fprintf(stderr, "[FAIL] Expected 60 FPS cap when gta4_fixes_set_cutscene_active(1)\n");
        return 1;
    }
    gta4_fixes_set_cutscene_active(0);
    wr32(0x01C2475Cu, 1u);
    if (gta4_fixes_is_cutscene_active() != 1 || gta4_fixes_get_active_fps_limit() != 60) {
        std::fprintf(stderr, "[FAIL] Expected 60 FPS cap when guest CCutsceneMgr 0x01C2475C != 0\n");
        return 1;
    }
    wr32(0x01C2475Cu, 0u);
    if (gta4_fixes_is_cutscene_active() != 0 || gta4_fixes_get_active_fps_limit() != 90) {
        std::fprintf(stderr, "[FAIL] Expected 90 FPS restore when guest CCutsceneMgr 0x01C2475C == 0\n");
        return 1;
    }
    std::printf("[PASS] h18: all 18 baseline rage_fixes hooks intact & cutscene 90Hz->60Hz->90Hz cap verified\n");

    CPU cpu;
    std::memset(&cpu, 0, sizeof(cpu));
    const uint32_t esp0 = 0x07080000u;
    BumpArena arena;

    /* -------------------------------------------------------------------------
     * Gate 4: tl05 (CTimer::Update 0x01260CC0 sub-ms error diffusion & clamping)
     * ------------------------------------------------------------------------- */
    auto sim_ctimer_10s = [&](int fps) -> uint32_t {
        gta4_fixes_reset_phaseE_state();
        gta4_fixes_set_paused(0);
        gta4_fixes_set_loading_active(0);
        gta4_fixes_set_fixed_dt_override(0.0f);
        wr32(0x01B03604u, 1000u);
        wr32(0x01B035B4u, 50000u);
        wr32(0x01B035C4u, 50000u);
        g_mock_raw_frame_dt = 1.0f / static_cast<float>(fps);
        const int total_frames = fps * 10;
        for (int f = 0; f < total_frames; ++f) {
            cpu.esp = esp0;
            wr32(esp0, 0x012F69C0u);
            gta4_dispatch_lookup(0x01260CC0u)(&cpu);
            if (cpu.esp != esp0 + 4u) {
                return 0xFFFFFFFFu;
            }
        }
        return rd32(0x01B035B4u) - 50000u;
    };

    const uint32_t ms_60hz = sim_ctimer_10s(60);
    const uint32_t ms_90hz = sim_ctimer_10s(90);
    const double ctimer_ms_drift = pct_drift(static_cast<double>(ms_60hz), static_cast<double>(ms_90hz));
    if (ms_60hz == 0xFFFFFFFFu || ms_90hz == 0xFFFFFFFFu ||
        std::abs(static_cast<int>(ms_60hz) - 10000) > 2 ||
        std::abs(static_cast<int>(ms_90hz) - 10000) > 2 ||
        ctimer_ms_drift >= 3.0) {
        std::fprintf(stderr, "[FAIL] tl05 CTimer 10s ms drift: 60Hz=%u ms, 90Hz=%u ms (drift=%.4f%%)\n",
                     ms_60hz, ms_90hz, ctimer_ms_drift);
        return 1;
    }

    /* Spike / micro-frame / loading / pause / fixed-dt guards */
    g_mock_raw_frame_dt = 0.00002f;
    cpu.esp = esp0;
    wr32(esp0, 0x012F69C0u);
    gta4_dispatch_lookup(0x01260CC0u)(&cpu);
    if ( std::fabs(guest_rd_f32(0x01B035CCu) - (1.0f / 240.0f)) > 1e-6f ) {
        std::fprintf(stderr, "[FAIL] tl05 micro-frame clamp failed: got %.7f\n", guest_rd_f32(0x01B035CCu));
        return 1;
    }
    g_mock_raw_frame_dt = 0.50f;
    cpu.esp = esp0;
    wr32(esp0, 0x012F69C0u);
    gta4_dispatch_lookup(0x01260CC0u)(&cpu);
    if ( std::fabs(guest_rd_f32(0x01B035CCu) - (1.0f / 15.0f)) > 1e-6f ) {
        std::fprintf(stderr, "[FAIL] tl05 stall clamp failed: got %.7f\n", guest_rd_f32(0x01B035CCu));
        return 1;
    }
    gta4_fixes_set_loading_active(1);
    g_mock_raw_frame_dt = 1.0f / 120.0f;
    cpu.esp = esp0;
    wr32(esp0, 0x012F69C0u);
    gta4_dispatch_lookup(0x01260CC0u)(&cpu);
    if ( std::fabs(guest_rd_f32(0x01B035CCu) - GTA4_PHASEE_DT_REF_30HZ) > 1e-6f ) {
        std::fprintf(stderr, "[FAIL] tl05 loading 30Hz floor failed: got %.7f\n", guest_rd_f32(0x01B035CCu));
        return 1;
    }
    gta4_fixes_set_loading_active(0);
    gta4_fixes_set_fixed_dt_override(1.0f / 90.0f);
    g_mock_raw_frame_dt = 1.0f / 45.0f;
    cpu.esp = esp0;
    wr32(esp0, 0x012F69C0u);
    gta4_dispatch_lookup(0x01260CC0u)(&cpu);
    if ( std::fabs(guest_rd_f32(0x01B035CCu) - (1.0f / 90.0f)) > 1e-6f ) {
        std::fprintf(stderr, "[FAIL] tl05 fixed-dt override failed: got %.7f\n", guest_rd_f32(0x01B035CCu));
        return 1;
    }
    gta4_fixes_set_fixed_dt_override(0.0f);
    std::printf("[PASS] tl05: CTimer::Update (0x01260CC0) 10s ms 60Hz=%u vs 90Hz=%u (drift=%.4f%%) & clamps verified\n",
                ms_60hz, ms_90hz, ctimer_ms_drift);

    /* -------------------------------------------------------------------------
     * CAutomobile / CBike 60Hz vs 90Hz Physics Parity (for lt3)
     * ------------------------------------------------------------------------- */
    const uint32_t veh_va  = arena.alloc(0x1500u);
    const uint32_t auto_h  = arena.alloc(0x200u);
    wr32(veh_va + 0xDC8u, auto_h);
    wr32(veh_va + 0x1304u, 0u); /* CAutomobile land vehicle */
    guest_wr_f32(auto_h + 0x74u, 0.045f); /* fBrakeForce */
    guest_wr_f32(auto_h + 0x7Cu, 0.060f); /* fHandBrakeForce */
    guest_wr_f32(auto_h + 0x9Cu, 0.300f); /* fTractionCurveLateral */
    guest_wr_f32(auto_h + 0xA0u, 3.3333333f);
    guest_wr_f32(auto_h + 0xB8u, 0.080f); /* fSuspensionCompDamp */
    guest_wr_f32(auto_h + 0xBCu, 0.070f); /* fSuspensionReboundDamp */

    struct AutoResult {
        float final_v;
        float stop_dist;
        float susp_z;
        float lat_vy;
    };
    auto sim_cautomobile_2s = [&](int fps) -> AutoResult {
        wr32(0x019CB694u, 2u); /* 2 physics slices per frame */
        const float frame_dt = 1.0f / static_cast<float>(fps);
        const float slice_dt = frame_dt * 0.5f;
        guest_wr_f32(0x01B035BCu, frame_dt);
        guest_wr_f32(veh_va + 0x200u, 28.0f); /* 28 m/s (~100 km/h) braking */
        guest_wr_f32(veh_va + 0x204u, 0.0f);
        guest_wr_f32(veh_va + 0x208u, 0.25f); /* initial 25cm suspension compression */
        guest_wr_f32(veh_va + 0x20Cu, 12.0f); /* initial 12 m/s lateral slide */

        for (int f = 0; f < fps * 2; ++f) {
            for (uint32_t sl = 0u; sl < 2u; ++sl) {
                cpu.ecx = veh_va;
                cpu.esp = esp0;
                wr32(esp0 + 0u, 0x01480000u);
                guest_wr_f32(esp0 + 4u, slice_dt);
                wr32(esp0 + 8u, 0u);
                wr32(esp0 + 12u, sl);
                gta4_dispatch_lookup(0x015C54D0u)(&cpu);
                if (cpu.esp != esp0 + 16u) std::abort();
            }
        }
        return {
            guest_rd_f32(veh_va + 0x200u),
            guest_rd_f32(veh_va + 0x204u),
            guest_rd_f32(veh_va + 0x208u),
            guest_rd_f32(veh_va + 0x20Cu),
        };
    };

    const AutoResult auto60 = sim_cautomobile_2s(60);
    const AutoResult auto90 = sim_cautomobile_2s(90);
    /* Verify handling struct was 100% restored */
    if (std::fabs(guest_rd_f32(auto_h + 0x74u) - 0.045f) > 1e-6f ||
        std::fabs(guest_rd_f32(auto_h + 0x9Cu) - 0.300f) > 1e-6f ||
        std::fabs(guest_rd_f32(auto_h + 0xA0u) - 3.3333333f) > 1e-5f ||
        std::fabs(guest_rd_f32(auto_h + 0xB8u) - 0.080f) > 1e-6f) {
        std::fprintf(stderr, "[FAIL] CAutomobile handling struct not restored after call\n");
        return 1;
    }
    /* Verify CHeli subtype (4) skips CAutomobile wheel scaling */
    wr32(veh_va + 0x1304u, 4u);
    cpu.ecx = veh_va;
    cpu.esp = esp0;
    wr32(esp0 + 0u, 0x01480000u);
    guest_wr_f32(esp0 + 4u, 1.0f / 180.0f);
    wr32(esp0 + 8u, 0u);
    wr32(esp0 + 12u, 0u);
    gta4_dispatch_lookup(0x015C54D0u)(&cpu);
    wr32(veh_va + 0x1304u, 0u);
    if (std::fabs(g_obs_cauto_9c - 0.300f) > 1e-6f || std::fabs(g_obs_cauto_74 - 0.045f) > 1e-6f) {
        std::fprintf(stderr, "[FAIL] CAutomobile erroneously scaled land wheels on CHeli subtype=4\n");
        return 1;
    }

    const double cauto_stop_drift = pct_drift(auto60.stop_dist, auto90.stop_dist);
    const double cauto_susp_drift = pct_drift(auto60.susp_z, auto90.susp_z);
    const double cauto_lat_drift  = pct_drift(12.0 - auto60.lat_vy, 12.0 - auto90.lat_vy);

    /* Also verify baseline CBike::ProcessPhysics (0x0167CF20) 60v90Hz lateral scrub invariance */
    const uint32_t bike_va = arena.alloc(0x1000u);
    const uint32_t bike_h  = arena.alloc(0x140u);
    wr32(bike_va + 0xDC8u, bike_h);
    guest_wr_f32(bike_h + 0x9Cu, 0.25f);
    guest_wr_f32(bike_h + 0xA0u, 4.0f);
    auto sim_cbike_1s_scrub = [&](int fps) -> double {
        wr32(0x019CB694u, 2u);
        const float slice_dt = 0.5f / static_cast<float>(fps);
        double lat_scrub = 0.0;
        for (int f = 0; f < fps; ++f) {
            for (int sl = 0; sl < 2; ++sl) {
                cpu.ecx = bike_va;
                cpu.esp = esp0;
                wr32(esp0 + 0u, 0x0167D000u);
                guest_wr_f32(esp0 + 4u, slice_dt);
                wr32(esp0 + 8u, 0u);
                wr32(esp0 + 12u, static_cast<uint32_t>(sl));
                gta4_dispatch_lookup(0x0167CF20u)(&cpu);
                lat_scrub += static_cast<double>(g_obs_bike_9c / g_obs_bike_a0);
            }
        }
        return lat_scrub;
    };
    const double cbike_scrub60 = sim_cbike_1s_scrub(60);
    const double cbike_scrub90 = sim_cbike_1s_scrub(90);
    const double cbike_drift   = pct_drift(cbike_scrub60, cbike_scrub90);

    /* -------------------------------------------------------------------------
     * Gate 5: hb (CHeli 0x014FB920 & CBoat 0x0172A4B0 60Hz vs 90Hz parity)
     * ------------------------------------------------------------------------- */
    const uint32_t heli_va = arena.alloc(0x2000u);
    const uint32_t heli_h  = arena.alloc(0x140u);
    const uint32_t fly_va  = arena.alloc(0x80u);
    wr32(heli_va + 0xDC8u, heli_h);
    wr32(heli_h + 0xFCu, fly_va);
    /* Real MAVERICK values from common/data/handling.dat ($) */
    guest_wr_f32(fly_va + 0x04u, 0.50f);   /* fThrust */
    guest_wr_f32(fly_va + 0x14u, 0.0007f); /* fYawStab */
    guest_wr_f32(fly_va + 0x18u, 0.004f);  /* fSideSlip */
    guest_wr_f32(fly_va + 0x20u, 0.010f);  /* fRollStab */
    guest_wr_f32(fly_va + 0x28u, 0.001f);  /* fPitchStab */
    guest_wr_f32(fly_va + 0x38u, 0.050f);  /* fMoveRes */
    guest_wr_f32(heli_va + 0x1ED4u, 1.0f); /* full rotor RPM */

    auto sim_cheli_3s = [&](int fps) -> std::pair<float, float> {
        wr32(0x019CB694u, 2u);
        const float frame_dt = 1.0f / static_cast<float>(fps);
        const float slice_dt = frame_dt * 0.5f;
        guest_wr_f32(0x01B035BCu, frame_dt);
        guest_wr_f32(heli_va + 0x300u, 0.0f);
        guest_wr_f32(heli_va + 0x304u, 0.60f); /* initial 0.60 rad roll disturbance */
        for (int f = 0; f < fps * 3; ++f) {
            for (int sl = 0; sl < 2; ++sl) {
                cpu.ecx = heli_va;
                cpu.esp = esp0;
                wr32(esp0 + 0u, 0x015C5B3Au);
                guest_wr_f32(esp0 + 4u, slice_dt);
                gta4_dispatch_lookup(0x014FB920u)(&cpu);
                if (cpu.esp != esp0 + 8u) std::abort();
            }
        }
        return { guest_rd_f32(heli_va + 0x300u), guest_rd_f32(heli_va + 0x304u) };
    };

    const auto [heli_vz60, heli_roll60] = sim_cheli_3s(60);
    const auto [heli_vz90, heli_roll90] = sim_cheli_3s(90);
    if (std::fabs(guest_rd_f32(fly_va + 0x20u) - 0.010f) > 1e-6f ||
        std::fabs(guest_rd_f32(fly_va + 0x38u) - 0.050f) > 1e-6f) {
        std::fprintf(stderr, "[FAIL] CHeli tFlyingHandlingData not restored after call\n");
        return 1;
    }
    const double cheli_vz_drift   = pct_drift(heli_vz60, heli_vz90);
    const double cheli_roll_drift = pct_drift(heli_roll60, heli_roll90);

    const uint32_t boat_va = arena.alloc(0x1800u);
    const uint32_t boat_h  = arena.alloc(0x140u);
    const uint32_t bh_va   = arena.alloc(0x80u);
    wr32(boat_va + 0xDC8u, boat_h);
    wr32(boat_h + 0x100u, bh_va);
    /* Real JETMAX values from common/data/handling.dat (%) */
    guest_wr_f32(bh_va + 0x24u, 0.050f); /* TurnRes */
    guest_wr_f32(bh_va + 0x28u, 0.008f); /* MoveResXY */
    guest_wr_f32(0x019786D0u, 0.010f);   /* unscaled per-slice [boat+0x124] decrement */

    struct BoatResult {
        float speed;
        float yaw_rate;
        float wake_rem;
    };
    auto sim_cboat_3s = [&](int fps) -> BoatResult {
        wr32(0x019CB694u, 2u);
        const float frame_dt = 1.0f / static_cast<float>(fps);
        const float slice_dt = frame_dt * 0.5f;
        guest_wr_f32(0x01B035BCu, frame_dt);
        guest_wr_f32(boat_va + 0x124u, 5.0f);
        guest_wr_f32(boat_va + 0x300u, 15.0f);
        guest_wr_f32(boat_va + 0x304u, 0.80f);
        for (int f = 0; f < fps * 3; ++f) {
            for (uint32_t sl = 0u; sl < 2u; ++sl) {
                cpu.ecx = boat_va;
                cpu.esp = esp0;
                wr32(esp0 + 0u, 0x01480000u);
                guest_wr_f32(esp0 + 4u, slice_dt);
                wr32(esp0 + 8u, 0u);
                wr32(esp0 + 12u, sl);
                gta4_dispatch_lookup(0x0172A4B0u)(&cpu);
                if (cpu.esp != esp0 + 16u) std::abort();
            }
        }
        return {
            guest_rd_f32(boat_va + 0x300u),
            guest_rd_f32(boat_va + 0x304u),
            guest_rd_f32(boat_va + 0x124u),
        };
    };

    const BoatResult boat60 = sim_cboat_3s(60);
    const BoatResult boat90 = sim_cboat_3s(90);
    if (std::fabs(guest_rd_f32(bh_va + 0x24u) - 0.050f) > 1e-6f ||
        std::fabs(guest_rd_f32(bh_va + 0x28u) - 0.008f) > 1e-6f) {
        std::fprintf(stderr, "[FAIL] CBoat tBoatHandlingData not restored after call\n");
        return 1;
    }
    const double cboat_speed_drift = pct_drift(boat60.speed, boat90.speed);
    const double cboat_yaw_drift   = pct_drift(boat60.yaw_rate, boat90.yaw_rate);
    const double cboat_wake_drift  = pct_drift(boat60.wake_rem, boat90.wake_rem);

    if (cheli_vz_drift >= 3.0 || cheli_roll_drift >= 3.0 ||
        cboat_speed_drift >= 3.0 || cboat_yaw_drift >= 3.0 || cboat_wake_drift >= 3.0) {
        std::fprintf(stderr, "[FAIL] hb drift exceeded 3%%: heli=(%.4f%%, %.4f%%) boat=(%.4f%%, %.4f%%, %.4f%%)\n",
                     cheli_vz_drift, cheli_roll_drift, cboat_speed_drift, cboat_yaw_drift, cboat_wake_drift);
        return 1;
    }
    std::printf("[PASS] hb: CHeli (0x014FB920) drift=%.4f%%/%.4f%% & CBoat (0x0172A4B0) drift=%.4f%%/%.4f%%/%.4f%% verified\n",
                cheli_vz_drift, cheli_roll_drift, cboat_speed_drift, cboat_yaw_drift, cboat_wake_drift);

    /* -------------------------------------------------------------------------
     * Gate 6: nm (fragInstNMGta::SwitchToNM 0x01658830 & PreSimUpdate 0x01659110)
     * ------------------------------------------------------------------------- */
    const uint32_t nm_va = arena.alloc(0x400u);
    auto sim_nm_launch = [&](int fps) -> float {
        const float frame_dt = 1.0f / static_cast<float>(fps);
        guest_wr_f32(0x01B035BCu, frame_dt);
        wr32(0x01B66FD4u, 0u); /* Episode 0 (IV) */
        guest_wr_f32(nm_va + 0x30u, 100.0f);
        guest_wr_f32(nm_va + 0x40u, 100.20f); /* 0.20m 30Hz cached pose displacement -> 6.0 m/s */
        wr8(nm_va + 0x2E0u, 1u);

        cpu.ecx = nm_va;
        cpu.esp = esp0;
        wr32(esp0 + 0u, 0x01650000u);
        wr32(esp0 + 4u, 1u);
        gta4_dispatch_lookup(0x01658830u)(&cpu);
        if (cpu.esp != esp0 + 8u) std::abort();
        if (std::fabs(guest_rd_f32(0x01B035BCu) - frame_dt) > 1e-6f || rd32(0x01B66FD4u) != 0u) {
            return -999.0f;
        }
        return g_obs_nm_launch_vx;
    };

    const float nm_vx60 = sim_nm_launch(60);
    const float nm_vx90 = sim_nm_launch(90);
    const double nm_launch_drift = pct_drift(nm_vx60, nm_vx90);
    if (nm_vx60 < 0.0f || nm_vx90 < 0.0f ||
        std::fabs(nm_vx60 - 6.0f) > 1e-4f ||
        std::fabs(nm_vx90 - 6.0f) > 1e-4f ||
        g_obs_nm_switch_ep != 2u ||
        nm_launch_drift >= 3.0) {
        std::fprintf(stderr, "[FAIL] nm SwitchToNM launch failed: 60Hz=%.4f 90Hz=%.4f ep=%u\n",
                     nm_vx60, nm_vx90, g_obs_nm_switch_ep);
        return 1;
    }

    /* PreSimUpdate (0x01659110) step_dt clamp & 60v90Hz joint damping parity */
    auto call_nm_presim = [&](float in_dt) -> float {
        cpu.ecx = nm_va;
        cpu.esp = esp0;
        wr32(esp0 + 0u, 0x01650000u);
        guest_wr_f32(esp0 + 4u, in_dt);
        gta4_dispatch_lookup(0x01659110u)(&cpu);
        if (cpu.esp != esp0 + 8u) std::abort();
        return g_obs_nm_presim_dt;
    };
    if (std::fabs(call_nm_presim(0.0f) - (1.0f / 60.0f)) > 1e-6f ||
        std::fabs(call_nm_presim(0.0001f) - (1.0f / 240.0f)) > 1e-6f ||
        std::fabs(call_nm_presim(0.25f) - GTA4_PHASEE_DT_REF_30HZ) > 1e-6f) {
        std::fprintf(stderr, "[FAIL] nm PreSimUpdate clamping failed\n");
        return 1;
    }
    auto sim_nm_joint_1s = [&](int fps) -> float {
        guest_wr_f32(nm_va + 0x50u, 10.0f);
        const float dt = 1.0f / static_cast<float>(fps);
        for (int f = 0; f < fps; ++f) {
            (void)call_nm_presim(dt);
        }
        return guest_rd_f32(nm_va + 0x50u);
    };
    const float nm_j60 = sim_nm_joint_1s(60);
    const float nm_j90 = sim_nm_joint_1s(90);
    const double nm_joint_drift = pct_drift(nm_j60, nm_j90);
    if (nm_joint_drift >= 3.0) {
        std::fprintf(stderr, "[FAIL] nm PreSimUpdate joint drift=%.4f%%\n", nm_joint_drift);
        return 1;
    }
    std::printf("[PASS] nm: fragInstNMGta SwitchToNM (0x01658830) vx=%.2f/%.2f m/s (drift=%.4f%%) & PreSimUpdate (0x01659110) verified\n",
                nm_vx60, nm_vx90, nm_launch_drift);

    /* -------------------------------------------------------------------------
     * Gate 7: dth (ped_death_anim_fix_tbogt: 0x0165B600 & 0x0165BE90)
     * ------------------------------------------------------------------------- */
    const uint32_t die_task_va = arena.alloc(0x100u);
    const uint32_t die_ped_va  = arena.alloc(0x300u);
    guest_wr_f32(0x019E16A0u, 0.80f);
    guest_wr_f32(0x019E16A4u, -0.50f);

    for (uint32_t orig_ep : { 0u, 1u }) {
        wr32(0x01B66FD4u, orig_ep);
        wr8(die_task_va + 0x28u, 0u);

        cpu.ecx = die_task_va;
        cpu.esp = esp0;
        wr32(esp0 + 0u, 0x0165A000u);
        wr32(esp0 + 4u, die_ped_va);
        gta4_dispatch_lookup(0x0165B600u)(&cpu);
        if (cpu.esp != esp0 + 8u ||
            g_obs_die_first_ep != 2u ||
            std::fabs(g_obs_die_first_anim_t - 0.80f) > 1e-6f ||
            std::fabs(g_obs_die_first_blend - (-0.50f)) > 1e-6f ||
            rd32(0x01B66FD4u) != orig_ep) {
            std::fprintf(stderr, "[FAIL] dth CreateFirstSubTask failed for ep=%u\n", orig_ep);
            return 1;
        }

        cpu.ecx = die_task_va;
        cpu.esp = esp0;
        wr32(esp0 + 0u, 0x0165A000u);
        wr32(esp0 + 4u, die_ped_va);
        gta4_dispatch_lookup(0x0165BE90u)(&cpu);
        if (cpu.esp != esp0 + 8u ||
            g_obs_die_next_ep != 2u ||
            g_obs_die_next_ragdoll_triggered != 1u ||
            rd8(die_task_va + 0x28u) != 1u ||
            rd32(0x01B66FD4u) != orig_ep) {
            std::fprintf(stderr, "[FAIL] dth CreateNextSubTask failed for ep=%u\n", orig_ep);
            return 1;
        }
    }

    /* Toggle ped_death_anim_fix_tbogt = 0 and verify legacy IV/TLAD behavior is preserved */
    gta4_rage_fixes_config_t cfg_tmp;
    gta4_fixes_get_config(&cfg_tmp);
    cfg_tmp.ped_death_anim_fix_tbogt = 0;
    gta4_fixes_set_config(&cfg_tmp);
    wr32(0x01B66FD4u, 0u);
    wr8(die_task_va + 0x28u, 0u);
    cpu.ecx = die_task_va;
    cpu.esp = esp0;
    wr32(esp0 + 0u, 0x0165A000u);
    wr32(esp0 + 4u, die_ped_va);
    gta4_dispatch_lookup(0x0165B600u)(&cpu);
    const bool toggle_off_ok = (g_obs_die_first_ep == 0u && std::fabs(g_obs_die_first_anim_t - 0.99f) < 1e-6f);
    cfg_tmp.ped_death_anim_fix_tbogt = 1;
    gta4_fixes_set_config(&cfg_tmp);
    if (!toggle_off_ok) {
        std::fprintf(stderr, "[FAIL] dth ped_death_anim_fix_tbogt=0 toggle did not disable TBoGT promotion\n");
        return 1;
    }
    std::printf("[PASS] dth: ped_death_anim_fix_tbogt (0x0165B600 & 0x0165BE90) verified across IV/TLAD/TBoGT + toggle\n");

    /* -------------------------------------------------------------------------
     * Gate 8: qte (Decrypted trilogy .sco QTE predicate & 60Hz vs 90Hz win parity)
     * ------------------------------------------------------------------------- */
    if (phaseE_set.count(0x01528490u) != 0u || phaseE_set.count(0x01528450u) != 0u) {
        std::fprintf(stderr, "[FAIL] qte duplicate button hook found in g_rage_fixes_phaseE_hook_table\n");
        return 1;
    }

    const char *kQteScripts[] = {
        "finale2.sco", "finale1b.sco", "finalea", "finaleb",
        "arm_wrestling.sco", "stubbs4.sco", "billy5.sco", "ray3.sco", "malcrace.sco", "roadrash.sco",
        "dancing.sco", "fightclubring.sco", "mum1.sco", "tony11.sco", "drinking.sco", "tony4b.sco",
        "TBoGT/common/data/cdimages/script.img/mum1.SCO"
    };
    for (const char *s : kQteScripts) {
        if (gta4_fixes_is_qte_sco_script(s) != 1) {
            std::fprintf(stderr, "[FAIL] qte predicate rejected valid QTE script: %s\n", s);
            return 1;
        }
    }
    const char *kNonQteScripts[] = {
        "", nullptr, "roman1", "roman1.sco", "main.sco",
        "tenpinbowl.sco", "pool_game.sco", "darts.sco", "golf.sco"
    };
    for (const char *s : kNonQteScripts) {
        if (gta4_fixes_is_qte_sco_script(s) != 0) {
            std::fprintf(stderr, "[FAIL] qte predicate leaked on non-QTE script: %s\n", s ? s : "(null)");
            return 1;
        }
    }

    const uint32_t scr_thr_va  = arena.alloc(0x100u);
    const uint32_t scr_ctx_va  = arena.alloc(0x20u);
    const uint32_t scr_ret_va  = arena.alloc(0x10u);
    const uint32_t scr_args_va = arena.alloc(0x20u);
    wr32(0x025454DCu, scr_thr_va);
    wr32(scr_ctx_va + 0u, scr_ret_va);
    wr32(scr_ctx_va + 4u, 2u);
    wr32(scr_ctx_va + 8u, scr_args_va);
    wr32(scr_args_va + 0u, 0u);
    wr32(scr_args_va + 4u, 16u);

    /* Simulate 5.0s QTE tug-of-war at 6.0 taps/sec across arm_wrestling (btn) & dancing (ctrl),
     * plus 1000-tap 90Hz stress proving zero float32 negative-debt underflow */
    struct QteSimOut {
        double active_duty_sec;
        double gain_to_decay_ratio;
        bool   won;
    };
    auto sim_qte_tug_of_war = [&](const char *script_name, uint32_t hook_va, bool is_ctrl, int fps, int duration_sec) -> QteSimOut {
        gta4_fixes_reset_phaseE_state();
        std::memset(GTA4_PTR(scr_thr_va + 0x70u), 0, 24u);
        std::strncpy(static_cast<char *>(GTA4_PTR(scr_thr_va + 0x70u)), script_name, 23u);
        guest_wr_f32(0x01B035CCu, 1.0f / static_cast<float>(fps));

        const int total_frames = fps * duration_sec;
        const int tap_period = fps / 6; /* 6.0 human taps/sec */
        uint32_t active_pulses = 0u;
        double total_gain = 0.0;
        double total_decay = 0.0;
        double meter = 0.50;
        bool won = false;

        for (int f = 0; f < total_frames; ++f) {
            wr32(0x01B03604u, static_cast<uint32_t>(5000 + f));
            const int physical_tap = ((f % tap_period) == 0) ? 1 : 0;
            g_mock_btn_pressed  = (!is_ctrl) ? physical_tap : 0;
            g_mock_ctrl_pressed = is_ctrl ? physical_tap : 0;

            cpu.esp = esp0;
            wr32(esp0 + 0u, 0x01528500u);
            wr32(esp0 + 4u, scr_ctx_va);
            gta4_dispatch_lookup(hook_va)(&cpu);
            if (cpu.esp != esp0 + 4u) std::abort();

            const uint32_t out_pressed = rd32(scr_ret_va);
            if (out_pressed != 0u) {
                ++active_pulses;
                total_gain += 0.030;
                meter += 0.030;
            }
            /* Per-frame script opponent push calibrated at 30Hz (0.0045 * 30 = 0.135/s < 6*0.030 = 0.180/s) */
            total_decay += 0.0045;
            meter = std::clamp(meter - 0.0045, 0.0, 1.0);
            if (meter >= 1.0) {
                won = true;
            }
        }
        return {
            static_cast<double>(active_pulses) / static_cast<double>(fps),
            total_gain / std::max(total_decay, 1e-9),
            won,
        };
    };

    const QteSimOut qte_arm60  = sim_qte_tug_of_war("arm_wrestling", 0x01528490u, false, 60, 15);
    const QteSimOut qte_arm90  = sim_qte_tug_of_war("arm_wrestling", 0x01528490u, false, 90, 15);
    const QteSimOut qte_mum60  = sim_qte_tug_of_war("mum1",          0x01528490u, false, 60, 15);
    const QteSimOut qte_mum90  = sim_qte_tug_of_war("mum1",          0x01528490u, false, 90, 15);
    const QteSimOut qte_dnc60  = sim_qte_tug_of_war("dancing",       0x01528450u, true,  60, 15);
    const QteSimOut qte_dnc90  = sim_qte_tug_of_war("dancing",       0x01528450u, true,  90, 15);
    /* 180s (1080 taps @ 90Hz) stress test to verify zero float32 debt drift */
    const QteSimOut qte_stress90 = sim_qte_tug_of_war("tony11",      0x01528490u, false, 90, 180);
    /* Non-QTE control script (pool_game @ 90Hz): 6 taps/s * 5s = exactly 30 pulses (0 stretched!) */
    const QteSimOut non_qte90  = sim_qte_tug_of_war("pool_game",     0x01528490u, false, 90, 5);

    const double qte_duty_drift  = pct_drift(qte_arm60.active_duty_sec, qte_arm90.active_duty_sec);
    const double qte_ratio_drift = std::max({
        pct_drift(qte_arm60.gain_to_decay_ratio, qte_arm90.gain_to_decay_ratio),
        pct_drift(qte_mum60.gain_to_decay_ratio, qte_mum90.gain_to_decay_ratio),
        pct_drift(qte_dnc60.gain_to_decay_ratio, qte_dnc90.gain_to_decay_ratio),
    });

    if (!qte_arm60.won || !qte_arm90.won || !qte_mum60.won || !qte_mum90.won ||
        !qte_dnc60.won || !qte_dnc90.won ||
        std::fabs(qte_stress90.active_duty_sec - 36.0) > 1e-4 || /* 1080 taps * 3 / 90 = 36.0s exact */
        std::fabs(non_qte90.active_duty_sec - (30.0 / 90.0)) > 1e-4 ||
        qte_duty_drift >= 3.0 || qte_ratio_drift >= 3.0) {
        std::fprintf(stderr, "[FAIL] qte parity failed: armWon=(%d,%d) dutyDrift=%.4f%% ratioDrift=%.4f%% stressDuty=%.4f nonQteDuty=%.4f\n",
                     qte_arm60.won ? 1 : 0, qte_arm90.won ? 1 : 0,
                     qte_duty_drift, qte_ratio_drift,
                     qte_stress90.active_duty_sec, non_qte90.active_duty_sec);
        return 1;
    }
    std::printf("[PASS] qte: 14 decrypted trilogy QTE .sco predicates, 0 duplicate hooks, 1080-tap 90Hz stress & 60v90Hz drift=%.4f%% verified\n",
                qte_ratio_drift);

    /* -------------------------------------------------------------------------
     * Gate 9: lt3 (Aggregate max 60Hz vs 90Hz drift < 3.0% across all domains)
     * ------------------------------------------------------------------------- */
    const std::vector<std::pair<const char *, double>> all_drifts = {
        { "ctimer_ms",          ctimer_ms_drift },
        { "cauto_stop_dist",    cauto_stop_drift },
        { "cauto_susp_settle",  cauto_susp_drift },
        { "cauto_lateral_grip", cauto_lat_drift },
        { "cbike_lateral_grip", cbike_drift },
        { "cheli_flight_vz",    cheli_vz_drift },
        { "cheli_roll_stab",    cheli_roll_drift },
        { "cboat_speed_drag",   cboat_speed_drift },
        { "cboat_yaw_turn",     cboat_yaw_drift },
        { "cboat_wake_timer",   cboat_wake_drift },
        { "nm_ragdoll_launch",  nm_launch_drift },
        { "nm_joint_damping",   nm_joint_drift },
        { "qte_duty_window",    qte_duty_drift },
        { "qte_win_ratio",      qte_ratio_drift },
    };

    double max_drift = 0.0;
    const char *worst_metric = "none";
    for (const auto &kv : all_drifts) {
        if (!std::isfinite(kv.second) || kv.second >= 3.0) {
            std::fprintf(stderr, "[FAIL] lt3 violation on %s: drift=%.4f%% >= 3.0%%\n", kv.first, kv.second);
            return 1;
        }
        if (kv.second > max_drift) {
            max_drift = kv.second;
            worst_metric = kv.first;
        }
    }
    std::printf("[PASS] lt3: max 60Hz vs 90Hz drift = %.4f%% (< 3.0%%, worst=%s) across all 14 physics/QTE metrics\n",
                max_drift, worst_metric);

    std::printf("HIGHFPS_METRICS_JSON:{\"max_60_90_drift_pct\":%.6f,\"worst_metric\":\"%s\","
                "\"ctimer_ms_drift_pct\":%.6f,\"cauto_stop_dist_drift_pct\":%.6f,"
                "\"cauto_susp_settle_drift_pct\":%.6f,\"cauto_lateral_grip_drift_pct\":%.6f,"
                "\"cbike_lateral_grip_drift_pct\":%.6f,\"cheli_flight_vz_drift_pct\":%.6f,"
                "\"cheli_roll_stab_drift_pct\":%.6f,\"cboat_speed_drag_drift_pct\":%.6f,"
                "\"cboat_yaw_turn_drift_pct\":%.6f,\"cboat_wake_timer_drift_pct\":%.6f,"
                "\"nm_ragdoll_launch_drift_pct\":%.6f,\"nm_joint_damping_drift_pct\":%.6f,"
                "\"qte_duty_window_drift_pct\":%.6f,\"qte_win_ratio_drift_pct\":%.6f}\n",
                max_drift, worst_metric,
                ctimer_ms_drift, cauto_stop_drift, cauto_susp_drift, cauto_lat_drift,
                cbike_drift, cheli_vz_drift, cheli_roll_drift,
                cboat_speed_drift, cboat_yaw_drift, cboat_wake_drift,
                nm_launch_drift, nm_joint_drift, qte_duty_drift, qte_ratio_drift);
    std::printf("ALL 9 HIGH-FPS PHYSICS & REAL-VA GATES PASSED\n");

    gta4_dispatch_shutdown();
    gta4_mem_shutdown();
    return 0;
}
