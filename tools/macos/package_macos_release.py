#!/usr/bin/env python3
"""
tools/macos/package_macos_release.py

Packages a self-contained, redistributable, BYOG-compliant macOS Apple Silicon (arm64)
release bundle (.app + CLI launcher + bundled transitive dylibs + clean-room font/UI paks)
into build/macos_release/GTA4Recomp-macOS-arm64-<version>.zip and writes its .sha256 file.

All Mach-O load commands and LC_RPATHs are rewritten to @executable_path/../Frameworks
and @loader_path / @rpath, verified free of /opt/homebrew or /Users/ paths, ad-hoc signed
inside-out with `codesign --force --sign -`, and validated with `codesign --verify --deep --strict`.
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import os
import plistlib
import shutil
import stat
import subprocess
import sys
from pathlib import Path


FORBIDDEN_GAME_EXTS = {
    ".exe", ".dll", ".rpf", ".img", ".wtd", ".wdr", ".wdd", ".wbd",
    ".wft", ".whm", ".wpl", ".gxt", ".bik", ".sco", ".fxc", ".awc",
    ".ttf", ".otf", ".sav",
}

HOST_PREFIXES_FORBIDDEN = ("/opt/homebrew", "/usr/local", "/Users/", "/tmp/")

SYSTEM_PREFIXES = ("/System/", "/usr/lib/")


def run_cmd(cmd: list[str], *, check: bool = True, capture: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, check=check, text=True, capture_output=capture)


def otool_deps(macho_path: Path) -> tuple[str | None, list[str]]:
    """Return (install_id, list of LC_LOAD*_DYLIB paths) for a Mach-O binary or dylib."""
    out = run_cmd(["otool", "-L", str(macho_path)]).stdout.splitlines()
    if len(out) <= 1:
        return None, []
    deps: list[str] = []
    # For dylibs, line 1 is its own install id (with compatibility version); for executables, line 1 is a dep.
    for line in out[1:]:
        stripped = line.strip()
        if not stripped:
            continue
        dep = stripped.split(" (compatibility ")[0]
        deps.append(dep)
    out_id = run_cmd(["otool", "-D", str(macho_path)]).stdout.splitlines()
    install_id = out_id[1].strip() if len(out_id) >= 2 and out_id[1].strip() else None
    if install_id and deps and deps[0] == install_id:
        deps = deps[1:]
    return install_id, deps


def otool_rpaths(macho_path: Path) -> list[str]:
    """Return all LC_RPATH strings present in a Mach-O binary."""
    out = run_cmd(["otool", "-l", str(macho_path)]).stdout.splitlines()
    rpaths: list[str] = []
    in_rpath = False
    for line in out:
        s = line.strip()
        if s.startswith("cmd "):
            in_rpath = (s == "cmd LC_RPATH")
        elif in_rpath and s.startswith("path "):
            p = s[len("path "):].rsplit(" (offset ", 1)[0].strip()
            rpaths.append(p)
            in_rpath = False
    return rpaths


def is_system_dep(dep: str) -> bool:
    return dep.startswith(SYSTEM_PREFIXES)


def resolve_dep_path(dep: str, parent: Path, search_dirs: list[Path]) -> Path:
    if dep.startswith("/"):
        p = Path(dep)
        if p.exists():
            return p.resolve()
        raise FileNotFoundError(f"Missing dependency {dep} referenced by {parent}")
    if dep.startswith("@"):
        base = os.path.basename(dep)
        candidates = [parent.parent / base] + [d / base for d in search_dirs]
        for cand in candidates:
            if cand.exists():
                return cand.resolve()
        raise FileNotFoundError(f"Unable to resolve rpath/loader dep {dep} referenced by {parent}")
    raise FileNotFoundError(f"Unsupported dependency path {dep} referenced by {parent}")


def collect_dylib_closure(
    repo_root: Path,
    root_bins: list[Path],
    dlopen_extras: list[Path],
    search_dirs: list[Path],
) -> tuple[dict[Path, str], dict[str, Path]]:
    """
    Walk transitive otool -L dependencies + explicit dlopen libraries.
    Returns:
      - realpath -> canonical bundled filename (e.g. libopenal.1.dylib)
      - original basename aliases -> target Path (for alias resolution when rewriting deps)
    """
    realpath_to_name: dict[Path, str] = {}
    name_to_realpath: dict[str, Path] = {}
    alias_names: dict[Path, set[str]] = collections.defaultdict(set)
    queue: collections.deque[Path] = collections.deque()

    def register_target(target_real: Path, preferred_name: str | None = None) -> None:
        if preferred_name:
            alias_names[target_real].add(preferred_name)
        alias_names[target_real].add(target_real.name)
        if target_real in realpath_to_name:
            return
        name = preferred_name or target_real.name
        if name in name_to_realpath and name_to_realpath[name] != target_real:
            raise RuntimeError(f"Filename collision in Frameworks/: {name} -> {name_to_realpath[name]} vs {target_real}")
        realpath_to_name[target_real] = name
        name_to_realpath[name] = target_real
        queue.append(target_real)

    for b in root_bins:
        _, deps = otool_deps(b)
        for dep in deps:
            if is_system_dep(dep):
                continue
            resolved = resolve_dep_path(dep, b, search_dirs)
            register_target(resolved, os.path.basename(dep))

    for extra in dlopen_extras:
        if extra.exists():
            register_target(extra.resolve(), extra.name)

    while queue:
        cur = queue.popleft()
        _, deps = otool_deps(cur)
        for dep in deps:
            if is_system_dep(dep):
                continue
            resolved = resolve_dep_path(dep, cur, search_dirs)
            register_target(resolved, os.path.basename(dep))

    return realpath_to_name, alias_names


def strip_rpaths(macho_path: Path) -> None:
    for rp in otool_rpaths(macho_path):
        run_cmd(["install_name_tool", "-delete_rpath", rp, str(macho_path)])


def rewrite_macho(
    macho_path: Path,
    *,
    is_dylib: bool,
    canonical_name: str,
    realpath_to_name: dict[Path, str],
    search_dirs: list[Path],
    orig_source: Path,
) -> None:
    strip_rpaths(macho_path)
    new_rpath = "@loader_path" if is_dylib else "@executable_path/../Frameworks"
    run_cmd(["install_name_tool", "-add_rpath", new_rpath, str(macho_path)])
    if is_dylib:
        run_cmd(["install_name_tool", "-id", f"@rpath/{canonical_name}", str(macho_path)])

    _, deps = otool_deps(macho_path)
    for dep in deps:
        if is_system_dep(dep):
            continue
        resolved = resolve_dep_path(dep, orig_source, search_dirs)
        target_name = realpath_to_name[resolved]
        new_dep = f"@rpath/{target_name}"
        if dep != new_dep:
            run_cmd(["install_name_tool", "-change", dep, new_dep, str(macho_path)])


def codesign_adhoc(path: Path, *, deep: bool = False) -> None:
    cmd = ["codesign", "--force", "--sign", "-"]
    if deep:
        cmd.append("--deep")
    cmd.append(str(path))
    run_cmd(cmd)


def audit_bundle(stage_root: Path, app_path: Path) -> None:
    # 1. Verify zero Rockstar game assets anywhere in stage_root
    for p in stage_root.rglob("*"):
        if p.is_symlink() or p.is_dir():
            continue
        if p.suffix.lower() in FORBIDDEN_GAME_EXTS:
            raise RuntimeError(f"Clean-room failure: forbidden extension in release bundle: {p}")

    # 2. Verify zero forbidden path prefixes in otool -L / otool -l of every Mach-O file
    macho_files = [
        app_path / "Contents" / "MacOS" / "gta4_host",
        app_path / "Contents" / "MacOS" / "precompile_metal_shaders",
    ] + sorted(
        p for p in (app_path / "Contents" / "Frameworks").glob("*.dylib")
        if not p.is_symlink()
    )

    for mf in macho_files:
        if not mf.exists():
            raise RuntimeError(f"Missing Mach-O file for audit: {mf}")
        arch_out = run_cmd(["lipo", "-archs", str(mf)]).stdout.strip()
        if "arm64" not in arch_out.split():
            raise RuntimeError(f"Mach-O is not arm64: {mf} ({arch_out})")

        install_id, deps = otool_deps(mf)
        rpaths = otool_rpaths(mf)
        for val in ([install_id] if install_id else []) + deps + rpaths:
            for bad in HOST_PREFIXES_FORBIDDEN:
                if val.startswith(bad):
                    raise RuntimeError(f"Portability failure in {mf.name}: leaked host path '{val}'")

    # 3. Verify strict deep code signature
    run_cmd(["codesign", "--verify", "--deep", "--strict", "--verbose=2", str(app_path)])


def write_launcher_and_readme(bundle_root: Path, version: str) -> None:
    launcher = bundle_root / "run_gta4_mac.sh"
    launcher.write_text(
        """#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP_CONTENTS="$SCRIPT_DIR/GTA4Recomp.app/Contents"
BIN="$APP_CONTENTS/MacOS/gta4_host"
ICD_JSON="$APP_CONTENTS/Resources/vulkan/icd.d/MoltenVK_icd.json"

if [[ -z "${VK_ICD_FILENAMES:-}" && -f "$ICD_JSON" ]]; then
    export VK_ICD_FILENAMES="$ICD_JSON"
fi
if [[ -z "${VK_DRIVER_FILES:-}" && -f "$ICD_JSON" ]]; then
    export VK_DRIVER_FILES="$ICD_JSON"
fi

exec "$BIN" "$@"
""",
        encoding="utf-8",
    )
    launcher.chmod(0o755)

    readme = bundle_root / "README_macOS.md"
    readme.write_text(
        f"""# GTA4Recomp macOS Apple Silicon Edition ({version})

> **严格 BYOG 洁净室声明 (Bring Your Own Game)**
> 本发行包不包含任何原版游戏二进制（`GTAIV.exe`）、资源包（`*.rpf` / `*.img` / `*.wtd` / `*.gxt` / `*.bik` / `*.awc`）或商业字体文件。请自备合法的 PC 版 **Grand Theft Auto IV: The Complete Edition (v1.2.0.59)** 目录。

## 首次运行（Gatekeeper 提示处理）

由于本开源构建使用 Apple Silicon 离线 Ad-Hoc 签名，若从浏览器下载后首次双击提示“已损坏”或无法验证开发者，请在终端执行一次：

```bash
xattr -cr GTA4Recomp.app
```

## 启动方式

### 方式一：Finder 双击 `GTA4Recomp.app`
1. 支持自动发现游戏目录：
   - 环境变量 `GTA4_GAME_DIR`
   - 已保存路径 `~/Library/Application Support/gta4-recomp/game_dir.txt`
   - 同级目录下的 `Grand Theft Auto IV-TCE/`
2. 若以上均未找到，首次双击会弹出目录选择框，请选择包含 `GTAIV.exe` 的 PC 版游戏目录（选择后会自动记住路径，下次无需重复选择）。

### 方式二：终端启动（可指定篇章、画质与存档目录）

```bash
# GTA IV 本篇（默认启用 Direct Metal + MetalFX 空间超分 + 60 FPS DRS + 原生视网膜 HUD）
./run_gta4_mac.sh "/path/to/Grand Theft Auto IV-TCE"

# 资料片 The Lost and Damned / The Ballad of Gay Tony
./run_gta4_mac.sh --episode=tlad "/path/to/Grand Theft Auto IV-TCE"
./run_gta4_mac.sh --episode=tbogt "/path/to/Grand Theft Auto IV-TCE"

# 禁用动态分辨率（固定原生缩放）或切换 DXVK + MoltenVK 对比后端
./run_gta4_mac.sh --drs=off "/path/to/Grand Theft Auto IV-TCE"
./run_gta4_mac.sh --backend=dxvk "/path/to/Grand Theft Auto IV-TCE"

# 离线存档目录覆盖（方便与 PC / Android 跨平台共享 SGTA400..15）
./run_gta4_mac.sh --save-dir "/path/to/shared/saves" "/path/to/Grand Theft Auto IV-TCE"
```

## 离线免登录存档与跨平台共享

- 已内置 **免 Social Club / 免 GFWL 登录** 的离线存档与自动存档系统，游戏内直接生效。
- 默认存档目录：
  `~/Library/Application Support/gta4-recomp/OfflineSave/`
- 存档槽位与 PC / Android 版完全互通（`SGTA400` – `SGTA415`），可直接复制迁移或通过 `--save-dir` 挂载同步文件夹。

## 着色器离线预热（可选）

```bash
./GTA4Recomp.app/Contents/MacOS/precompile_metal_shaders "/path/to/Grand Theft Auto IV-TCE"
```
""",
        encoding="utf-8",
    )


def main() -> int:
    repo_root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description="Package self-contained macOS arm64 release archive")
    parser.add_argument("--version", default="v1.0.0", help="Release version tag, e.g. v1.0.0")
    parser.add_argument(
        "--build-dir",
        type=Path,
        default=repo_root / "build" / "macos_host",
        help="Host build directory containing gta4_host and precompile_metal_shaders",
    )
    parser.add_argument(
        "--assets-dir",
        type=Path,
        default=repo_root / "build" / "assets",
        help="Directory containing rp6_fonts.pak, rp6_font_metrics.bin, rp6_buttons.pak",
    )
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=repo_root / "build" / "macos_release",
        help="Output directory for final .zip and .sha256",
    )
    parser.add_argument(
        "--work-dir",
        type=Path,
        default=Path("/tmp/gta4_macos_release_work"),
        help="Temporary staging workspace outside repository",
    )
    parser.add_argument(
        "--keep-work",
        action="store_true",
        help="Preserve temporary staging workspace after archiving",
    )
    args = parser.parse_args()

    if sys.platform != "darwin":
        print("[ERR] package_macos_release.py must run on macOS.", file=sys.stderr)
        return 1

    gta4_host_src = args.build_dir / "gta4_host"
    precompile_src = args.build_dir / "precompile_metal_shaders"
    req_assets = [
        args.assets_dir / "rp6_fonts.pak",
        args.assets_dir / "rp6_font_metrics.bin",
        args.assets_dir / "rp6_buttons.pak",
    ]
    for p in [gta4_host_src, precompile_src, *req_assets]:
        if not p.is_file():
            print(f"[ERR] Required input missing: {p}", file=sys.stderr)
            return 1

    pkg_name = f"GTA4Recomp-macOS-arm64-{args.version}"
    stage_root = args.work_dir / pkg_name
    app_path = stage_root / "GTA4Recomp.app"
    contents_dir = app_path / "Contents"
    macos_dir = contents_dir / "MacOS"
    fw_dir = contents_dir / "Frameworks"
    res_assets_dir = contents_dir / "Resources" / "assets"
    res_icd_dir = contents_dir / "Resources" / "vulkan" / "icd.d"

    if args.work_dir.exists():
        shutil.rmtree(args.work_dir)
    for d in (macos_dir, fw_dir, res_assets_dir, res_icd_dir):
        d.mkdir(parents=True, exist_ok=True)
    args.out_dir.mkdir(parents=True, exist_ok=True)

    search_dirs = [
        repo_root / "build" / "deps_mac" / "dxvk" / "lib",
        Path("/opt/homebrew/lib"),
        Path("/opt/homebrew/opt/openal-soft/lib"),
        Path("/opt/homebrew/opt/ffmpeg/lib"),
        Path("/opt/homebrew/opt/sdl2-compat/lib"),
        Path("/opt/homebrew/opt/sdl3/lib"),
    ]
    dlopen_extras = [
        Path("/opt/homebrew/opt/sdl3/lib/libSDL3.0.dylib"),
        repo_root / "build" / "deps_mac" / "dxvk" / "lib" / "libdxvk_d3d9.dylib",
        Path("/opt/homebrew/lib/libMoltenVK.dylib"),
        Path("/opt/homebrew/lib/libvulkan.1.dylib"),
    ]

    print("=== [1/5] Resolving transitive Mach-O + dlopen dylib closure ===")
    realpath_to_name, alias_names = collect_dylib_closure(
        repo_root,
        [gta4_host_src, precompile_src],
        dlopen_extras,
        search_dirs,
    )
    print(f"      Bundling {len(realpath_to_name)} unique dylibs.")

    # Copy executables
    gta4_host_dst = macos_dir / "gta4_host"
    precompile_dst = macos_dir / "precompile_metal_shaders"
    shutil.copy2(gta4_host_src, gta4_host_dst)
    shutil.copy2(precompile_src, precompile_dst)
    gta4_host_dst.chmod(0o755)
    precompile_dst.chmod(0o755)

    # Copy bundled dylibs
    copied_dylibs: list[tuple[Path, str, Path]] = []
    for real_src, canon_name in sorted(realpath_to_name.items(), key=lambda kv: kv[1]):
        dst = fw_dir / canon_name
        shutil.copy2(real_src, dst)
        dst.chmod(0o755)
        copied_dylibs.append((dst, canon_name, real_src))
        for alias in sorted(alias_names.get(real_src, set())):
            if alias != canon_name and not (fw_dir / alias).exists():
                os.symlink(canon_name, fw_dir / alias)

    # Relative symlinks for dlopen library lookups inside Contents/Frameworks/
    for link_name, target_name in (
        ("libSDL3.dylib", "libSDL3.0.dylib"),
        ("libSDL2.dylib", "libSDL2-2.0.0.dylib"),
        ("libvulkan.dylib", "libvulkan.1.dylib"),
    ):
        if (fw_dir / target_name).exists() and not (fw_dir / link_name).exists():
            os.symlink(target_name, fw_dir / link_name)

    # Copy clean-room baked UI / font assets & MoltenVK ICD manifest
    for asset in req_assets:
        shutil.copy2(asset, res_assets_dir / asset.name)

    icd_manifest = {
        "file_format_version": "1.0.0",
        "ICD": {
            "library_path": "../../../Frameworks/libMoltenVK.dylib",
            "api_version": "1.2.0",
        },
    }
    (res_icd_dir / "MoltenVK_icd.json").write_text(
        json.dumps(icd_manifest, indent=2) + "\n", encoding="utf-8"
    )

    plist_version = args.version.lstrip("v") or "1.0.0"
    info_plist = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleDisplayName": "GTA4Recomp",
        "CFBundleExecutable": "gta4_host",
        "CFBundleIdentifier": "org.gta4recomp.macos",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": "GTA4Recomp",
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": plist_version,
        "CFBundleVersion": plist_version,
        "LSArchitecturePriority": ["arm64"],
        "LSMinimumSystemVersion": "14.0",
        "NSHighResolutionCapable": True,
        "NSSupportsAutomaticGraphicsSwitching": False,
    }
    with (contents_dir / "Info.plist").open("wb") as fp:
        plistlib.dump(info_plist, fp)

    write_launcher_and_readme(stage_root, args.version)

    print("=== [2/5] Rewriting Mach-O install names, deps, and LC_RPATHs ===")
    for dst, canon_name, orig_src in copied_dylibs:
        rewrite_macho(
            dst,
            is_dylib=True,
            canonical_name=canon_name,
            realpath_to_name=realpath_to_name,
            search_dirs=search_dirs,
            orig_source=orig_src,
        )
    rewrite_macho(
        precompile_dst,
        is_dylib=False,
        canonical_name="precompile_metal_shaders",
        realpath_to_name=realpath_to_name,
        search_dirs=search_dirs,
        orig_source=precompile_src,
    )
    rewrite_macho(
        gta4_host_dst,
        is_dylib=False,
        canonical_name="gta4_host",
        realpath_to_name=realpath_to_name,
        search_dirs=search_dirs,
        orig_source=gta4_host_src,
    )

    print("=== [3/5] Ad-hoc signing Frameworks, executables, and .app bundle ===")
    for dst, _, _ in copied_dylibs:
        codesign_adhoc(dst, deep=False)
    codesign_adhoc(precompile_dst, deep=False)
    codesign_adhoc(gta4_host_dst, deep=False)
    codesign_adhoc(app_path, deep=True)

    print("=== [4/5] Auditing Mach-O portability, signatures, and clean-room rules ===")
    audit_bundle(stage_root, app_path)

    zip_path = args.out_dir / f"{pkg_name}.zip"
    sha_path = args.out_dir / f"{pkg_name}.zip.sha256"
    if zip_path.exists():
        zip_path.unlink()

    print(f"=== [5/5] Creating release archive via ditto -> {zip_path} ===")
    run_cmd(["ditto", "-c", "-k", "--sequesterRsrc", "--keepParent", str(stage_root), str(zip_path)])

    h = hashlib.sha256()
    with zip_path.open("rb") as fp:
        for chunk in iter(lambda: fp.read(1024 * 1024), b""):
            h.update(chunk)
    digest = h.hexdigest()
    sha_path.write_text(f"{digest}  {zip_path.name}\n", encoding="utf-8")

    sz_mib = zip_path.stat().st_size / (1024 * 1024)
    print(f"[OK] Release zip : {zip_path} ({sz_mib:.2f} MiB)")
    print(f"[OK] SHA-256     : {digest}")

    if not args.keep_work:
        shutil.rmtree(args.work_dir, ignore_errors=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
