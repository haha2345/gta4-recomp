#!/usr/bin/env bash
# tools/android/run_y700_multiscene.sh
#
# Automated multi-scene & official -benchmark runner for Lenovo Legion Y700 Gen5
# (TB323FU, SM8850P, Adreno 840, Android 16).
#
# Captures /tmp/y700_<scene>.png screenshots, summarizes [RP6_TELEM] + Present()
# + Adreno/DXVK guard logs + dumpsys display active mode, and pulls Benchmark*.txt.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

# shellcheck source=_env.sh
source "$SCRIPT_DIR/_env.sh"

PKG_NAME="com.gta4recomp"
ACTIVITY_NAME="$PKG_NAME/.MainActivity"
SERIAL="${GTA4_ADB_SERIAL:-}"
DEVICE_DIR="${GTA4_DEVICE_DIR:-/sdcard/Download/GTAIV}"
OUT_DIR="/tmp"
SCENE_ARG="bench_iv"
DXVK_ENV=""
DXVK_OVERRIDE=""
EPISODE_ARG=""
FPS_ARG=""
POWER_ARG=""
CLEAR_CACHE=0
COLLECT_SECS=8
BOOT_TIMEOUT_SECS=120
MAX_RUN_SECS=540
KEEP_RUNNING=0

usage() {
    cat <<'EOF'
Usage: tools/android/run_y700_multiscene.sh [options]

Options:
  --scene <name>       Scene(s): all | bench_iv | bench_tlad | r1_dock | r2_rain | r3_heli | r4_city | r6_eflc |
                       star_junction | star_junction_night | star_junction_day | tbogt_star_junction
                       (default: bench_iv)
  --dxvk-env "<kv>"    Semicolon-separated env overrides passed via Intent extra dxvk_env
                       (e.g. "GTA4_ALLOW_HOST_CACHED_VK_MEM=0;GTA4_NO_NEON_ALL=1")
  --dxvk-override "<kv>"
                       Semicolon-separated DXVK_CONFIG overrides passed via Intent extra dxvk_override
                       (e.g. "dxvk.useRawSsbo = False; d3d9.lenientClear = False")
  --episode <ep>       Override episode: 0|1|2 or iv|tlad|tbogt
  --fps <hz>           Target FPS: 60 | 90 | 120 | 165 | 0 (unlocked)
  --power <mode>       GPU power mode: 0 (Eco) | 1 (Balanced ADPF) | 2 (Max Turbo)
  --clear-cache        Wipe app state + dxvk_shader_cache/*.dxvk.bin via pm clear (re-grants storage)
  --keep-running       Keep com.gta4recomp running after scene capture (default: force-stop after capture)
  --collect-secs <N>   Steady-state telemetry window after 3D begins (default: 8)
  --timeout-secs <N>   Max seconds to wait for 3D scene load (default: 120)
  --max-run-secs <N>   Hard safety auto-exit cap in seconds (clamped <= 600, default: 540)
  --out-dir <dir>      Output directory for screenshots & logs (default: /tmp)
  --device-dir <dir>   Device BYOG directory (default: /sdcard/Download/GTAIV)
  --serial, -s <id>    ADB device serial
  -h, --help           Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --scene)         SCENE_ARG="$2"; shift 2 ;;
        --dxvk-env)      DXVK_ENV="$2"; shift 2 ;;
        --dxvk-override) DXVK_OVERRIDE="$2"; shift 2 ;;
        --episode)       EPISODE_ARG="$2"; shift 2 ;;
        --fps)           FPS_ARG="$2"; shift 2 ;;
        --power)         POWER_ARG="$2"; shift 2 ;;
        --clear-cache)   CLEAR_CACHE=1; shift ;;
        --keep-running)  KEEP_RUNNING=1; shift ;;
        --collect-secs)  COLLECT_SECS="$2"; shift 2 ;;
        --timeout-secs)  BOOT_TIMEOUT_SECS="$2"; shift 2 ;;
        --max-run-secs)  MAX_RUN_SECS="$2"; shift 2 ;;
        --out-dir)       OUT_DIR="$2"; shift 2 ;;
        --device-dir)    DEVICE_DIR="$2"; shift 2 ;;
        --serial|-s)     SERIAL="$2"; shift 2 ;;
        -h|--help)       usage; exit 0 ;;
        *)
            echo "[ERR] Unknown argument: $1" >&2
            usage >&2
            exit 2 ;;
    esac
done

if [[ "$MAX_RUN_SECS" -gt 600 ]]; then
    MAX_RUN_SECS=600
fi
if [[ "$MAX_RUN_SECS" -lt 15 ]]; then
    MAX_RUN_SECS=15
fi

mkdir -p "$OUT_DIR"

ADB_ARGS=()
if [[ -n "$SERIAL" ]]; then
    ADB_ARGS=(-s "$SERIAL")
fi

adb_cmd() {
    "$ADB_BIN" "${ADB_ARGS[@]}" "$@"
}

cleanup_on_exit() {
    if [[ "$KEEP_RUNNING" -eq 0 && -n "${ADB_BIN:-}" ]]; then
        "$ADB_BIN" "${ADB_ARGS[@]}" shell am force-stop "$PKG_NAME" >/dev/null 2>&1 || true
    fi
}
trap cleanup_on_exit EXIT INT TERM

if [[ -z "$SERIAL" ]]; then
    SERIAL="$("$ADB_BIN" devices | awk '$2 == "device" {print $1; exit}')"
    if [[ -z "$SERIAL" ]]; then
        echo "[ERR] No authorized Android device connected via $ADB_BIN." >&2
        exit 1
    fi
    ADB_ARGS=(-s "$SERIAL")
fi

echo "[OK] Target ADB device: $SERIAL ($(adb_cmd shell getprop ro.product.model | tr -d '\r'))"

resolve_episode_name() {
    case "$(gta4_tolower "$1")" in
        0|iv)    echo "iv" ;;
        1|tlad)  echo "tlad" ;;
        2|tbogt) echo "tbogt" ;;
        *)
            echo "[ERR] Invalid --episode '$1' (expected 0|1|2 or iv|tlad|tbogt)" >&2
            exit 2 ;;
    esac
}

resolve_fps_idx() {
    case "$1" in
        60)  echo 0 ;;
        90)  echo 1 ;;
        120) echo 2 ;;
        165) echo 3 ;;
        0)   echo 4 ;;
        *)
            echo "[ERR] Invalid --fps '$1' (expected 60|90|120|165|0)" >&2
            exit 2 ;;
    esac
}

clear_shader_cache_if_requested() {
    if [[ "$CLEAR_CACHE" -ne 1 ]]; then
        return 0
    fi
    echo "[INFO] Verifying player userdata vault before pm clear..."
    bash "$SCRIPT_DIR/migrate_y700_userdata.sh" --verify --profile player --serial "$SERIAL" --game-dir "$DEVICE_DIR"
    echo "[INFO] Clearing app state & DXVK shader cache on $SERIAL..."
    adb_cmd shell pm clear "$PKG_NAME" >/dev/null
    adb_cmd shell appops set --uid "$PKG_NAME" MANAGE_EXTERNAL_STORAGE allow
    local appops_check
    appops_check="$(adb_cmd shell appops get "$PKG_NAME" MANAGE_EXTERNAL_STORAGE 2>/dev/null | tr -d '\r')"
    if ! printf '%s\n' "$appops_check" | grep -q 'allow'; then
        echo "[ERR] MANAGE_EXTERNAL_STORAGE not granted after pm clear: $appops_check" >&2
        exit 1
    fi
}

resolve_scenes() {
    if [[ "$SCENE_ARG" == "all" ]]; then
        echo "bench_iv r1_dock r2_rain r3_heli r4_city r6_eflc"
    else
        echo "${SCENE_ARG//,/ }"
    fi
}

scene_metadata() {
    # Sets: SCENE_KIND (bench|save), SCENE_DEFAULT_EP (iv|tlad|tbogt), SCENE_SAVE_SLOT (""|SGTA410..), SCENE_QA_ENV
    SCENE_QA_ENV=""
    case "$1" in
        bench_iv)
            SCENE_KIND="bench"; SCENE_DEFAULT_EP="iv"; SCENE_SAVE_SLOT="" ;;
        bench_tlad)
            SCENE_KIND="bench"; SCENE_DEFAULT_EP="tlad"; SCENE_SAVE_SLOT="" ;;
        r1_dock)
            SCENE_KIND="save"; SCENE_DEFAULT_EP="iv"; SCENE_SAVE_SLOT="SGTA410"; SCENE_QA_ENV="GTA4_QA_SCENE=water_harbor_night" ;;
        r2_rain)
            SCENE_KIND="save"; SCENE_DEFAULT_EP="tlad"; SCENE_SAVE_SLOT="SGTA411"; SCENE_QA_ENV="GTA4_QA_SCENE=star_junction_rain" ;;
        r3_heli)
            SCENE_KIND="save"; SCENE_DEFAULT_EP="iv"; SCENE_SAVE_SLOT="SGTA412"; SCENE_QA_ENV="GTA4_QA_SCENE=skyline_overlook" ;;
        r4_city)
            SCENE_KIND="save"; SCENE_DEFAULT_EP="tlad"; SCENE_SAVE_SLOT="SGTA413"; SCENE_QA_ENV="GTA4_QA_SCENE=star_junction_day" ;;
        r6_eflc)
            SCENE_KIND="save"; SCENE_DEFAULT_EP="tbogt"; SCENE_SAVE_SLOT="SGTA414"; SCENE_QA_ENV="GTA4_QA_SCENE=star_junction_night" ;;
        indoor_safehouse)
            SCENE_KIND="save"; SCENE_DEFAULT_EP="tlad"; SCENE_SAVE_SLOT="SGTA413" ;;
        star_junction|star_junction_night)
            SCENE_KIND="save"; SCENE_DEFAULT_EP="iv"; SCENE_SAVE_SLOT="SGTA412"; SCENE_QA_ENV="GTA4_QA_SCENE=star_junction_night" ;;
        star_junction_day)
            SCENE_KIND="save"; SCENE_DEFAULT_EP="iv"; SCENE_SAVE_SLOT="SGTA412"; SCENE_QA_ENV="GTA4_QA_SCENE=star_junction_day" ;;
        tbogt_star_junction)
            SCENE_KIND="save"; SCENE_DEFAULT_EP="tbogt"; SCENE_SAVE_SLOT="SGTA414"; SCENE_QA_ENV="GTA4_QA_SCENE=star_junction_night" ;;
        *)
            echo "[ERR] Unknown scene '$1' (expected all|bench_iv|bench_tlad|r1_dock|r2_rain|r3_heli|r4_city|r6_eflc|star_junction|star_junction_night|star_junction_day|tbogt_star_junction)" >&2
            exit 2 ;;
    esac
}

summarize_logcat() {
    local log_file="$1"
    python3 - "$log_file" <<'PY'
import re, sys, statistics

path = sys.argv[1]
with open(path, "r", encoding="utf-8", errors="replace") as f:
    lines = f.read().splitlines()

telem_line_re = re.compile(r"\[RP6_TELEM\]\s+(.*)$")
kv_re = re.compile(r"([A-Za-z0-9_]+)=([^\s]+)")
pres_re = re.compile(
    r"\[d3d9\] Present\(\) frame #(\d+) \(fdraws=(\d+) total_draws=(\d+) tex=(\d+) vb=(\d+) ib=(\d+) vs=(\d+) ps=(\d+)\)"
)
warp_re = re.compile(r"\[rgsc/QA\] Scene warp complete:.*frame=#(\d+)")
steady_re = re.compile(r"\[rgsc/QA\] Outdoor steady confirmed:.*frame=#(\d+)")
stutter_re = re.compile(r"\[STUTTER_DIAG\].*frame=#?(\d+)")

telem = []
presents = []
guards = []
errors = []
skip_lines = []
warp_lines = []
warp_frame = None
steady_frame = None
stutter_frames = []

for line in lines:
    if "[rage_fixes] Skipped" in line or "[rage_fixes] Frontend ready" in line:
        skip_lines.append(line.split("GTA4Native:", 1)[-1].strip())
    if ("[rgsc/QA] Scene warp complete" in line or
            "[rgsc/QA] Post-warp verified" in line or
            "[rgsc/QA] Detected script relocation" in line or
            "[rgsc/QA] Outdoor steady confirmed" in line):
        warp_lines.append(line.split("GTA4Native:", 1)[-1].strip())
        mw = warp_re.search(line)
        if mw:
            warp_frame = int(mw.group(1))
        msf = steady_re.search(line)
        if msf:
            steady_frame = int(msf.group(1))
    ms = stutter_re.search(line)
    if ms:
        stutter_frames.append(int(ms.group(1)))
    m = telem_line_re.search(line)
    if m:
        kv = dict(kv_re.findall(m.group(1)))
        if "frame" in kv and "fps" in kv:
            telem.append({
                "frame": int(float(kv["frame"])),
                "fps": float(kv["fps"]),
                "p99": float(kv.get("p99_ms", 0.0)),
                "gpu_ms": float(kv.get("gpu_ms", 0.0)),
                "gbuf_ms": float(kv.get("gbuf_ms", 0.0)),
                "gpu_p99": float(kv.get("gpu_p99", 0.0)),
                "watts": float(kv.get("watts", 0.0)),
                "soc": float(kv.get("soc_c", 0.0)),
                "skin": float(kv.get("skin_c", 0.0)),
                "cpu7": int(float(kv.get("cpu7_mhz", 0))),
                "cpu5": int(float(kv.get("cpu5_mhz", 0))),
                "kgsl_mhz": int(float(kv.get("kgsl_mhz", 0))),
                "kgsl_busy": int(float(kv.get("kgsl_busy", 0))),
                "oryon_mode": kv.get("oryon_mode"),
                "bypass": kv.get("bypass"),
                "therm_stage": kv.get("therm_stage"),
                "fps_cap": kv.get("fps_cap"),
            })
        continue
    mp = pres_re.search(line)
    if mp:
        presents.append((
            int(mp.group(1)), int(mp.group(2)), int(mp.group(3)),
            int(mp.group(4)), int(mp.group(5)), int(mp.group(6))
        ))
        continue
    if "GTA4 Android guard:" in line or "Graphics pipeline libraries" in line or "Hiding actual GPU" in line or "device description:" in line or "vendor ID:" in line:
        guards.append(line.split("GTA4Native:", 1)[-1].strip())
    if "err:" in line or "FATAL" in line or "SIGSEGV" in line or "SIGABRT" in line:
        errors.append(line.strip())

# Filter steady-state samples (post-warp steady confirmation if applicable)
steady = [t for t in telem if t["fps"] > 0]
steady_stutters = stutter_frames
min_steady_frame = None
if steady_frame is not None:
    min_steady_frame = steady_frame + 180
elif warp_frame is not None:
    min_steady_frame = warp_frame + 240
if min_steady_frame is not None:
    post_warp = [t for t in steady if t["frame"] >= min_steady_frame]
    if post_warp:
        steady_tail = post_warp
        steady_stutters = [f for f in stutter_frames if f >= min_steady_frame]
    elif len(steady) > 3:
        steady_tail = steady[-min(len(steady), 10):]
    else:
        steady_tail = steady
elif len(steady) > 3:
    steady_tail = steady[-min(len(steady), 10):]
else:
    steady_tail = steady

for sl in skip_lines:
    print("INTRO: " + sl)
for wl in warp_lines:
    print("WARP:  " + wl)

if steady_tail:
    extra_parts = []
    if any(t["gpu_ms"] > 0 for t in steady_tail):
        extra_parts.append(f"gpu_ms={statistics.mean(t['gpu_ms'] for t in steady_tail):.2f}(max={max(t['gpu_ms'] for t in steady_tail):.2f})")
    if any(t["gbuf_ms"] > 0 for t in steady_tail):
        extra_parts.append(f"gbuf_ms={statistics.mean(t['gbuf_ms'] for t in steady_tail):.2f}(max={max(t['gbuf_ms'] for t in steady_tail):.2f})")
    if any(t["gpu_p99"] > 0 for t in steady_tail):
        extra_parts.append(f"gpu_p99={max(t['gpu_p99'] for t in steady_tail):.2f}")
    if any(t["cpu5"] > 0 for t in steady_tail):
        extra_parts.append(f"cpu5_mhz={min(t['cpu5'] for t in steady_tail)}..{max(t['cpu5'] for t in steady_tail)}")
    modes = [t["oryon_mode"] for t in steady_tail if t["oryon_mode"] is not None]
    if modes:
        extra_parts.append(f"oryon_mode={modes[-1]}")
    bypasses = [t["bypass"] for t in steady_tail if t["bypass"] is not None]
    if bypasses:
        extra_parts.append(f"bypass={bypasses[-1]}")
    stages = [t["therm_stage"] for t in steady_tail if t["therm_stage"] is not None]
    if stages:
        extra_parts.append(f"therm_stage={stages[0]}..{stages[-1]}" if stages[0] != stages[-1] else f"therm_stage={stages[-1]}")
    caps = [t["fps_cap"] for t in steady_tail if t["fps_cap"] is not None]
    if caps:
        extra_parts.append(f"fps_cap={caps[0]}..{caps[-1]}" if caps[0] != caps[-1] else f"fps_cap={caps[-1]}")
    extra_parts.append(f"stutters={len(steady_stutters)}")
    extra_str = (" " + " ".join(extra_parts)) if extra_parts else ""
    print(
        f"TELEM({len(steady_tail)} samples, frame {steady_tail[0]['frame']}..{steady_tail[-1]['frame']}): "
        f"avg_fps={statistics.mean(t['fps'] for t in steady_tail):.2f} "
        f"min_fps={min(t['fps'] for t in steady_tail):.2f} "
        f"max_fps={max(t['fps'] for t in steady_tail):.2f} "
        f"p99_ms={max(t['p99'] for t in steady_tail):.2f} "
        f"watts={min(t['watts'] for t in steady_tail):.3f}..{max(t['watts'] for t in steady_tail):.3f}(avg={statistics.mean(t['watts'] for t in steady_tail):.3f}) "
        f"skin_c={min(t['skin'] for t in steady_tail):.1f}..{max(t['skin'] for t in steady_tail):.1f} "
        f"soc_c={min(t['soc'] for t in steady_tail):.1f}..{max(t['soc'] for t in steady_tail):.1f} "
        f"cpu7_mhz={min(t['cpu7'] for t in steady_tail)}..{max(t['cpu7'] for t in steady_tail)} "
        f"kgsl_mhz={steady_tail[-1]['kgsl_mhz']} "
        f"kgsl_busy={min(t['kgsl_busy'] for t in steady_tail)}..{max(t['kgsl_busy'] for t in steady_tail)}"
        f"{extra_str}"
    )
else:
    print("TELEM: <none>")

if presents:
    last_p = presents[-1]
    peak_fd = max(p[1] for p in presents)
    print(
        f"PRESENT(last=#{last_p[0]} fdraws={last_p[1]} total_draws={last_p[2]} "
        f"tex={last_p[3]} vb={last_p[4]} ib={last_p[5]} peak_fdraws={peak_fd})"
    )
else:
    print("PRESENT: <none>")

if guards:
    seen = []
    for g in guards:
        if g not in seen:
            seen.append(g)
    print("GUARDS: " + " | ".join(seen[:8]))

if errors:
    print("ERRORS_WARN(" + str(len(errors)) + "): " + " || ".join(errors[:5]))
PY
}

run_single_scene() {
    local scene="$1"
    scene_metadata "$scene"

    local ep_name="$SCENE_DEFAULT_EP"
    if [[ -n "$EPISODE_ARG" ]]; then
        ep_name="$(resolve_episode_name "$EPISODE_ARG")"
    fi

    if [[ "$SCENE_KIND" == "save" ]]; then
        local save_check
        save_check="$(adb_cmd shell "test -f '$DEVICE_DIR/test_saves/$SCENE_SAVE_SLOT' && echo OK || echo MISSING" | tr -d '\r')"
        if [[ "$save_check" != "OK" ]]; then
            echo "[ERR] Missing staged test save '$DEVICE_DIR/test_saves/$SCENE_SAVE_SLOT' on $SERIAL." >&2
            exit 1
        fi
    fi

    echo ""
    echo "================================================================"
    echo " Scene: $scene | kind=$SCENE_KIND | episode=$ep_name | save=${SCENE_SAVE_SLOT:-none}"
    if [[ -n "$DXVK_ENV" ]]; then
        echo " dxvk_env: $DXVK_ENV"
    fi
    if [[ -n "$DXVK_OVERRIDE" ]]; then
        echo " dxvk_override: $DXVK_OVERRIDE"
    fi
    echo "================================================================"

    adb_cmd shell svc power stayon usb 2>/dev/null || true
    adb_cmd shell input keyevent KEYCODE_WAKEUP 2>/dev/null || true
    adb_cmd shell wm dismiss-keyguard 2>/dev/null || true
    adb_cmd shell cmd game mode performance "$PKG_NAME" >/dev/null 2>&1 || true
    adb_cmd shell am force-stop "$PKG_NAME"
    clear_shader_cache_if_requested
    adb_cmd shell "rm -f '$DEVICE_DIR/Benchmarks/Benchmark'*.txt 2>/dev/null || true"
    adb_cmd logcat -c

    local -a AM_ARGS=(
        am start -W -n "$ACTIVITY_NAME"
        --ez auto_launch true
        --ez autoLaunch true
        --es episode "$ep_name"
        --es gameDir "$DEVICE_DIR"
    )
    if [[ "$SCENE_KIND" == "bench" ]]; then
        AM_ARGS+=(--ez benchmark true)
    else
        AM_ARGS+=(--ez benchmark false --es load_save "$SCENE_SAVE_SLOT")
    fi
    local effective_dxvk_env="GTA4_MAX_RUN_SECS=${MAX_RUN_SECS}"
    if [[ -n "${SCENE_QA_ENV:-}" && "$DXVK_ENV" != *"GTA4_QA_SCENE="* ]]; then
        effective_dxvk_env="${SCENE_QA_ENV};${effective_dxvk_env}"
    fi
    if [[ -n "$DXVK_ENV" ]]; then
        effective_dxvk_env="${DXVK_ENV};${effective_dxvk_env}"
    fi
    AM_ARGS+=(--es dxvk_env "$effective_dxvk_env")
    if [[ -n "$DXVK_OVERRIDE" ]]; then
        AM_ARGS+=(--es dxvk_override "$DXVK_OVERRIDE")
    fi
    if [[ -n "$FPS_ARG" ]]; then
        local fps_idx
        fps_idx="$(resolve_fps_idx "$FPS_ARG")"
        AM_ARGS+=(--ei target_fps_idx "$fps_idx" --ei maxFps "$FPS_ARG")
    fi
    if [[ -n "$POWER_ARG" ]]; then
        AM_ARGS+=(--ei gpu_power_mode "$POWER_ARG" --ei gpuPowerMode "$POWER_ARG")
    fi

    local am_shell_cmd=""
    local arg escaped_arg
    for arg in "${AM_ARGS[@]}"; do
        escaped_arg="${arg//\'/\'\\\'\'}"
        am_shell_cmd+="'$escaped_arg' "
    done
    adb_cmd shell "$am_shell_cmd"
    adb_cmd shell cmd statusbar collapse >/dev/null 2>&1 || true

    local tapped_menu=0
    local last_tap_ts=0
    local got_3d=0
    local elapsed=0
    local start_ts
    start_ts="$(date +%s)"

    while true; do
        local now_ts
        now_ts="$(date +%s)"
        elapsed=$((now_ts - start_ts))
        if [[ "$elapsed" -ge "$BOOT_TIMEOUT_SECS" ]]; then
            echo "[WARN] Timeout (${BOOT_TIMEOUT_SECS}s) waiting for 3D scene fdraws > 200."
            break
        fi

        local cur_pres
        cur_pres="$(adb_cmd logcat -d | grep '\[d3d9\] Present()' | tail -n 1 || true)"
        local frame fdraws tex ib
        frame="$(printf '%s\n' "$cur_pres" | sed -n 's/.*frame #\([0-9]*\).*/\1/p')"
        fdraws="$(printf '%s\n' "$cur_pres" | sed -n 's/.*fdraws=\([0-9]*\).*/\1/p')"
        tex="$(printf '%s\n' "$cur_pres" | sed -n 's/.*tex=\([0-9]*\).*/\1/p')"
        ib="$(printf '%s\n' "$cur_pres" | sed -n 's/.*ib=\([0-9]*\).*/\1/p')"

        if [[ -n "$fdraws" && "$fdraws" -gt 200 && -n "$ib" && "$ib" -gt 0 ]]; then
            echo "[OK] 3D active after ${elapsed}s ($cur_pres)"
            got_3d=1
            break
        fi

        # For save-load scenes, rely on native GTA4_LOAD_SAVE autoload (0 KEYCODE_ENTER injections).
        if [[ "$SCENE_KIND" == "save" && "$tapped_menu" -eq 0 ]]; then
            local auto_line
            auto_line="$(adb_cmd logcat -d | grep '\[rage_fixes\] Direct save autoload' | tail -n 1 || true)"
            if [[ -n "$auto_line" ]]; then
                echo "[OK] $auto_line"
                tapped_menu=1
                last_tap_ts="$now_ts"
            fi
        fi

        sleep 2
    done

    if [[ "$got_3d" -eq 1 && "$SCENE_KIND" == "save" && "$tapped_menu" -eq 0 ]]; then
        adb_cmd shell input tap 1520 950 2>/dev/null || true
    fi
    if [[ "$got_3d" -eq 1 && ( -n "${SCENE_QA_ENV:-}" || "$DXVK_ENV" == *"GTA4_QA_SCENE="* ) ]]; then
        local warp_line=""
        for _w in $(seq 1 52); do
            warp_line="$(adb_cmd logcat -d | grep '\[rgsc/QA\] Outdoor steady confirmed' | tail -n 1 || true)"
            if [[ -n "$warp_line" ]]; then
                echo "[OK] $warp_line"
                break
            fi
            sleep 1
        done
        if [[ -z "$warp_line" ]]; then
            warp_line="$(adb_cmd logcat -d | grep '\[rgsc/QA\] Scene warp complete' | tail -n 1 || true)"
            echo "[WARN] Outdoor steady marker not seen within 52s (last warp: ${warp_line:-<none>})"
        fi
        echo "[INFO] Waiting 2s after steady settle for final frame capture..."
        sleep 2
    fi
    if [[ "$got_3d" -eq 1 && "$COLLECT_SECS" -gt 0 ]]; then
        sleep "$COLLECT_SECS"
    fi

    local shot_path="$OUT_DIR/y700_${scene}.png"
    local log_path="$OUT_DIR/y700_${scene}.log"
    adb_cmd logcat -d -v time > "$log_path"
    adb_cmd shell cmd statusbar collapse >/dev/null 2>&1 || true
    adb_cmd exec-out screencap -p > "$shot_path"

    if [[ ! -s "$shot_path" ]]; then
        echo "[ERR] Captured screenshot is empty: $shot_path" >&2
        exit 1
    fi
    echo "[OK] Screenshot saved: $shot_path ($(wc -c < "$shot_path" | tr -d ' ') bytes)"
    echo "[OK] Logcat saved:     $log_path"

    summarize_logcat "$log_path"

    echo "--- Display Active Mode / Hz ---"
    adb_cmd shell dumpsys display | grep -E "mActiveMode|DisplayModeRecord|renderFrameRate|requestedRefreshRate|mBaseDisplayInfo" | head -n 10 || true

    if [[ "$SCENE_KIND" == "bench" ]]; then
        # Wait briefly if Benchmark*.txt is written on benchmark exit, or pull if already present
        local bench_list
        bench_list="$(adb_cmd shell "ls '$DEVICE_DIR/Benchmarks/' 2>/dev/null || true" | tr -d '\r')"
        if [[ -n "$bench_list" ]]; then
            mkdir -p "$OUT_DIR/y700_${scene}_benchmarks"
            adb_cmd pull "$DEVICE_DIR/Benchmarks/" "$OUT_DIR/y700_${scene}_benchmarks/" >/dev/null || true
            echo "--- Pulled Benchmark*.txt ---"
            head -n 40 "$OUT_DIR/y700_${scene}_benchmarks/"*.txt 2>/dev/null || true
        fi
    fi

    if [[ "$KEEP_RUNNING" -eq 0 ]]; then
        adb_cmd shell am force-stop "$PKG_NAME" >/dev/null 2>&1 || true
        echo "[OK] Stopped $PKG_NAME after $scene capture (pass --keep-running to keep active)."
    fi
}

for sc in $(resolve_scenes); do
    run_single_scene "$sc"
done

echo ""
echo "[DONE] Completed scene(s): $SCENE_ARG"
