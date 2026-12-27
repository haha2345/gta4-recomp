# Third-Party Notices & Clean-Room / BYOG Compliance Declaration

This document provides third-party open-source and font attribution notices, platform-specific FFmpeg licensing disclosures, and the project's Clean-Room / BYOG compliance boundary (`DEC-07` / `GAP-P2-12`) for **gta4-recomp**.

Machine-readable license provenance is maintained in [`third_party_licenses/MANIFEST.json`](third_party_licenses/MANIFEST.json). Verbatim upstream license texts available on the local build machine are copied unmodified into [`third_party_licenses/`](third_party_licenses/) (`VERBATIM_COPIED`). For components whose upstream source tarball or standalone license file is not locally unpacked, a factual SPDX reference stub marked `UPSTREAM_SPDX_REF_LOCAL_TARBALL_ABSENT` is recorded instead — no upstream license text is fabricated (`fabricated_texts == 0`).

---

## 1. Clean-Room, BYOG & Non-Redistribution Boundary (`DEC-07`)

- **Personal BYOG Engineering Benchmark Only**: Under `DEC-07`, this project is solely a personal Bring-Your-Own-Game (**BYOG**) single-device engineering benchmark targeting the owner's Lenovo Legion Y700 Gen5 (`TB323FU`). It is **not** intended for app-store publication or public distribution.
- **No Redistribution of Game Assets or Lifted/Compiled Game Code**:
  - This repository contains **no** original *Grand Theft Auto IV* binaries (`GTAIV.exe`), game assets (`*.rpf`, `*.img`, `*.wtd`, `*.gxt`, `*.bik`), commercial font binaries (`*.ttf`, `*.otf`, `MiSans*.zip`), generated lifted C sources (`generated/`), build artifacts (`build/`), or signing keystores (`*.jks`).
  - Locally generated `generated/chunks/`, compiled `libgta4recomp.so`, and APKs containing lifted/compiled code derived from the owner's legal copy of *Grand Theft Auto IV: The Complete Edition* (v1.2.0.59) are **strictly non-redistributable** and must never be uploaded, shared, or published.
- **Clean-Room Boundaries (`GTA4.CHS` and `FusionFix`)**:
  - **`GTA4.CHS`**: This project does **not** bundle or load `GTA4.CHS.asi` or third-party x86 DLL hooks. CJK typography, UTF-16LE handling, proportional metrics, and line wrapping are implemented natively in C++ (`runtime/native_overrides/rage_font.cpp`) using offline-baked font atlases generated from owner-supplied font archives.
  - **`FusionFix`**: This project does **not** bundle or load `GTAIV.EFLC.FusionFix.asi` or `dinput8.dll` plugin loaders. High-FPS physics/timer fixes and shader adjustments are implemented natively in C++ (`runtime/rage_fixes/`) inspired by publicly documented game-bug behavior.
- **No Anti-Tamper / DRM Interaction**: Static analysis is strictly limited to the PE `.text` section (`RVA 0x00001000..0x00A72EFA` / `VA 0x00D91000..0x01802EFA`) and never touches DRM, wrappers, or `.asi` plugins.

---

## 2. CRITICAL DISCLOSURE: macOS Local Homebrew FFmpeg (`GPL version 3`)

> **WARNING — LOCAL OFFLINE PRE-VERIFICATION ONLY; DO NOT REDISTRIBUTE**
>
> The **macOS** host development build (`gta4_host`) and the local release archive under `build/macos_release/` (e.g., `build/macos_release/GTA4Recomp-macOS-arm64-v1.0.0.zip`) dynamically link and/or bundle **Homebrew FFmpeg 9.0.2** built with:
>
> `--enable-gpl --enable-version3` (along with optional codecs configured by Homebrew such as `libx264` and `libx265`).
>
> Consequently, those macOS local FFmpeg dylibs (e.g., `libavutil.61.dylib`, `libavcodec.63.dylib`, `libavformat.63.dylib`, `libswresample.7.dylib`, `libswscale.10.dylib`) are governed by **`GPL version 3 or later`** (`GPL-3.0-or-later`).
>
> - **`build/macos_release/*.zip` and `gta4_host` MUST NOT be redistributed** outside the owner's local macOS machine for offline pre-verification.
> - This **does NOT** apply to the **Android `arm64-v8a` APK**: Android builds statically link the 5 custom cross-compiled FFmpeg 6.1.2 archives in `build/android_arm64/deps/ffmpeg/lib/`, built via `tools/android/build_ffmpeg.sh` without `--enable-gpl`, `--enable-nonfree`, or `--enable-version3`, and verified as **`LGPL version 2.1 or later`** (`gpl_hits == 0`, `nonfree_hits == 0`; see `docs/phases/evidence/phaseA/ma_5_2_ffmpeg_license.json`).

---

## 3. Third-Party Components Inventory (19 Components)

| # | Component | Version / Revision | License (SPDX) | Local License Record | Status |
| ---: | :--- | :--- | :--- | :--- | :--- |
| 1 | **FFmpeg** | 6.1.2 (Android `arm64-v8a`); 9.0.2 (macOS Homebrew local-only) | `LGPL-2.1-or-later` (Android APK); `GPL-3.0-or-later` (macOS local only) | `third_party_licenses/ffmpeg.txt` | `UPSTREAM_SPDX_REF_LOCAL_TARBALL_ABSENT` |
| 2 | **OpenAL Soft** | 1.24.3 | `LGPL-2.0-or-later` | `third_party_licenses/openal-soft.txt` | `UPSTREAM_SPDX_REF_LOCAL_TARBALL_ABSENT` |
| 3 | **SDL2** | 2.30.11 | `Zlib` | `third_party_licenses/sdl2.txt` | `VERBATIM_COPIED` |
| 4 | **DXVK** | commit `19ed75f` (DXVK Native) | `Zlib` | `third_party_licenses/dxvk.txt` | `VERBATIM_COPIED` |
| 5 | **zlib-ng** | 2.2.4 (`1.3.1.zlib-ng`) | `Zlib` | `third_party_licenses/zlib-ng.txt` | `UPSTREAM_SPDX_REF_LOCAL_TARBALL_ABSENT` |
| 6 | **DirectXMath** | commit `df93130` | `MIT` | `third_party_licenses/directxmath.txt` | `UPSTREAM_SPDX_REF_LOCAL_TARBALL_ABSENT` |
| 7 | **libadrenotools** | commit `8fae8ce` | `BSD-2-Clause` | `third_party_licenses/libadrenotools.txt` | `VERBATIM_COPIED` |
| 8 | **liblinkernsbypass** | bundled in `libadrenotools` `8fae8ce` | `BSD-2-Clause` | `third_party_licenses/liblinkernsbypass.txt` | `VERBATIM_COPIED` |
| 9 | **libdisplay-info** | subproject of DXVK `19ed75f` | `MIT` | `third_party_licenses/libdisplay-info.txt` | `VERBATIM_COPIED` |
| 10 | **dxbc-spirv** | subproject of DXVK `19ed75f` | `MIT` | `third_party_licenses/dxbc-spirv.txt` | `VERBATIM_COPIED` |
| 11 | **SPIRV-Headers** | vendored in DXVK `19ed75f` | `MIT` | `third_party_licenses/spirv-headers.txt` | `VERBATIM_COPIED` |
| 12 | **MinGW-w64** | headers vendored in DXVK `19ed75f` | `LicenseRef-MinGW-w64-PublicDomain-and-Zlib` | `third_party_licenses/mingw-w64.txt` | `VERBATIM_COPIED` |
| 13 | **LLVM libc++** | Android NDK r28b (`28.2.13676358`) | `Apache-2.0 WITH LLVM-exception` | `third_party_licenses/llvm-libcxx.txt` | `VERBATIM_COPIED` |
| 14 | **pcrecomp** | commit `e3a44f0` | Upstream reference (`UPSTREAM_REF_CHECK_SOURCE_TREE`) | `third_party_licenses/pcrecomp.txt` | `UPSTREAM_SPDX_REF_LOCAL_TARBALL_ABSENT` |
| 15 | **Oboe** | 1.9.3 | `Apache-2.0` | `third_party_licenses/oboe.txt` | `UPSTREAM_SPDX_REF_LOCAL_TARBALL_ABSENT` |
| 16 | **Vulkan-ValidationLayers** | Khronos Android release (Phase C external QA) | `Apache-2.0` | `third_party_licenses/vulkan-validationlayers.txt` | `UPSTREAM_SPDX_REF_LOCAL_TARBALL_ABSENT` |
| 17 | **Vulkan-Headers** | vendored in DXVK `19ed75f` | `Apache-2.0 OR MIT` | `third_party_licenses/vulkan-headers.txt` | `VERBATIM_COPIED` |
| 18 | **Kotlin** | `2.1.21-release-317` (`kotlin-stdlib`) | `Apache-2.0` | `third_party_licenses/kotlin.txt` | `UPSTREAM_SPDX_REF_LOCAL_TARBALL_ABSENT` |
| 19 | **MiSans** | BYOG user-supplied `MiSans.zip` / `MiSans_Latin.zip` | `LicenseRef-MiSans-Commercial-Free` | `third_party_licenses/misans.txt` | `UPSTREAM_SPDX_REF_LOCAL_TARBALL_ABSENT` |

---

## 4. Component Details & Provenance

### 4.1 Verbatim Copied Notices (10)

- **SDL2** (`Zlib`): Copied verbatim from `build/android_arm64/deps/sdl2/share/licenses/SDL2/LICENSE.txt`. Upstream: <https://github.com/libsdl-org/SDL>. Packaged as `lib/arm64-v8a/libSDL2.so`.
- **DXVK** (`Zlib`): Copied verbatim from `$GTA4_BUILD_ROOT/dxvk/LICENSE`. Upstream: <https://github.com/doitsujin/dxvk>. Packaged as `lib/arm64-v8a/libdxvk_d3d9.so`.
- **libadrenotools** (`BSD-2-Clause`): Copied verbatim from `build/android_arm64/deps/libadrenotools/LICENSE`. Upstream: <https://github.com/bylaws/libadrenotools>. Disabled in Y700 APK under `DEC-11`.
- **liblinkernsbypass** (`BSD-2-Clause`): Copied verbatim from `build/android_arm64/deps/libadrenotools/lib/linkernsbypass/LICENSE`. Upstream: <https://github.com/bylaws/liblinkernsbypass>. Submodule of `libadrenotools`, disabled in Y700 APK under `DEC-11`.
- **libdisplay-info** (`MIT`): Copied verbatim from `$GTA4_BUILD_ROOT/dxvk/subprojects/libdisplay-info/LICENSE`. Upstream: <https://gitlab.freedesktop.org/emersion/libdisplay-info>.
- **dxbc-spirv** (`MIT`): Copied verbatim from `$GTA4_BUILD_ROOT/dxvk/subprojects/dxbc-spirv/LICENSE`. Upstream: <https://github.com/doitsujin/dxbc-spirv>.
- **SPIRV-Headers** (`MIT`): Copied verbatim from `$GTA4_BUILD_ROOT/dxvk/include/spirv/LICENSE`. Upstream: <https://github.com/KhronosGroup/SPIRV-Headers>.
- **MinGW-w64** (`LicenseRef-MinGW-w64-PublicDomain-and-Zlib`): Copied verbatim from `build/android_arm64/deps/dxvk/include/dxvk/COPYING.MinGW-w64.txt` (identical copy also present at `build/deps_mac/dxvk/include/dxvk/COPYING.MinGW-w64.txt`). Upstream: <https://www.mingw-w64.org/>.
- **LLVM libc++** (`Apache-2.0 WITH LLVM-exception`): Copied verbatim from `$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/darwin-x86_64/NOTICE` (which includes the LLVM Apache-2.0 + LLVM Exceptions license and legacy `libc++` University of Illinois/NCSA + MIT dual-license notices). Additional NDK notices reside at `$ANDROID_NDK_HOME/NOTICE` and `$ANDROID_NDK_HOME/NOTICE.toolchain`. Packaged as `lib/arm64-v8a/libc++_shared.so`.
- **Vulkan-Headers** (`Apache-2.0 OR MIT`): Copied verbatim from `$GTA4_BUILD_ROOT/dxvk/include/vulkan/LICENSE.md`. Upstream: <https://github.com/KhronosGroup/Vulkan-Headers>.

### 4.2 Upstream SPDX Reference Stubs — Local Tarball Absent (9)

- **FFmpeg** (`LGPL-2.1-or-later` on Android `arm64-v8a`; `GPL-3.0-or-later` on local macOS Homebrew only): Header `build/android_arm64/deps/ffmpeg/include/libavcodec/avcodec.h` confirms `LGPL version 2.1 or later`. Full source tarball is not unpacked locally. Upstream: <https://ffmpeg.org/releases/ffmpeg-6.1.2.tar.xz>.
- **OpenAL Soft** (`LGPL-2.0-or-later`): Version `1.24.3`, packaged as `lib/arm64-v8a/libopenal.so`. Full tarball absent locally. Upstream: <https://github.com/kcat/openal-soft/archive/refs/tags/1.24.3.tar.gz>.
- **zlib-ng** (`Zlib`): Version `2.2.4` (`1.3.1.zlib-ng`), linked statically via `build/android_arm64/deps/zlib-ng/lib/libz.a`. Header `build/android_arm64/deps/zlib-ng/include/zlib.h` carries the zlib license header comment; full tarball absent locally. Upstream: <https://github.com/zlib-ng/zlib-ng/archive/refs/tags/2.2.4.tar.gz>.
- **DirectXMath** (`MIT`): Commit `df93130`. Header `build/android_arm64/deps/DirectXMath/Inc/DirectXMath.h` states `Copyright (c) Microsoft Corporation. Licensed under the MIT License.` Standalone `LICENSE` file absent locally. Upstream: <https://github.com/microsoft/DirectXMath>.
- **pcrecomp**: Commit `e3a44f0`, referenced in `tools/android/setup_third_party.sh`. Source tree and license file absent locally; inspect upstream before any external reuse. Upstream: <https://github.com/sp00nznet/pcrecomp>.
- **Oboe** (`Apache-2.0`): Version `1.9.3`, referenced in `tools/android/setup_third_party.sh`. Full tarball absent locally. Upstream: <https://github.com/google/oboe/archive/refs/tags/1.9.3.tar.gz>.
- **Vulkan-ValidationLayers** (`Apache-2.0`): External Phase C QA dependency referenced by `tools/android/fetch_khronos_vvl_android.sh`. Not bundled in APK or staged locally. Upstream: <https://github.com/KhronosGroup/Vulkan-ValidationLayers>.
- **Kotlin** (`Apache-2.0`): `kotlin-stdlib` `2.1.21-release-317` from Android Studio's Kotlin plugin (`$KOTLIN_STDLIB_JAR`). No standalone `LICENSE` file is embedded inside the JAR. Upstream: <https://github.com/JetBrains/kotlin>.
- **MiSans** (`LicenseRef-MiSans-Commercial-Free`): Owner-supplied BYOG input archives (`MiSans.zip`, `MiSans_Latin.zip`) used offline by `tools/font_baker/bake_misans.py` to generate local `build/assets/rp6_fonts.pak`. Neither the font archives nor a standalone license file are committed to the repository. Upstream: <https://hyperos.mi.com/font/en/details/>.

---

## 5. Refreshing Verbatim License Texts

When staging upstream source tarballs locally, run:

```bash
bash tools/android/setup_third_party.sh
```

`setup_third_party.sh` copies any `LICENSE*` and `COPYING*` files discovered in newly extracted source trees into `third_party_licenses/`. Re-verify `third_party_licenses/MANIFEST.json` afterward so `verbatim_copied`, `spdx_ref_stubs`, and `sha256` digests remain accurate.
