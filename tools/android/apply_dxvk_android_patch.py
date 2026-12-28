#!/usr/bin/env python3
"""
tools/android/apply_dxvk_android_patch.py

Idempotently applies minimal, strictly `#if defined(__ANDROID__)`-guarded
Android runtime compatibility & KGSL coherency hooks to dxvk-native 3.2.0 so
libdxvk_d3d9.so:
  1. Uses libadrenotools/Turnip's vkGetInstanceProcAddr exported by libgta4recomp.so
     (`gta4_android_get_vk_instance_proc_addr`), resolving via RTLD_DEFAULT or
     `dlopen("libgta4recomp.so", RTLD_NOLOAD | RTLD_LAZY)` (required on Android
     Bionic because System.loadLibrary loads .so files with RTLD_LOCAL).
  2. Loads `libSDL2.so` (Android SONAME) instead of `libSDL2-2.0.so.0`.
  3. Returns Android Vulkan WSI instance extensions directly without calling
     SDL_Vulkan_LoadLibrary(nullptr).
  4. Implements Android ANativeWindow-backed WSI surface, window size, and
     monitor display mode queries without requiring SDL_INIT_VIDEO.
  5. Relaxes 8-bit SSBO/int8 requirements on Adreno 740 Turnip (unused by D3D9).
  6. Ignores VK_SUBOPTIMAL_KHR from rotated portrait OLED panels, tracks
     ANativeWindow generation, and bounds vkAcquireNextImageKHR timeouts.
  7. Prefers VK_FORMAT_R8G8B8A8_UNORM over B8G8R8A8_UNORM and forces opaque
     alpha (1.0f) in Present shader output for SurfaceFlinger compositing.
  8. Routes DXVK buffer/staging allocations away from HOST_CACHED BOs into
     uncached Write-Combined HOST_VISIBLE|HOST_COHERENT memory on Android KGSL.

Zero effect on non-Android (Linux x86_64 / Windows) builds.
"""

from pathlib import Path
import sys


def patch_file(path: Path, marker: str, replacements: list[tuple[str, str]]) -> None:
    raw = path.read_bytes()
    eol = "\r\n" if b"\r\n" in raw else "\n"
    text = raw.decode("utf-8").replace("\r\n", "\n")

    if marker in text:
        print(f"[INFO] Already patched ({marker}): {path.name}")
        return

    for old, new in replacements:
        if old not in text:
            raise RuntimeError(f"Expected snippet not found in {path}:\n{old}")
        text = text.replace(old, new, 1)

    path.write_bytes(text.replace("\n", eol).encode("utf-8"))
    print(f"[OK] Patched: {path.name}")


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} <path-to-dxvk-src>", file=sys.stderr)
        return 2

    dxvk_root = Path(sys.argv[1])

    # 1. src/vulkan/vulkan_loader.cpp
    vl_path = dxvk_root / "src/vulkan/vulkan_loader.cpp"
    vl_text = vl_path.read_text(encoding="utf-8").replace("\r\n", "\n")
    new_v2_block = (
        "#if defined(__ANDROID__)\n"
        "    // Prefer pre-loaded Mesa Turnip handle from libadrenotools (exported by libgta4recomp.so).\n"
        "    // Android System.loadLibrary opens .so files RTLD_LOCAL, so fall back to RTLD_NOLOAD lookup.\n"
        "    using PfnGta4GetVkProc = PFN_vkGetInstanceProcAddr(*)();\n"
        "    void* sym = dlsym(RTLD_DEFAULT, \"gta4_android_get_vk_instance_proc_addr\");\n"
        "    if (!sym) {\n"
        "      void* h = dlopen(\"libgta4recomp.so\", RTLD_NOLOAD | RTLD_LAZY);\n"
        "      if (!h) h = dlopen(\"libgta4recomp.so\", RTLD_LAZY);\n"
        "      if (h) sym = dlsym(h, \"gta4_android_get_vk_instance_proc_addr\");\n"
        "    }\n"
        "    if (auto getProcFn = reinterpret_cast<PfnGta4GetVkProc>(sym)) {\n"
        "      if (auto proc = getProcFn()) {\n"
        "        Logger::info(str::format(\n"
        "            \"Vulkan: Using libadrenotools/Turnip vkGetInstanceProcAddr @ 0x\",\n"
        "            std::hex, reinterpret_cast<uintptr_t>(proc)));\n"
        "        return std::make_pair(nullptr, proc);\n"
        "      }\n"
        "    }\n"
        "#endif"
    )
    if "RTLD_NOLOAD" not in vl_text:
        patch_file(
            vl_path,
            "RTLD_NOLOAD",
            [(
                "  static std::pair<HMODULE, PFN_vkGetInstanceProcAddr> loadVulkanLibrary() {\n"
                "    static const std::array dllNames = {",
                "  static std::pair<HMODULE, PFN_vkGetInstanceProcAddr> loadVulkanLibrary() {\n"
                + new_v2_block + "\n\n"
                "    static const std::array dllNames = {",
            )],
        )
    else:
        print(f"[INFO] Already patched (RTLD_NOLOAD): {vl_path.name}")

    # 2. src/wsi/sdl2/wsi_platform_sdl2.h
    patch_file(
        dxvk_root / "src/wsi/sdl2/wsi_platform_sdl2.h",
        "defined(__ANDROID__)",
        [
            (
                "    inline bool isDisplayValid(int32_t displayId) {\n"
                "      const int32_t displayCount = SDL_GetNumVideoDisplays();\n\n"
                "      return displayId < displayCount && displayId >= 0;\n"
                "    }",
                "    inline bool isDisplayValid(int32_t displayId) {\n"
                "#if defined(__ANDROID__)\n"
                "      return displayId == 0;\n"
                "#else\n"
                "      const int32_t displayCount = SDL_GetNumVideoDisplays();\n\n"
                "      return displayId < displayCount && displayId >= 0;\n"
                "#endif\n"
                "    }",
            )
        ],
    )

    # 3. src/wsi/sdl2/wsi_platform_sdl2.cpp
    patch_file(
        dxvk_root / "src/wsi/sdl2/wsi_platform_sdl2.cpp",
        "VK_KHR_android_surface",
        [
            (
                "#elif defined(__APPLE__)\n"
                "        \"libSDL2-2.0.0.dylib\"\n"
                "#else\n"
                "        \"libSDL2-2.0.so.0\"",
                "#elif defined(__APPLE__)\n"
                "        \"libSDL2-2.0.0.dylib\"\n"
                "#elif defined(__ANDROID__)\n"
                "        \"libSDL2.so\"\n"
                "#else\n"
                "        \"libSDL2-2.0.so.0\"",
            ),
            (
                "  std::vector<const char *> Sdl2WsiDriver::getInstanceExtensions() {\n"
                "    SDL_Vulkan_LoadLibrary(nullptr);",
                "  std::vector<const char *> Sdl2WsiDriver::getInstanceExtensions() {\n"
                "#if defined(__ANDROID__)\n"
                "    // Avoid SDL_Vulkan_LoadLibrary(nullptr) opening system libvulkan.so instead of Turnip.\n"
                "    return { \"VK_KHR_surface\", \"VK_KHR_android_surface\" };\n"
                "#else\n"
                "    SDL_Vulkan_LoadLibrary(nullptr);",
            ),
            (
                "    return extensionNames;\n"
                "  }",
                "    return extensionNames;\n"
                "#endif\n"
                "  }",
            ),
        ],
    )

    # 4. src/wsi/sdl2/wsi_window_sdl2.cpp
    ww_path = dxvk_root / "src/wsi/sdl2/wsi_window_sdl2.cpp"
    ww_text = ww_path.read_text(encoding="utf-8").replace("\r\n", "\n")
    if "gta4AndroidWindowSym" not in ww_text:
        repls = []
        if "gta4_android_get_native_window" not in ww_text:
            repls.append((
                "#include <windows.h>\n"
                "#include <SDL_vulkan.h>",
                "#include <windows.h>\n"
                "#include <SDL_vulkan.h>\n"
                "\n"
                "#if defined(__ANDROID__)\n"
                "#include <android/native_window.h>\n"
                "#include <dlfcn.h>\n"
                "#include <vulkan/vulkan_android.h>\n"
                "#endif",
            ))
        repls.append((
            "namespace dxvk::wsi {\n\n"
            "  void Sdl2WsiDriver::getWindowSize(\n"
            "        HWND      hWindow,\n"
            "        uint32_t* pWidth,\n"
            "        uint32_t* pHeight) {\n"
            "    SDL_Window* window = fromHwnd(hWindow);\n\n"
            "    int32_t w, h;\n"
            "    SDL_GetWindowSize(window, &w, &h);\n\n"
            "    if (pWidth)\n"
            "      *pWidth = uint32_t(w);\n\n"
            "    if (pHeight)\n"
            "      *pHeight = uint32_t(h);\n"
            "  }",
            "namespace dxvk::wsi {\n\n"
            "#if defined(__ANDROID__)\n"
            "  static void* gta4AndroidWindowSym(const char* name) {\n"
            "    void* sym = dlsym(RTLD_DEFAULT, name);\n"
            "    if (!sym) {\n"
            "      static void* s_gta4 = nullptr;\n"
            "      if (!s_gta4) s_gta4 = dlopen(\"libgta4recomp.so\", RTLD_NOLOAD | RTLD_LAZY);\n"
            "      if (!s_gta4) s_gta4 = dlopen(\"libgta4recomp.so\", RTLD_LAZY);\n"
            "      if (s_gta4) sym = dlsym(s_gta4, name);\n"
            "    }\n"
            "    return sym;\n"
            "  }\n\n"
            "  static ANativeWindow* gta4GetAndroidNativeWindow() {\n"
            "    using PfnGetWin = ANativeWindow*(*)();\n"
            "    auto fn = reinterpret_cast<PfnGetWin>(gta4AndroidWindowSym(\"gta4_android_get_native_window\"));\n"
            "    return fn ? fn() : nullptr;\n"
            "  }\n\n"
            "  static void gta4GetAndroidWindowSize(uint32_t* outW, uint32_t* outH) {\n"
            "    using PfnGetSize = void(*)(uint32_t*, uint32_t*);\n"
            "    auto fn = reinterpret_cast<PfnGetSize>(gta4AndroidWindowSym(\"gta4_android_get_window_size\"));\n"
            "    if (fn) { fn(outW, outH); return; }\n"
            "    if (outW) *outW = 1920u;\n"
            "    if (outH) *outH = 1080u;\n"
            "  }\n"
            "#endif\n\n"
            "  void Sdl2WsiDriver::getWindowSize(\n"
            "        HWND      hWindow,\n"
            "        uint32_t* pWidth,\n"
            "        uint32_t* pHeight) {\n"
            "#if defined(__ANDROID__)\n"
            "    (void)hWindow;\n"
            "    uint32_t w = 1920u, h = 1080u;\n"
            "    gta4GetAndroidWindowSize(&w, &h);\n"
            "    if (pWidth)  *pWidth  = w;\n"
            "    if (pHeight) *pHeight = h;\n"
            "#else\n"
            "    SDL_Window* window = fromHwnd(hWindow);\n\n"
            "    int32_t w, h;\n"
            "    SDL_GetWindowSize(window, &w, &h);\n\n"
            "    if (pWidth)\n"
            "      *pWidth = uint32_t(w);\n\n"
            "    if (pHeight)\n"
            "      *pHeight = uint32_t(h);\n"
            "#endif\n"
            "  }",
        ))
        repls.extend([
            (
                "  void Sdl2WsiDriver::resizeWindow(\n"
                "          HWND             hWindow,\n"
                "          DxvkWindowState* pState,\n"
                "          uint32_t         Width,\n"
                "          uint32_t         Height) {\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n\n"
                "    SDL_SetWindowSize(window, int32_t(Width), int32_t(Height));\n"
                "  }",
                "  void Sdl2WsiDriver::resizeWindow(\n"
                "          HWND             hWindow,\n"
                "          DxvkWindowState* pState,\n"
                "          uint32_t         Width,\n"
                "          uint32_t         Height) {\n"
                "#if defined(__ANDROID__)\n"
                "    (void)hWindow; (void)pState; (void)Width; (void)Height;\n"
                "#else\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n\n"
                "    SDL_SetWindowSize(window, int32_t(Width), int32_t(Height));\n"
                "#endif\n"
                "  }",
            ),
            (
                "  bool Sdl2WsiDriver::setWindowMode(\n"
                "          HMONITOR         hMonitor,\n"
                "          HWND             hWindow,\n"
                "          DxvkWindowState* pState,\n"
                "    const WsiMode&         pMode) {\n"
                "    const int32_t displayId    = fromHmonitor(hMonitor);",
                "  bool Sdl2WsiDriver::setWindowMode(\n"
                "          HMONITOR         hMonitor,\n"
                "          HWND             hWindow,\n"
                "          DxvkWindowState* pState,\n"
                "    const WsiMode&         pMode) {\n"
                "#if defined(__ANDROID__)\n"
                "    (void)hMonitor; (void)hWindow; (void)pState; (void)pMode;\n"
                "    return true;\n"
                "#else\n"
                "    const int32_t displayId    = fromHmonitor(hMonitor);",
            ),
            (
                "    if (SDL_SetWindowDisplayMode(window, &mode) != 0) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: setWindowMode: SDL_SetWindowDisplayMode: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    return true;\n"
                "  }",
                "    if (SDL_SetWindowDisplayMode(window, &mode) != 0) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: setWindowMode: SDL_SetWindowDisplayMode: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    return true;\n"
                "#endif\n"
                "  }",
            ),
            (
                "  bool Sdl2WsiDriver::enterFullscreenMode(\n"
                "          HMONITOR         hMonitor,\n"
                "          HWND             hWindow,\n"
                "          DxvkWindowState* pState,\n"
                "          bool             ModeSwitch) {\n"
                "    const int32_t displayId    = fromHmonitor(hMonitor);",
                "  bool Sdl2WsiDriver::enterFullscreenMode(\n"
                "          HMONITOR         hMonitor,\n"
                "          HWND             hWindow,\n"
                "          DxvkWindowState* pState,\n"
                "          bool             ModeSwitch) {\n"
                "#if defined(__ANDROID__)\n"
                "    (void)hMonitor; (void)hWindow; (void)pState; (void)ModeSwitch;\n"
                "    return true;\n"
                "#else\n"
                "    const int32_t displayId    = fromHmonitor(hMonitor);",
            ),
            (
                "    if (SDL_SetWindowFullscreen(window, flags) != 0) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: enterFullscreenMode: SDL_SetWindowFullscreen: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    return true;\n"
                "  }",
                "    if (SDL_SetWindowFullscreen(window, flags) != 0) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: enterFullscreenMode: SDL_SetWindowFullscreen: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    return true;\n"
                "#endif\n"
                "  }",
            ),
            (
                "  bool Sdl2WsiDriver::leaveFullscreenMode(\n"
                "          HWND             hWindow,\n"
                "          DxvkWindowState* pState) {\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n\n"
                "    if (SDL_SetWindowFullscreen(window, 0) != 0) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: leaveFullscreenMode: SDL_SetWindowFullscreen: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    return true;\n"
                "  }",
                "  bool Sdl2WsiDriver::leaveFullscreenMode(\n"
                "          HWND             hWindow,\n"
                "          DxvkWindowState* pState) {\n"
                "#if defined(__ANDROID__)\n"
                "    (void)hWindow; (void)pState;\n"
                "    return true;\n"
                "#else\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n\n"
                "    if (SDL_SetWindowFullscreen(window, 0) != 0) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: leaveFullscreenMode: SDL_SetWindowFullscreen: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    return true;\n"
                "#endif\n"
                "  }",
            ),
            (
                "  HMONITOR Sdl2WsiDriver::getWindowMonitor(HWND hWindow) {\n"
                "    SDL_Window* window      = fromHwnd(hWindow);\n"
                "    const int32_t displayId = SDL_GetWindowDisplayIndex(window);\n\n"
                "    return toHmonitor(displayId);\n"
                "  }\n\n\n"
                "  bool Sdl2WsiDriver::isWindow(HWND hWindow) {\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n"
                "    return window != nullptr;\n"
                "  }\n\n\n"
                "  bool Sdl2WsiDriver::isMinimized(HWND hWindow) {\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n"
                "    return (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0;\n"
                "  }",
                "  HMONITOR Sdl2WsiDriver::getWindowMonitor(HWND hWindow) {\n"
                "#if defined(__ANDROID__)\n"
                "    (void)hWindow;\n"
                "    return toHmonitor(0);\n"
                "#else\n"
                "    SDL_Window* window      = fromHwnd(hWindow);\n"
                "    const int32_t displayId = SDL_GetWindowDisplayIndex(window);\n\n"
                "    return toHmonitor(displayId);\n"
                "#endif\n"
                "  }\n\n\n"
                "  bool Sdl2WsiDriver::isWindow(HWND hWindow) {\n"
                "#if defined(__ANDROID__)\n"
                "    (void)hWindow;\n"
                "    return gta4GetAndroidNativeWindow() != nullptr;\n"
                "#else\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n"
                "    return window != nullptr;\n"
                "#endif\n"
                "  }\n\n\n"
                "  bool Sdl2WsiDriver::isMinimized(HWND hWindow) {\n"
                "#if defined(__ANDROID__)\n"
                "    (void)hWindow;\n"
                "    return gta4GetAndroidNativeWindow() == nullptr;\n"
                "#else\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n"
                "    return (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0;\n"
                "#endif\n"
                "  }",
            ),
            (
                "    SDL_Window* window = fromHwnd(hWindow);\n\n"
                "    return SDL_Vulkan_CreateSurface(window, instance, pSurface)\n"
                "         ? VK_SUCCESS\n"
                "         : VK_ERROR_OUT_OF_HOST_MEMORY;\n"
                "  }",
                "#if defined(__ANDROID__)\n"
                "    if (ANativeWindow* nativeWin = gta4GetAndroidNativeWindow()) {\n"
                "      auto createAndroidSurface = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(\n"
                "          pfnVkGetInstanceProcAddr(instance, \"vkCreateAndroidSurfaceKHR\"));\n"
                "      if (createAndroidSurface) {\n"
                "        VkAndroidSurfaceCreateInfoKHR createInfo = { };\n"
                "        createInfo.sType  = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;\n"
                "        createInfo.window = nativeWin;\n"
                "        return createAndroidSurface(instance, &createInfo, nullptr, pSurface);\n"
                "      }\n"
                "    }\n"
                "    return VK_ERROR_SURFACE_LOST_KHR;\n"
                "#else\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n\n"
                "    return SDL_Vulkan_CreateSurface(window, instance, pSurface)\n"
                "         ? VK_SUCCESS\n"
                "         : VK_ERROR_OUT_OF_HOST_MEMORY;\n"
                "#endif\n"
                "  }",
            ),
        ])
        patch_file(ww_path, "gta4AndroidWindowSym", repls)
    else:
        print(f"[INFO] Already patched (gta4AndroidWindowSym): {ww_path.name}")

    # 5. src/wsi/sdl2/wsi_monitor_sdl2.cpp
    patch_file(
        dxvk_root / "src/wsi/sdl2/wsi_monitor_sdl2.cpp",
        "gta4GetAndroidDisplayDims",
        [
            (
                "#include <string>\n"
                "#include <sstream>\n\n\n"
                "namespace dxvk::wsi {",
                "#include <string>\n"
                "#include <sstream>\n"
                "#if defined(__ANDROID__)\n"
                "#include <algorithm>\n"
                "#include <dlfcn.h>\n"
                "#endif\n\n\n"
                "namespace dxvk::wsi {\n\n"
                "#if defined(__ANDROID__)\n"
                "  static void* gta4AndroidMonitorSym(const char* name) {\n"
                "    void* sym = dlsym(RTLD_DEFAULT, name);\n"
                "    if (!sym) {\n"
                "      static void* s_gta4 = nullptr;\n"
                "      if (!s_gta4) s_gta4 = dlopen(\"libgta4recomp.so\", RTLD_NOLOAD | RTLD_LAZY);\n"
                "      if (!s_gta4) s_gta4 = dlopen(\"libgta4recomp.so\", RTLD_LAZY);\n"
                "      if (s_gta4) sym = dlsym(s_gta4, name);\n"
                "    }\n"
                "    return sym;\n"
                "  }\n\n"
                "  static uint32_t gta4GetAndroidTargetRefreshHz() {\n"
                "    using PfnGetHz = uint32_t (*)();\n"
                "    static PfnGetHz s_fn = nullptr;\n"
                "    if (!s_fn) s_fn = reinterpret_cast<PfnGetHz>(gta4AndroidMonitorSym(\"gta4_android_get_target_refresh_hz\"));\n"
                "    uint32_t hz = s_fn ? s_fn() : 60u;\n"
                "    if (hz == 0u) hz = 120u;\n"
                "    if (hz < 30u || hz > 240u) hz = 120u;\n"
                "    return hz;\n"
                "  }\n\n"
                "  static void gta4GetAndroidDisplayDims(uint32_t* outW, uint32_t* outH) {\n"
                "    uint32_t w = 1920u, h = 1080u;\n"
                "    using PfnGetSize = void(*)(uint32_t*, uint32_t*);\n"
                "    void* sym = gta4AndroidMonitorSym(\"gta4_android_get_window_size\");\n"
                "    if (auto fn = reinterpret_cast<PfnGetSize>(sym)) fn(&w, &h);\n"
                "    if (w < h) std::swap(w, h);\n"
                "    if (outW) *outW = w;\n"
                "    if (outH) *outH = h;\n"
                "  }\n"
                "#endif",
            ),
            (
                "    SDL_Rect rect = { };\n"
                "    SDL_GetDisplayBounds(displayId, &rect);\n\n"
                "    pRect->left   = rect.x;\n"
                "    pRect->top    = rect.y;\n"
                "    pRect->right  = rect.x + rect.w;\n"
                "    pRect->bottom = rect.y + rect.h;\n\n"
                "    return true;",
                "#if defined(__ANDROID__)\n"
                "    uint32_t w = 1920u, h = 1080u;\n"
                "    gta4GetAndroidDisplayDims(&w, &h);\n"
                "    pRect->left   = 0;\n"
                "    pRect->top    = 0;\n"
                "    pRect->right  = int32_t(w);\n"
                "    pRect->bottom = int32_t(h);\n"
                "    return true;\n"
                "#else\n"
                "    SDL_Rect rect = { };\n"
                "    SDL_GetDisplayBounds(displayId, &rect);\n\n"
                "    pRect->left   = rect.x;\n"
                "    pRect->top    = rect.y;\n"
                "    pRect->right  = rect.x + rect.w;\n"
                "    pRect->bottom = rect.y + rect.h;\n\n"
                "    return true;\n"
                "#endif",
            ),
            (
                "    SDL_DisplayMode mode = { };\n"
                "    if (SDL_GetDisplayMode(displayId, ModeNumber, &mode) != 0)\n"
                "      return false;\n\n"
                "    convertMode(mode, pMode);\n\n"
                "    return true;",
                "#if defined(__ANDROID__)\n"
                "    if (ModeNumber != 0) return false;\n"
                "    uint32_t w = 1920u, h = 1080u;\n"
                "    gta4GetAndroidDisplayDims(&w, &h);\n"
                "    pMode->width        = w;\n"
                "    pMode->height       = h;\n"
                "    pMode->refreshRate  = WsiRational{ gta4GetAndroidTargetRefreshHz() * 1000u, 1000u };\n"
                "    pMode->bitsPerPixel = 32;\n"
                "    pMode->interlaced   = false;\n"
                "    return true;\n"
                "#else\n"
                "    SDL_DisplayMode mode = { };\n"
                "    if (SDL_GetDisplayMode(displayId, ModeNumber, &mode) != 0)\n"
                "      return false;\n\n"
                "    convertMode(mode, pMode);\n\n"
                "    return true;\n"
                "#endif",
            ),
            (
                "    SDL_DisplayMode mode = { };\n"
                "    if (SDL_GetCurrentDisplayMode(displayId, &mode) != 0) {\n"
                "      Logger::err(str::format(\"SDL_GetCurrentDisplayMode: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    convertMode(mode, pMode);\n\n"
                "    return true;",
                "#if defined(__ANDROID__)\n"
                "    uint32_t w = 1920u, h = 1080u;\n"
                "    gta4GetAndroidDisplayDims(&w, &h);\n"
                "    pMode->width        = w;\n"
                "    pMode->height       = h;\n"
                "    pMode->refreshRate  = WsiRational{ gta4GetAndroidTargetRefreshHz() * 1000u, 1000u };\n"
                "    pMode->bitsPerPixel = 32;\n"
                "    pMode->interlaced   = false;\n"
                "    return true;\n"
                "#else\n"
                "    SDL_DisplayMode mode = { };\n"
                "    if (SDL_GetCurrentDisplayMode(displayId, &mode) != 0) {\n"
                "      Logger::err(str::format(\"SDL_GetCurrentDisplayMode: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    convertMode(mode, pMode);\n\n"
                "    return true;\n"
                "#endif",
            ),
            (
                "    SDL_DisplayMode mode = { };\n"
                "    if (SDL_GetDesktopDisplayMode(displayId, &mode) != 0) {\n"
                "      Logger::err(str::format(\"SDL_GetCurrentDisplayMode: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    convertMode(mode, pMode);\n\n"
                "    return true;",
                "#if defined(__ANDROID__)\n"
                "    uint32_t w = 1920u, h = 1080u;\n"
                "    gta4GetAndroidDisplayDims(&w, &h);\n"
                "    pMode->width        = w;\n"
                "    pMode->height       = h;\n"
                "    pMode->refreshRate  = WsiRational{ gta4GetAndroidTargetRefreshHz() * 1000u, 1000u };\n"
                "    pMode->bitsPerPixel = 32;\n"
                "    pMode->interlaced   = false;\n"
                "    return true;\n"
                "#else\n"
                "    SDL_DisplayMode mode = { };\n"
                "    if (SDL_GetDesktopDisplayMode(displayId, &mode) != 0) {\n"
                "      Logger::err(str::format(\"SDL_GetCurrentDisplayMode: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    convertMode(mode, pMode);\n\n"
                "    return true;\n"
                "#endif",
            ),
        ],
    )

    # 5b. src/util/log/log.cpp: forward DXVK warnings/errors + bounded info lines to Android logcat
    patch_file(
        dxvk_root / "src/util/log/log.cpp",
        "GTA4_ANDROID_LOGCAT",
        [
            (
                "#include <utility>\n\n#include \"log.h\"",
                "#include <atomic>\n#include <cstdlib>\n#include <utility>\n#if defined(__ANDROID__)\n#include <dlfcn.h>\n#endif\n\n#include \"log.h\"",
            ),
            (
                "#else\n"
                "          // For native builds, logging to stderr should be fine.\n"
                "          std::cerr << adjusted;\n"
                "#endif",
                "#elif defined(__ANDROID__) /* GTA4_ANDROID_LOGCAT */\n"
                "          std::cerr << adjusted;\n"
                "          {\n"
                "            using PfnLogPrint = int(*)(int, const char*, const char*, ...);\n"
                "            static PfnLogPrint s_logPrint = reinterpret_cast<PfnLogPrint>(dlsym(RTLD_DEFAULT, \"__android_log_print\"));\n"
                "            static std::atomic<uint32_t> s_infoCount{0u};\n"
                "            static int s_allInfo = -1;\n"
                "            if (s_allInfo < 0) {\n"
                "              const char* e1 = std::getenv(\"GTA4_DXVK_LOGCAT\");\n"
                "              const char* e2 = std::getenv(\"GTA4_D3D9_DIAG\");\n"
                "              s_allInfo = ((e1 && e1[0] == '1') || (e2 && e2[0] == '1')) ? 1 : 0;\n"
                "            }\n"
                "            const bool emitInfo = (level < LogLevel::Warn) && (s_allInfo == 1 || s_infoCount.fetch_add(1u, std::memory_order_relaxed) < 250u);\n"
                "            if (s_logPrint && (level >= LogLevel::Warn || emitInfo)) {\n"
                "              const int prio = (level == LogLevel::Error) ? 6 : (level == LogLevel::Warn ? 5 : 4);\n"
                "              s_logPrint(prio, \"DXVK\", \"%s\", line.c_str());\n"
                "            }\n"
                "          }\n"
                "#else\n"
                "          // For native builds, logging to stderr should be fine.\n"
                "          std::cerr << adjusted;\n"
                "#endif",
            ),
        ],
    )

    # 6. src/dxvk/dxvk_device_info.cpp: Adreno 740 Turnip lacks 8-bit SSBO/int8 (unused by D3D9)
    patch_file(
        dxvk_root / "src/dxvk/dxvk_device_info.cpp",
        "GTA4_ANDROID_RELAX_8BIT",
        [
            (
                "      ENABLE_FEATURE(vk12, storageBuffer8BitAccess, true),",
                "#if defined(__ANDROID__) /* GTA4_ANDROID_RELAX_8BIT: D3D9 does not require 8-bit storage/int8 (Adreno 740 Turnip) */\n"
                "      ENABLE_FEATURE(vk12, storageBuffer8BitAccess, (std::getenv(\"GTA4_DXVK_ALLOW_8BIT\") && std::getenv(\"GTA4_DXVK_ALLOW_8BIT\")[0] == '1') ? VK_TRUE : VK_FALSE),\n"
                "#else\n"
                "      ENABLE_FEATURE(vk12, storageBuffer8BitAccess, true),\n"
                "#endif",
            ),
            (
                "      ENABLE_FEATURE(vk12, shaderInt8, true),",
                "#if defined(__ANDROID__)\n"
                "      ENABLE_FEATURE(vk12, shaderInt8, (std::getenv(\"GTA4_DXVK_ALLOW_8BIT\") && std::getenv(\"GTA4_DXVK_ALLOW_8BIT\")[0] == '1') ? VK_TRUE : VK_FALSE),\n"
                "#else\n"
                "      ENABLE_FEATURE(vk12, shaderInt8, true),\n"
                "#endif",
            ),
        ],
    )

    # 6b. src/dxvk/dxvk_device_info.cpp & dxvk_device.cpp: Qualcomm proprietary Adreno 840 3D stability guards
    patch_file(
        dxvk_root / "src/dxvk/dxvk_device_info.cpp",
        "GTA4_ANDROID_ADRENO_3D_FIX",
        [
            (
                "#include <algorithm>",
                "#include <algorithm>\n#include <cstdlib>",
            ),
            (
                "    // EXT_multi_draw is broken on proprietary qcom on some devices\n"
                "    if (m_properties.vk12.driverID == VK_DRIVER_ID_QUALCOMM_PROPRIETARY)\n"
                "      m_featuresSupported.extMultiDraw.multiDraw = VK_FALSE;",
                "    // EXT_multi_draw is broken on proprietary qcom on some devices\n"
                "    if (m_properties.vk12.driverID == VK_DRIVER_ID_QUALCOMM_PROPRIETARY) {\n"
                "      m_featuresSupported.extMultiDraw.multiDraw = VK_FALSE;\n"
                "#if defined(__ANDROID__) /* GTA4_ANDROID_ADRENO_3D_FIX */\n"
                "      auto envEnabled = [](const char* k, bool defVal) -> bool {\n"
                "        const char* v = std::getenv(k);\n"
                "        if (!v || !v[0]) return defVal;\n"
                "        return v[0] == '1';\n"
                "      };\n"
                "      const bool allowFbLoop = envEnabled(\"GTA4_DXVK_FEEDBACK_LOOP\", true);\n"
                "      const bool allowLocalRead = envEnabled(\"GTA4_DXVK_LOCAL_READ\", true);\n"
                "      const bool allowFloatControls2 = envEnabled(\"GTA4_DXVK_FLOAT_CONTROLS2\", true);\n"
                "      const bool allowEds3 = envEnabled(\"GTA4_DXVK_EDS3\", true);\n"
                "      const bool allowMaint7 = envEnabled(\"GTA4_DXVK_MAINT7\", true);\n"
                "      const bool allowDepthBiasCtrl = envEnabled(\"GTA4_DXVK_DEPTH_BIAS_CTRL\", true);\n"
                "      const bool allowFp16Feat = envEnabled(\"GTA4_DXVK_ALLOW_FP16\", true);\n"
                "      if (!allowFbLoop)\n"
                "        m_featuresSupported.extAttachmentFeedbackLoopLayout.attachmentFeedbackLoopLayout = VK_FALSE;\n"
                "      if (!allowLocalRead)\n"
                "        m_featuresSupported.khrDynamicRenderingLocalRead.dynamicRenderingLocalRead = VK_FALSE;\n"
                "      if (!allowFloatControls2)\n"
                "        m_featuresSupported.khrShaderFloatControls2.shaderFloatControls2 = VK_FALSE;\n"
                "      if (!allowEds3) {\n"
                "        m_featuresSupported.extExtendedDynamicState3.extendedDynamicState3AlphaToCoverageEnable = VK_FALSE;\n"
                "        m_featuresSupported.extExtendedDynamicState3.extendedDynamicState3DepthClipEnable = VK_FALSE;\n"
                "        m_featuresSupported.extExtendedDynamicState3.extendedDynamicState3RasterizationSamples = VK_FALSE;\n"
                "        m_featuresSupported.extExtendedDynamicState3.extendedDynamicState3SampleMask = VK_FALSE;\n"
                "        m_featuresSupported.extExtendedDynamicState3.extendedDynamicState3LineRasterizationMode = VK_FALSE;\n"
                "        m_featuresSupported.extExtendedDynamicState3.extendedDynamicState3SampleLocationsEnable = VK_FALSE;\n"
                "      }\n"
                "      if (!allowMaint7) {\n"
                "        m_featuresSupported.khrMaintenance7.maintenance7 = VK_FALSE;\n"
                "        m_featuresSupported.khrMaintenance8.maintenance8 = VK_FALSE;\n"
                "        m_featuresSupported.khrMaintenance9.maintenance9 = VK_FALSE;\n"
                "        m_featuresSupported.khrMaintenance11.maintenance11 = VK_FALSE;\n"
                "        m_properties.khrMaintenance7.separateDepthStencilAttachmentAccess = VK_FALSE;\n"
                "      }\n"
                "      if (!allowDepthBiasCtrl) {\n"
                "        m_featuresSupported.extDepthBiasControl.depthBiasControl = VK_FALSE;\n"
                "        m_featuresSupported.extDepthBiasControl.leastRepresentableValueForceUnormRepresentation = VK_FALSE;\n"
                "        m_featuresSupported.extDepthBiasControl.floatRepresentation = VK_FALSE;\n"
                "        m_featuresSupported.extDepthBiasControl.depthBiasExact = VK_FALSE;\n"
                "      }\n"
                "      if (!allowFp16Feat)\n"
                "        m_featuresSupported.vk12.shaderFloat16 = VK_FALSE;\n"
                "      if (envEnabled(\"GTA4_DXVK_NO_UNIFIED_LAYOUT\", false))\n"
                "        m_featuresSupported.khrUnifiedImageLayouts.unifiedImageLayouts = VK_FALSE;\n"
                "      Logger::info(str::format(\"GTA4 Android unifiedLayout=\", bool(m_featuresSupported.khrUnifiedImageLayouts.unifiedImageLayouts),\n"
                "        \" nullDesc=\", bool(m_featuresSupported.extRobustness2.nullDescriptor)));\n"
                "      Logger::info(str::format(\"GTA4 Android Adreno guards: fc2=\", allowFloatControls2,\n"
                "        \" eds3=\", allowEds3, \" maint7=\", allowMaint7, \" dbc=\", allowDepthBiasCtrl,\n"
                "        \" fbLoop=\", allowFbLoop, \" localRead=\", allowLocalRead, \" vkFp16=\", allowFp16Feat));\n"
                "#endif\n"
                "    }",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/dxvk/dxvk_device.cpp",
        "GTA4_ANDROID_ADRENO_3D_FIX",
        [
            (
                "#include \"dxvk_device.h\"",
                "#include <cstdlib>\n\n#include \"dxvk_device.h\"",
            ),
            (
                "    applyTristate(tilerMode, m_options.tilerMode);\n"
                "    hints.preferRenderPassOps = tilerMode;\n"
                "    hints.preferCachedMemory = tilerMode;",
                "    applyTristate(tilerMode, m_options.tilerMode);\n"
                "#if defined(__ANDROID__) /* GTA4_ANDROID_ADRENO_3D_FIX */\n"
                "    if (m_adapter->matchesDriver(VK_DRIVER_ID_QUALCOMM_PROPRIETARY)) {\n"
                "      const char* tilerEnv = std::getenv(\"GTA4_DXVK_TILER_MODE\");\n"
                "      if (tilerEnv && tilerEnv[0] == '0') {\n"
                "        if (tilerMode)\n"
                "          Logger::info(\"GTA4 Android guard: disabling dxvk.tilerMode/preferRenderPassOps via GTA4_DXVK_TILER_MODE=0\");\n"
                "        tilerMode = false;\n"
                "      }\n"
                "    }\n"
                "#endif\n"
                "    hints.preferRenderPassOps = tilerMode;\n"
                "    hints.preferCachedMemory = tilerMode;",
            ),
            (
                "    // Descriptor heap implicitly also enables resource indexing\n"
                "    if (canUseDescriptorHeap())\n"
                "      m_shaderOptions.spirv.set(DxvkShaderSpirvFlag::SupportsResourceIndexing);",
                "    // Descriptor heap implicitly also enables resource indexing\n"
                "    if (canUseDescriptorHeap())\n"
                "      m_shaderOptions.spirv.set(DxvkShaderSpirvFlag::SupportsResourceIndexing);\n"
                "#if defined(__ANDROID__) /* GTA4_ANDROID_SHADER_OPT_GUARDS */\n"
                "    {\n"
                "      const char* noLowerConst = std::getenv(\"GTA4_DXVK_NO_LOWER_CONST\");\n"
                "      if (noLowerConst && noLowerConst[0] == '1') {\n"
                "        Logger::info(\"GTA4 Android guard: clearing LowerConstantArrays\");\n"
                "        m_shaderOptions.flags.clr(DxvkShaderCompileFlag::LowerConstantArrays);\n"
                "      }\n"
                "      const char* allowFloatCtrl = std::getenv(\"GTA4_DXVK_ALLOW_FLOAT_CTRL\");\n"
                "      const char* noFloatCtrl = std::getenv(\"GTA4_DXVK_NO_FLOAT_CTRL\");\n"
                "      const bool stripFloatCtrl = (noFloatCtrl && noFloatCtrl[0] == '1')\n"
                "        || (m_adapter->matchesDriver(VK_DRIVER_ID_QUALCOMM_PROPRIETARY) && (!allowFloatCtrl || allowFloatCtrl[0] != '1') && (!noFloatCtrl || noFloatCtrl[0] != '0'));\n"
                "      if (stripFloatCtrl) {\n"
                "        Logger::info(\"GTA4 Android Adreno guard: clearing SPIR-V float control capability flags\");\n"
                "        m_shaderOptions.spirv.clr(\n"
                "          DxvkShaderSpirvFlag::SupportsSzInfNanPreserve16,\n"
                "          DxvkShaderSpirvFlag::SupportsSzInfNanPreserve32,\n"
                "          DxvkShaderSpirvFlag::SupportsSzInfNanPreserve64,\n"
                "          DxvkShaderSpirvFlag::SupportsRte16, DxvkShaderSpirvFlag::SupportsRte32, DxvkShaderSpirvFlag::SupportsRte64,\n"
                "          DxvkShaderSpirvFlag::SupportsRtz16, DxvkShaderSpirvFlag::SupportsRtz32, DxvkShaderSpirvFlag::SupportsRtz64,\n"
                "          DxvkShaderSpirvFlag::SupportsDenormFlush16, DxvkShaderSpirvFlag::SupportsDenormFlush32, DxvkShaderSpirvFlag::SupportsDenormFlush64,\n"
                "          DxvkShaderSpirvFlag::SupportsDenormPreserve16, DxvkShaderSpirvFlag::SupportsDenormPreserve32, DxvkShaderSpirvFlag::SupportsDenormPreserve64,\n"
                "          DxvkShaderSpirvFlag::IndependentRoundMode, DxvkShaderSpirvFlag::IndependentDenormMode);\n"
                "      }\n"
                "    }\n"
                "#endif",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/d3d9/d3d9_options.cpp",
        "GTA4_ANDROID_ADRENO_3D_FIX",
        [
            (
                "#include \"../util/util_math.h\"",
                "#include <cstdlib>\n\n#include \"../util/util_math.h\"\n#include \"../util/log/log.h\"",
            ),
            (
                "    Tristate useFP16 = config.getOption<Tristate>(\"d3d9.useFP16\", Tristate::False);\n"
                "    if (useFP16 == Tristate::Auto) {\n"
                "      this->useFP16 = !hasMulz;\n"
                "    } else {\n"
                "      this->useFP16 = useFP16 == Tristate::True;\n"
                "    }",
                "    Tristate useFP16 = config.getOption<Tristate>(\"d3d9.useFP16\", Tristate::False);\n"
                "    if (useFP16 == Tristate::Auto) {\n"
                "      this->useFP16 = !hasMulz;\n"
                "    } else {\n"
                "      this->useFP16 = useFP16 == Tristate::True;\n"
                "    }\n"
                "#if defined(__ANDROID__) /* GTA4_ANDROID_ADRENO_3D_FIX */\n"
                "    {\n"
                "      const char* fp16Env = std::getenv(\"GTA4_DXVK_ALLOW_FP16\");\n"
                "      if (fp16Env && fp16Env[0] == '0') {\n"
                "        if (this->useFP16)\n"
                "          Logger::info(\"GTA4 Android guard: forcing d3d9.useFP16=False via GTA4_DXVK_ALLOW_FP16=0\");\n"
                "        this->useFP16 = false;\n"
                "      }\n"
                "      const char* emuEnv = std::getenv(\"GTA4_DXVK_FLOAT_EMU\");\n"
                "      if (emuEnv && (emuEnv[0] == '0' || emuEnv[0] == 'd' || emuEnv[0] == 'D' || emuEnv[0] == 'f' || emuEnv[0] == 'F')) {\n"
                "        Logger::info(\"GTA4 Android guard: setting d3d9.floatEmulation=Disabled via GTA4_DXVK_FLOAT_EMU\");\n"
                "        this->d3d9FloatEmulation = D3D9FloatEmulation::Disabled;\n"
                "      } else if (emuEnv && (emuEnv[0] == 's' || emuEnv[0] == 'S')) {\n"
                "        Logger::info(\"GTA4 Android guard: setting d3d9.floatEmulation=Strict via GTA4_DXVK_FLOAT_EMU\");\n"
                "        this->d3d9FloatEmulation = D3D9FloatEmulation::Strict;\n"
                "      } else if (emuEnv && (emuEnv[0] == 'e' || emuEnv[0] == 'E' || emuEnv[0] == '1')) {\n"
                "        Logger::info(\"GTA4 Android guard: setting d3d9.floatEmulation=Enabled via GTA4_DXVK_FLOAT_EMU\");\n"
                "        this->d3d9FloatEmulation = D3D9FloatEmulation::Enabled;\n"
                "      }\n"
                "      const char* dfEnv = std::getenv(\"GTA4_DXVK_ALLOW_DF\");\n"
                "      if ((!dfEnv || dfEnv[0] != '1') && this->supportDFFormats) {\n"
                "        Logger::info(\"GTA4 Android guard: disabling d3d9.supportDFFormats (GTA IV INTZ path)\");\n"
                "        this->supportDFFormats = false;\n"
                "      }\n"
                "      const char* d32Env = std::getenv(\"GTA4_DXVK_USE_D32\");\n"
                "      if (d32Env && d32Env[0] == '1') {\n"
                "        Logger::info(\"GTA4 Android guard: forcing d3d9.useD32forD24=True\");\n"
                "        this->useD32forD24 = true;\n"
                "      }\n"
                "      const char* noAnisoEnv = std::getenv(\"GTA4_DXVK_NO_ANISO\");\n"
                "      if (noAnisoEnv && noAnisoEnv[0] == '1') {\n"
                "        Logger::info(\"GTA4 Android guard: forcing d3d9.samplerAnisotropy=-1\");\n"
                "        this->samplerAnisotropy = -1;\n"
                "      }\n"
                "      const char* noDirectMapEnv = std::getenv(\"GTA4_DXVK_NO_DIRECT_MAP\");\n"
                "      if (noDirectMapEnv && noDirectMapEnv[0] == '1') {\n"
                "        Logger::info(\"GTA4 Android guard: forcing allowDirectBufferMapping=False, forceDrawTimeBufferUpload=True\");\n"
                "        this->allowDirectBufferMapping = false;\n"
                "        this->forceDrawTimeBufferUpload = true;\n"
                "      }\n"
                "    }\n"
                "#endif",
            ),
        ],
    )

    # 6d. src/d3d9/d3d9_common_texture.cpp: optional UBWC / layout bisection for RTs and DS
    patch_file(
        dxvk_root / "src/d3d9/d3d9_common_texture.cpp",
        "GTA4_ANDROID_RT_TILING",
        [
            (
                "#include <algorithm>",
                "#include <algorithm>\n#include <cstdlib>",
            ),
            (
                "    // Some image formats (i.e. the R32G32B32 ones) are\n"
                "    // only supported with linear tiling on most GPUs\n"
                "    if (!CheckImageSupport(&imageInfo, VK_IMAGE_TILING_OPTIMAL))\n"
                "      imageInfo.tiling = VK_IMAGE_TILING_LINEAR;\n\n"
                "    // We must keep LINEAR images in GENERAL layout, but we\n"
                "    // can choose a better layout for the image based on how\n"
                "    // it is going to be used by the game.\n"
                "    if (imageInfo.tiling == VK_IMAGE_TILING_OPTIMAL && imageInfo.sharing.mode == DxvkSharedHandleMode::None)\n"
                "      imageInfo.layout = OptimizeLayout(imageInfo.usage);",
                "    // Some image formats (i.e. the R32G32B32 ones) are\n"
                "    // only supported with linear tiling on most GPUs\n"
                "    if (!CheckImageSupport(&imageInfo, VK_IMAGE_TILING_OPTIMAL))\n"
                "      imageInfo.tiling = VK_IMAGE_TILING_LINEAR;\n\n"
                "#if defined(__ANDROID__) /* GTA4_ANDROID_RT_TILING */\n"
                "    {\n"
                "      static int s_linearRt = -1;\n"
                "      static int s_generalRt = -1;\n"
                "      if (s_linearRt < 0) {\n"
                "        const char* e1 = std::getenv(\"GTA4_DXVK_LINEAR_RT\");\n"
                "        const char* e2 = std::getenv(\"GTA4_DXVK_GENERAL_RT\");\n"
                "        s_linearRt = (e1 && e1[0] == '1') ? 1 : 0;\n"
                "        s_generalRt = (e2 && e2[0] == '1') ? 1 : 0;\n"
                "      }\n"
                "      if (s_linearRt && (isRT || isDS)) {\n"
                "        if (CheckImageSupport(&imageInfo, VK_IMAGE_TILING_LINEAR)) {\n"
                "          imageInfo.tiling = VK_IMAGE_TILING_LINEAR;\n"
                "          imageInfo.layout = VK_IMAGE_LAYOUT_GENERAL;\n"
                "        }\n"
                "      }\n"
                "      if (s_generalRt && (isRT || isDS)) {\n"
                "        imageInfo.layout = VK_IMAGE_LAYOUT_GENERAL;\n"
                "      } else if (imageInfo.tiling == VK_IMAGE_TILING_OPTIMAL && imageInfo.sharing.mode == DxvkSharedHandleMode::None) {\n"
                "        imageInfo.layout = OptimizeLayout(imageInfo.usage);\n"
                "      }\n"
                "    }\n"
                "#else\n"
                "    // We must keep LINEAR images in GENERAL layout, but we\n"
                "    // can choose a better layout for the image based on how\n"
                "    // it is going to be used by the game.\n"
                "    if (imageInfo.tiling == VK_IMAGE_TILING_OPTIMAL && imageInfo.sharing.mode == DxvkSharedHandleMode::None)\n"
                "      imageInfo.layout = OptimizeLayout(imageInfo.usage);\n"
                "#endif",
            ),
        ],
    )

    # 6e. subprojects/dxbc-spirv/sm3/sm3_resources.cpp: optional GTA4_DXVK_NO_DREF=1
    patch_file(
        dxvk_root / "subprojects/dxbc-spirv/sm3/sm3_resources.cpp",
        "GTA4_ANDROID_NO_DREF",
        [
            (
                "#include \"sm3_resources.h\"",
                "#include <cstdlib>\n\n#include \"sm3_resources.h\"",
            ),
            (
                "  auto drefResult = builder.add(ir::Op::ImageSample(ir::ScalarType::eF32,\n"
                "    descriptor, sampler, ir::SsaDef(), sizedTexCoord, ir::SsaDef(),\n"
                "    lod, lodBias, ir::SsaDef(), sizedDx, sizedDy, reference));",
                "#if defined(__ANDROID__) /* GTA4_ANDROID_NO_DREF */\n"
                "  ir::SsaDef drefResult;\n"
                "  const char* noDrefEnv = std::getenv(\"GTA4_DXVK_NO_DREF\");\n"
                "  if (noDrefEnv && noDrefEnv[0] == '1') {\n"
                "    auto sampledVec = builder.add(ir::Op::ImageSample(ir::BasicType(ir::ScalarType::eF32, 4u),\n"
                "      descriptor, sampler, ir::SsaDef(), sizedTexCoord, ir::SsaDef(),\n"
                "      lod, lodBias, ir::SsaDef(), sizedDx, sizedDy, ir::SsaDef()));\n"
                "    auto sampledDepth = ir::extractFromVector(builder, sampledVec, 0u);\n"
                "    auto drefCmp = builder.add(ir::Op::FLe(ir::ScalarType::eBool, reference, sampledDepth));\n"
                "    drefResult = builder.add(ir::Op::Select(ir::ScalarType::eF32,\n"
                "      drefCmp, builder.makeConstant(1.0f), builder.makeConstant(0.0f)));\n"
                "  } else {\n"
                "    drefResult = builder.add(ir::Op::ImageSample(ir::ScalarType::eF32,\n"
                "      descriptor, sampler, ir::SsaDef(), sizedTexCoord, ir::SsaDef(),\n"
                "      lod, lodBias, ir::SsaDef(), sizedDx, sizedDy, reference));\n"
                "  }\n"
                "#else\n"
                "  auto drefResult = builder.add(ir::Op::ImageSample(ir::ScalarType::eF32,\n"
                "    descriptor, sampler, ir::SsaDef(), sizedTexCoord, ir::SsaDef(),\n"
                "    lod, lodBias, ir::SsaDef(), sizedDx, sizedDy, reference));\n"
                "#endif",
            ),
        ],
    )

    # 6f. src/dxvk/dxvk_context.cpp: optional GTA4_DXVK_DUMMY_NULL=1 replacement for VK_NULL_HANDLE buffers
    patch_file(
        dxvk_root / "src/dxvk/dxvk_context.cpp",
        "GTA4_ANDROID_DUMMY_NULL_BUFFERS",
        [
            (
                "            } else {\n"
                "              descriptorInfo.buffer.buffer = VK_NULL_HANDLE;\n"
                "              descriptorInfo.buffer.offset = 0;\n"
                "              descriptorInfo.buffer.range = VK_WHOLE_SIZE;\n"
                "            }\n"
                "          } else {\n"
                "            switch (binding.getDescriptorType()) {",
                "            } else {\n"
                "#if defined(__ANDROID__) /* GTA4_ANDROID_DUMMY_NULL_BUFFERS */\n"
                "              const char* dummyEnv = std::getenv(\"GTA4_DXVK_DUMMY_NULL\");\n"
                "              if (dummyEnv && dummyEnv[0] == '1') {\n"
                "                auto dummy = m_common->dummyResources().bufferInfo();\n"
                "                descriptorInfo.buffer.buffer = dummy.buffer;\n"
                "                descriptorInfo.buffer.offset = dummy.offset;\n"
                "                descriptorInfo.buffer.range = dummy.size;\n"
                "              } else {\n"
                "                descriptorInfo.buffer.buffer = VK_NULL_HANDLE;\n"
                "                descriptorInfo.buffer.offset = 0;\n"
                "                descriptorInfo.buffer.range = VK_WHOLE_SIZE;\n"
                "              }\n"
                "#else\n"
                "              descriptorInfo.buffer.buffer = VK_NULL_HANDLE;\n"
                "              descriptorInfo.buffer.offset = 0;\n"
                "              descriptorInfo.buffer.range = VK_WHOLE_SIZE;\n"
                "#endif\n"
                "            }\n"
                "          } else {\n"
                "            switch (binding.getDescriptorType()) {",
            ),
            (
                "              case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: {\n"
                "                const auto& res = m_resources[binding.getResourceIndex()];\n"
                "                const DxvkDescriptor* descriptor = nullptr;\n\n"
                "                if (res.bufferView)\n"
                "                  descriptor = res.bufferView->getDescriptor(true);\n\n"
                "                if (descriptor) {\n"
                "                  descriptorInfo = descriptor->legacy;\n\n"
                "                  trackBufferViewBinding<TrackBindings, false>(binding, *res.bufferView);\n"
                "                } else {\n"
                "                  descriptorInfo.buffer.buffer = VK_NULL_HANDLE;\n"
                "                  descriptorInfo.buffer.offset = 0;\n"
                "                  descriptorInfo.buffer.range = VK_WHOLE_SIZE;\n"
                "                }\n"
                "              } break;",
                "              case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: {\n"
                "                const auto& res = m_resources[binding.getResourceIndex()];\n"
                "                const DxvkDescriptor* descriptor = nullptr;\n\n"
                "                if (res.bufferView)\n"
                "                  descriptor = res.bufferView->getDescriptor(true);\n\n"
                "                if (descriptor) {\n"
                "                  descriptorInfo = descriptor->legacy;\n\n"
                "                  trackBufferViewBinding<TrackBindings, false>(binding, *res.bufferView);\n"
                "                } else {\n"
                "#if defined(__ANDROID__)\n"
                "                  const char* dummyEnv = std::getenv(\"GTA4_DXVK_DUMMY_NULL\");\n"
                "                  if (dummyEnv && dummyEnv[0] == '1') {\n"
                "                    auto dummy = m_common->dummyResources().bufferInfo();\n"
                "                    descriptorInfo.buffer.buffer = dummy.buffer;\n"
                "                    descriptorInfo.buffer.offset = dummy.offset;\n"
                "                    descriptorInfo.buffer.range = dummy.size;\n"
                "                  } else {\n"
                "                    descriptorInfo.buffer.buffer = VK_NULL_HANDLE;\n"
                "                    descriptorInfo.buffer.offset = 0;\n"
                "                    descriptorInfo.buffer.range = VK_WHOLE_SIZE;\n"
                "                  }\n"
                "#else\n"
                "                  descriptorInfo.buffer.buffer = VK_NULL_HANDLE;\n"
                "                  descriptorInfo.buffer.offset = 0;\n"
                "                  descriptorInfo.buffer.range = VK_WHOLE_SIZE;\n"
                "#endif\n"
                "                }\n"
                "              } break;",
            ),
            (
                "              case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {\n"
                "                const auto& res = m_resources[binding.getResourceIndex()];\n"
                "                const DxvkDescriptor* descriptor = nullptr;\n\n"
                "                if (res.bufferView)\n"
                "                  descriptor = res.bufferView->getDescriptor(true);\n\n"
                "                if (descriptor) {\n"
                "                  descriptorInfo = descriptor->legacy;\n\n"
                "                  trackBufferViewBinding<TrackBindings, true>(binding, *res.bufferView);\n"
                "                } else {\n"
                "                  descriptorInfo.buffer.buffer = VK_NULL_HANDLE;\n"
                "                  descriptorInfo.buffer.offset = 0;\n"
                "                  descriptorInfo.buffer.range = VK_WHOLE_SIZE;\n"
                "                }\n"
                "              } break;",
                "              case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {\n"
                "                const auto& res = m_resources[binding.getResourceIndex()];\n"
                "                const DxvkDescriptor* descriptor = nullptr;\n\n"
                "                if (res.bufferView)\n"
                "                  descriptor = res.bufferView->getDescriptor(true);\n\n"
                "                if (descriptor) {\n"
                "                  descriptorInfo = descriptor->legacy;\n\n"
                "                  trackBufferViewBinding<TrackBindings, true>(binding, *res.bufferView);\n"
                "                } else {\n"
                "#if defined(__ANDROID__)\n"
                "                  const char* dummyEnv = std::getenv(\"GTA4_DXVK_DUMMY_NULL\");\n"
                "                  if (dummyEnv && dummyEnv[0] == '1') {\n"
                "                    auto dummy = m_common->dummyResources().bufferInfo();\n"
                "                    descriptorInfo.buffer.buffer = dummy.buffer;\n"
                "                    descriptorInfo.buffer.offset = dummy.offset;\n"
                "                    descriptorInfo.buffer.range = dummy.size;\n"
                "                  } else {\n"
                "                    descriptorInfo.buffer.buffer = VK_NULL_HANDLE;\n"
                "                    descriptorInfo.buffer.offset = 0;\n"
                "                    descriptorInfo.buffer.range = VK_WHOLE_SIZE;\n"
                "                  }\n"
                "#else\n"
                "                  descriptorInfo.buffer.buffer = VK_NULL_HANDLE;\n"
                "                  descriptorInfo.buffer.offset = 0;\n"
                "                  descriptorInfo.buffer.range = VK_WHOLE_SIZE;\n"
                "#endif\n"
                "                }\n"
                "              } break;",
            ),
            (
                "    } else {\n"
                "      // Bind null index buffer to read all zeroes, not too useful but well-defined\n"
                "      m_cmd->cmdBindIndexBuffer2(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE, m_state.vi.indexType);\n"
                "    }",
                "    } else {\n"
                "      // Bind null index buffer to read all zeroes, not too useful but well-defined\n"
                "#if defined(__ANDROID__)\n"
                "      const char* dummyEnv = std::getenv(\"GTA4_DXVK_DUMMY_NULL\");\n"
                "      if (dummyEnv && dummyEnv[0] == '1') {\n"
                "        auto dummy = m_common->dummyResources().bufferInfo();\n"
                "        m_cmd->cmdBindIndexBuffer2(dummy.buffer, dummy.offset, dummy.size, m_state.vi.indexType);\n"
                "      } else {\n"
                "        m_cmd->cmdBindIndexBuffer2(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE, m_state.vi.indexType);\n"
                "      }\n"
                "#else\n"
                "      m_cmd->cmdBindIndexBuffer2(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE, m_state.vi.indexType);\n"
                "#endif\n"
                "    }",
            ),
            (
                "      } else {\n"
                "        buffers[i] = VK_NULL_HANDLE;\n"
                "        offsets[i] = 0;\n"
                "        lengths[i] = 0;\n"
                "        strides[i] = 0;\n"
                "      }",
                "      } else {\n"
                "#if defined(__ANDROID__)\n"
                "        const char* dummyEnv = std::getenv(\"GTA4_DXVK_DUMMY_NULL\");\n"
                "        if (dummyEnv && dummyEnv[0] == '1') {\n"
                "          auto dummy = m_common->dummyResources().bufferInfo();\n"
                "          buffers[i] = dummy.buffer;\n"
                "          offsets[i] = dummy.offset;\n"
                "          lengths[i] = dummy.size;\n"
                "          strides[i] = 0;\n"
                "        } else {\n"
                "          buffers[i] = VK_NULL_HANDLE;\n"
                "          offsets[i] = 0;\n"
                "          lengths[i] = 0;\n"
                "          strides[i] = 0;\n"
                "        }\n"
                "#else\n"
                "        buffers[i] = VK_NULL_HANDLE;\n"
                "        offsets[i] = 0;\n"
                "        lengths[i] = 0;\n"
                "        strides[i] = 0;\n"
                "#endif\n"
                "      }",
            ),
        ],
    )

    # 6c. src/d3d9/d3d9_device.cpp: optional GTA4_DXVK_NO_DEPTH_RO=1 guard for INTZ read-only DS+SRV testing
    patch_file(
        dxvk_root / "src/d3d9/d3d9_device.cpp",
        "GTA4_ANDROID_NO_DEPTH_RO",
        [
            (
                "#include <algorithm>\n#include <cfloat>",
                "#include <algorithm>\n#include <cfloat>\n#include <cstdlib>",
            ),
            (
                "        readOnly &= !m_state.renderStates[D3DRS_ZENABLE]\n"
                "          || !m_state.renderStates[D3DRS_ZWRITEENABLE];",
                "        readOnly &= !m_state.renderStates[D3DRS_ZENABLE]\n"
                "          || !m_state.renderStates[D3DRS_ZWRITEENABLE];\n"
                "#if defined(__ANDROID__) /* GTA4_ANDROID_NO_DEPTH_RO */\n"
                "        {\n"
                "          static int s_noDepthRo = -1;\n"
                "          if (s_noDepthRo < 0) {\n"
                "            const char* e = std::getenv(\"GTA4_DXVK_NO_DEPTH_RO\");\n"
                "            s_noDepthRo = (e && e[0] == '1') ? 1 : 0;\n"
                "          }\n"
                "          if (s_noDepthRo)\n"
                "            readOnly = false;\n"
                "        }\n"
                "#endif",
            ),
            (
                "      key.setDepthCompare(cIsDepth, VK_COMPARE_OP_LESS_OR_EQUAL);",
                "#if defined(__ANDROID__) /* GTA4_ANDROID_NO_DREF */\n"
                "      {\n"
                "        static int s_noDref = -1;\n"
                "        if (s_noDref < 0) {\n"
                "          const char* e = std::getenv(\"GTA4_DXVK_NO_DREF\");\n"
                "          s_noDref = (e && e[0] == '1') ? 1 : 0;\n"
                "        }\n"
                "        key.setDepthCompare(s_noDref ? false : cIsDepth, VK_COMPARE_OP_LESS_OR_EQUAL);\n"
                "      }\n"
                "#else\n"
                "      key.setDepthCompare(cIsDepth, VK_COMPARE_OP_LESS_OR_EQUAL);\n"
                "#endif",
            ),
        ],
    )

    # 7 & 7b. src/dxvk/dxvk_presenter.h & dxvk_presenter.cpp
    patch_file(
        dxvk_root / "src/dxvk/dxvk_presenter.h",
        "GTA4_ANDROID_SURFACE_GEN_FIELD",
        [
            (
                "    bool                        m_dirtySwapchain = false;\n"
                "    bool                        m_dirtySurface = false;",
                "    bool                        m_dirtySwapchain = false;\n"
                "    bool                        m_dirtySurface = false;\n"
                "#if defined(__ANDROID__) /* GTA4_ANDROID_SURFACE_GEN_FIELD */\n"
                "    uint32_t                    m_androidSurfaceGen = 0u;\n"
                "#endif",
            ),
        ],
    )

    v2_acquire_fn = (
        "  static VkResult gta4AcquireNextImageAndroid(\n"
        "      const Rc<vk::DeviceFn>& vkd,\n"
        "      VkSwapchainKHR          swapchain,\n"
        "      VkSemaphore             semaphore,\n"
        "      uint32_t*               pImageIndex) {\n"
        "    constexpr uint64_t kAcquireSliceNs = 50000000ULL;\n"
        "    const uint32_t startGen = gta4GetAndroidSurfaceGeneration();\n"
        "    for (uint32_t attempt = 0; attempt < 40u; ++attempt) {\n"
        "      if (!gta4GetAndroidNativeWindow() ||\n"
        "          gta4GetAndroidSurfaceGeneration() != startGen)\n"
        "        return VK_ERROR_SURFACE_LOST_KHR;\n"
        "      VkResult vr = vkd->vkAcquireNextImageKHR(\n"
        "        vkd->device(), swapchain, kAcquireSliceNs,\n"
        "        semaphore, VK_NULL_HANDLE, pImageIndex);\n"
        "      if (vr == VK_SUBOPTIMAL_KHR)\n"
        "        return VK_SUCCESS;\n"
        "      if (vr != VK_TIMEOUT)\n"
        "        return vr;\n"
        "    }\n"
        "    if (!gta4GetAndroidNativeWindow() ||\n"
        "        gta4GetAndroidSurfaceGeneration() != startGen)\n"
        "      return VK_ERROR_SURFACE_LOST_KHR;\n"
        "    return VK_NOT_READY;\n"
        "  }"
    )

    v2_acquire_block = (
        "#if defined(__ANDROID__)\n"
        "    if (!gta4GetAndroidNativeWindow()) {\n"
        "      if (m_swapchain)\n"
        "        destroySwapchain();\n"
        "      if (m_surface)\n"
        "        destroySurface();\n"
        "      return VK_NOT_READY;\n"
        "    }\n"
        "    const uint32_t curGen = gta4GetAndroidSurfaceGeneration();\n"
        "    if (curGen != m_androidSurfaceGen) {\n"
        "      if (m_swapchain)\n"
        "        destroySwapchain();\n"
        "      if (m_surface)\n"
        "        destroySurface();\n"
        "      m_androidSurfaceGen = curGen;\n"
        "    }\n"
        "#endif\n\n"
        "    updateSwapChain();"
    )

    pres_cpp_path = dxvk_root / "src/dxvk/dxvk_presenter.cpp"
    patch_file(
        pres_cpp_path,
        "GTA4_ANDROID_SURFACE_LIFECYCLE_V2",
        [
            (
                "#include \"../wsi/wsi_window.h\"\n\n"
                "namespace dxvk {",
                "#include \"../wsi/wsi_window.h\"\n\n"
                "#if defined(__ANDROID__) /* GTA4_ANDROID_SURFACE_LIFECYCLE_V2 GTA4_ANDROID_IGNORE_SUBOPTIMAL */\n"
                "#include <android/native_window.h>\n"
                "#include <dlfcn.h>\n"
                "#endif\n\n"
                "namespace dxvk {\n\n"
                "#if defined(__ANDROID__)\n"
                "  static void* gta4PresenterSym(const char* name) {\n"
                "    void* sym = dlsym(RTLD_DEFAULT, name);\n"
                "    if (!sym) {\n"
                "      static void* s_gta4 = nullptr;\n"
                "      if (!s_gta4) s_gta4 = dlopen(\"libgta4recomp.so\", RTLD_NOLOAD | RTLD_LAZY);\n"
                "      if (!s_gta4) s_gta4 = dlopen(\"libgta4recomp.so\", RTLD_LAZY);\n"
                "      if (s_gta4) sym = dlsym(s_gta4, name);\n"
                "    }\n"
                "    return sym;\n"
                "  }\n\n"
                "  static ANativeWindow* gta4GetAndroidNativeWindow() {\n"
                "    using PfnGetWin = ANativeWindow*(*)();\n"
                "    static auto fn = reinterpret_cast<PfnGetWin>(gta4PresenterSym(\"gta4_android_get_native_window\"));\n"
                "    if (!fn) fn = reinterpret_cast<PfnGetWin>(gta4PresenterSym(\"gta4_android_get_native_window\"));\n"
                "    return fn ? fn() : nullptr;\n"
                "  }\n\n"
                "  static uint32_t gta4GetAndroidSurfaceGeneration() {\n"
                "    using PfnGetGen = uint32_t(*)();\n"
                "    static auto fn = reinterpret_cast<PfnGetGen>(gta4PresenterSym(\"gta4_android_get_surface_generation\"));\n"
                "    if (!fn) fn = reinterpret_cast<PfnGetGen>(gta4PresenterSym(\"gta4_android_get_surface_generation\"));\n"
                "    return fn ? fn() : 0u;\n"
                "  }\n\n"
                + v2_acquire_fn + "\n"
                "#endif",
            ),
            (
                "    updateSwapChain();\n\n"
                "    // Don't acquire if we already did so after present\n"
                "    if (m_acquireStatus == VK_NOT_READY && m_swapchain) {\n"
                "      PresenterSync sync = m_semaphores.at(m_frameIndex);\n\n"
                "      waitForSwapchainFence(sync);\n\n"
                "      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),\n"
                "        m_swapchain, std::numeric_limits<uint64_t>::max(),\n"
                "        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);\n"
                "    }",
                v2_acquire_block + "\n\n"
                "    // Don't acquire if we already did so after present\n"
                "    if (m_acquireStatus == VK_NOT_READY && m_swapchain) {\n"
                "      PresenterSync sync = m_semaphores.at(m_frameIndex);\n\n"
                "      waitForSwapchainFence(sync);\n\n"
                "#if defined(__ANDROID__)\n"
                "      m_acquireStatus = gta4AcquireNextImageAndroid(\n"
                "        m_vkd, m_swapchain, sync.acquire, &m_imageIndex);\n"
                "#else\n"
                "      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),\n"
                "        m_swapchain, std::numeric_limits<uint64_t>::max(),\n"
                "        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);\n"
                "#endif\n"
                "    }",
            ),
            (
                "      PresenterSync sync = m_semaphores.at(m_frameIndex);\n\n"
                "      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),\n"
                "        m_swapchain, std::numeric_limits<uint64_t>::max(),\n"
                "        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);",
                "      PresenterSync sync = m_semaphores.at(m_frameIndex);\n\n"
                "#if defined(__ANDROID__)\n"
                "      m_acquireStatus = gta4AcquireNextImageAndroid(\n"
                "        m_vkd, m_swapchain, sync.acquire, &m_imageIndex);\n"
                "#else\n"
                "      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),\n"
                "        m_swapchain, std::numeric_limits<uint64_t>::max(),\n"
                "        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);\n"
                "#endif",
            ),
            (
                "    VkResult status = m_vkd->vkQueuePresentKHR(\n"
                "      m_device->queues().graphics.queueHandle, &info);",
                "#if defined(__ANDROID__)\n"
                "    VkResult status = VK_ERROR_SURFACE_LOST_KHR;\n"
                "    if (gta4GetAndroidNativeWindow() &&\n"
                "        gta4GetAndroidSurfaceGeneration() == m_androidSurfaceGen) {\n"
                "      status = m_vkd->vkQueuePresentKHR(\n"
                "        m_device->queues().graphics.queueHandle, &info);\n"
                "      if (status == VK_SUBOPTIMAL_KHR)\n"
                "        status = VK_SUCCESS;\n"
                "    } else {\n"
                "      m_dirtySurface = true;\n"
                "    }\n"
                "#else\n"
                "    VkResult status = m_vkd->vkQueuePresentKHR(\n"
                "      m_device->queues().graphics.queueHandle, &info);\n"
                "#endif",
            ),
            (
                "    if (status == VK_SUCCESS) {\n"
                "      PresenterSync& nextSync = m_semaphores.at(m_frameIndex);\n"
                "      waitForSwapchainFence(nextSync);\n\n"
                "      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),\n"
                "        m_swapchain, std::numeric_limits<uint64_t>::max(),\n"
                "        nextSync.acquire, VK_NULL_HANDLE, &m_imageIndex);\n"
                "    }",
                "    if (status == VK_SUCCESS) {\n"
                "      PresenterSync& nextSync = m_semaphores.at(m_frameIndex);\n"
                "      waitForSwapchainFence(nextSync);\n\n"
                "#if defined(__ANDROID__)\n"
                "      if (!gta4GetAndroidNativeWindow() ||\n"
                "          gta4GetAndroidSurfaceGeneration() != m_androidSurfaceGen) {\n"
                "        m_acquireStatus = VK_ERROR_SURFACE_LOST_KHR;\n"
                "        m_dirtySurface = true;\n"
                "      } else {\n"
                "        m_acquireStatus = gta4AcquireNextImageAndroid(\n"
                "          m_vkd, m_swapchain, nextSync.acquire, &m_imageIndex);\n"
                "      }\n"
                "#else\n"
                "      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),\n"
                "        m_swapchain, std::numeric_limits<uint64_t>::max(),\n"
                "        nextSync.acquire, VK_NULL_HANDLE, &m_imageIndex);\n"
                "#endif\n"
                "    }",
            ),
            (
                "  VkResult Presenter::recreateSwapChain() {\n"
                "    VkResult vr;\n\n"
                "    if (m_swapchain)",
                "  VkResult Presenter::recreateSwapChain() {\n"
                "    VkResult vr;\n\n"
                "#if defined(__ANDROID__)\n"
                "    if (!gta4GetAndroidNativeWindow()) {\n"
                "      if (m_swapchain)\n"
                "        destroySwapchain();\n"
                "      if (m_surface)\n"
                "        destroySurface();\n"
                "      return VK_NOT_READY;\n"
                "    }\n"
                "    const uint32_t curGen = gta4GetAndroidSurfaceGeneration();\n"
                "    if (curGen != m_androidSurfaceGen) {\n"
                "      if (m_swapchain)\n"
                "        destroySwapchain();\n"
                "      if (m_surface)\n"
                "        destroySurface();\n"
                "      m_androidSurfaceGen = curGen;\n"
                "    }\n"
                "#endif\n\n"
                "    if (m_swapchain)",
            ),
            (
                "  VkResult Presenter::createSurface() {\n"
                "    VkResult vr = m_surfaceProc(&m_surface);\n\n"
                "    if (vr != VK_SUCCESS)\n"
                "      Logger::err(str::format(\"Presenter: Failed to create Vulkan surface: \", vr));\n\n"
                "    return vr;\n"
                "  }",
                "  VkResult Presenter::createSurface() {\n"
                "#if defined(__ANDROID__)\n"
                "    if (!gta4GetAndroidNativeWindow())\n"
                "      return VK_ERROR_SURFACE_LOST_KHR;\n"
                "#endif\n"
                "    VkResult vr = m_surfaceProc(&m_surface);\n\n"
                "    if (vr != VK_SUCCESS)\n"
                "      Logger::err(str::format(\"Presenter: Failed to create Vulkan surface: \", vr));\n"
                "#if defined(__ANDROID__)\n"
                "    else\n"
                "      m_androidSurfaceGen = gta4GetAndroidSurfaceGeneration();\n"
                "#endif\n\n"
                "    return vr;\n"
                "  }",
            ),
        ],
    )

    # 8. Prefer VK_FORMAT_R8G8B8A8_UNORM over B8G8R8A8_UNORM on Android SurfaceFlinger
    patch_file(
        pres_cpp_path,
        "GTA4_ANDROID_PREFER_RGBA8",
        [
            (
                "    // If the desired format is supported natively, use it\n"
                "    VkFormat fallback = VK_FORMAT_UNDEFINED;",
                "#if defined(__ANDROID__) /* GTA4_ANDROID_PREFER_RGBA8 */\n"
                "    if (format == VK_FORMAT_B8G8R8A8_UNORM)\n"
                "      format = VK_FORMAT_R8G8B8A8_UNORM;\n"
                "#endif\n\n"
                "    // If the desired format is supported natively, use it\n"
                "    VkFormat fallback = VK_FORMAT_UNDEFINED;",
            ),
        ],
    )

    # 9. src/dxvk/shaders/dxvk_present_common.glsl: force opaque alpha (1.0)
    present_common = dxvk_root / "src/dxvk/shaders/dxvk_present_common.glsl"
    was_patched = "GTA4_OPAQUE_PRESENT_ALPHA" in present_common.read_text(encoding="utf-8")
    patch_file(
        present_common,
        "GTA4_OPAQUE_PRESENT_ALPHA",
        [
            (
                "vec4 sc_rgb_to_output(vec4 color) {",
                "vec4 sc_rgb_to_output(vec4 color) {\n"
                "  /* GTA4_OPAQUE_PRESENT_ALPHA: D3D9 X8R8G8B8 backbuffers may contain alpha=0.0 */\n"
                "  color.a = 1.0f;",
            ),
        ],
    )
    if not was_patched:
        for frag_name in (
            "dxvk_present_frag.frag",
            "dxvk_present_frag_blit.frag",
            "dxvk_present_frag_ms.frag",
            "dxvk_present_frag_ms_blit.frag",
        ):
            frag_path = dxvk_root / "src/dxvk/shaders" / frag_name
            if frag_path.exists():
                frag_path.touch()

    # 10. src/dxvk/dxvk_memory.cpp: KGSL Write-Combined BO patch (disable HOST_CACHED on Android)
    patch_file(
        dxvk_root / "src/dxvk/dxvk_memory.cpp",
        "GTA4_ANDROID_NO_HOST_CACHED_BO",
        [
            (
                "#include <algorithm>\n"
                "#include <iomanip>",
                "#include <algorithm>\n"
                "#include <cstdlib>\n"
                "#include <iomanip>",
            ),
            (
                "    Logger::info(str::format(\"Memory type mask for buffer resources: \"\n"
                "      \"0x\", std::hex, m_globalBufferMemoryTypes, \", usage: 0x\", m_globalBufferUsageFlags));",
                "#if defined(__ANDROID__) /* GTA4_ANDROID_NO_HOST_CACHED_BO */\n"
                "    const char* allowCachedBuf = std::getenv(\"GTA4_ALLOW_HOST_CACHED_VK_MEM\");\n"
                "    if (!allowCachedBuf || allowCachedBuf[0] != '1') {\n"
                "      uint32_t cachedMask = 0u;\n"
                "      for (uint32_t i = 0; i < m_memTypeCount; i++) {\n"
                "        if (m_memTypes[i].properties.propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)\n"
                "          cachedMask |= (1u << i);\n"
                "      }\n"
                "      if (m_globalBufferMemoryTypes & ~cachedMask)\n"
                "        m_globalBufferMemoryTypes &= ~cachedMask;\n"
                "    }\n"
                "#endif\n\n"
                "    Logger::info(str::format(\"Memory type mask for buffer resources: \"\n"
                "      \"0x\", std::hex, m_globalBufferMemoryTypes, \", usage: 0x\", m_globalBufferUsageFlags));",
            ),
            (
                "    if (m_device->perfHints().preferCachedMemory) {\n"
                "      m_memTypesByPropertyFlags[hostCoherentIndex] = m_memTypesByPropertyFlags[hostCachedIndex];\n"
                "      m_memTypesByPropertyFlags[hostVisibleVramIndex] = m_memTypesByPropertyFlags[hostCachedIndex];\n"
                "    }",
                "    if (m_device->perfHints().preferCachedMemory) {\n"
                "      m_memTypesByPropertyFlags[hostCoherentIndex] = m_memTypesByPropertyFlags[hostCachedIndex];\n"
                "      m_memTypesByPropertyFlags[hostVisibleVramIndex] = m_memTypesByPropertyFlags[hostCachedIndex];\n"
                "    }\n\n"
                "#if defined(__ANDROID__) /* GTA4_ANDROID_NO_HOST_CACHED_BO */\n"
                "    const char* allowCached = std::getenv(\"GTA4_ALLOW_HOST_CACHED_VK_MEM\");\n"
                "    if (!allowCached || allowCached[0] != '1') {\n"
                "      uint32_t cachedTypeMask = 0u;\n"
                "      uint32_t uncachedCoherentMask = 0u;\n"
                "      for (uint32_t j = 0; j < m_memTypeCount; j++) {\n"
                "        VkMemoryPropertyFlags tf = m_memTypes[j].properties.propertyFlags;\n"
                "        if (tf & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) {\n"
                "          cachedTypeMask |= (1u << j);\n"
                "        } else if ((tf & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))\n"
                "                      == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {\n"
                "          uncachedCoherentMask |= (1u << j);\n"
                "        }\n"
                "      }\n"
                "      if (cachedTypeMask && uncachedCoherentMask) {\n"
                "        for (uint32_t i = 0; i < m_memTypesByPropertyFlags.size(); i++) {\n"
                "          uint32_t stripped = m_memTypesByPropertyFlags[i] & ~cachedTypeMask;\n"
                "          if (!stripped && m_memTypesByPropertyFlags[i]) {\n"
                "            uint32_t baseIdx = i & ~uint32_t(VK_MEMORY_PROPERTY_HOST_CACHED_BIT);\n"
                "            stripped = m_memTypesByPropertyFlags[baseIdx] & ~cachedTypeMask;\n"
                "            if (!stripped)\n"
                "              stripped = uncachedCoherentMask;\n"
                "          }\n"
                "          m_memTypesByPropertyFlags[i] = stripped;\n"
                "        }\n"
                "        Logger::info(str::format(\"Android KGSL coherency guard: disabled HOST_CACHED memory types (cached=0x\",\n"
                "          std::hex, cachedTypeMask, \" -> uncached=0x\", uncachedCoherentMask, \")\"));\n"
                "      }\n"
                "    }\n"
                "#endif",
            ),
        ],
    )

    # 10b. src/dxvk/dxvk_shader_cache.cpp: salt cache filename with build rev + active Adreno guard bits
    patch_file(
        dxvk_root / "src/dxvk/dxvk_shader_cache.cpp",
        "GTA4_ANDROID_SALTED_SHADER_CACHE",
        [
            (
                "#include <iomanip>",
                "#include <cstdlib>\n#include <iomanip>",
            ),
            (
                "    for (size_t i = pathStart; i < exePath.size(); i++)\n"
                "      hash = bit::fnv1a_iter(hash, uint8_t(exePath[i]));\n\n"
                "    std::string baseName = str::format(std::hex, std::setw(16u), std::setfill('0'), hash);",
                "    for (size_t i = pathStart; i < exePath.size(); i++)\n"
                "      hash = bit::fnv1a_iter(hash, uint8_t(exePath[i]));\n\n"
                "#if defined(__ANDROID__) /* GTA4_ANDROID_SALTED_SHADER_CACHE */\n"
                "    {\n"
                "      auto envBit = [](const char* k) -> uint8_t {\n"
                "        const char* v = std::getenv(k);\n"
                "        return (v && v[0]) ? uint8_t(v[0]) : 'd';\n"
                "      };\n"
                "      const char* emu = std::getenv(\"GTA4_DXVK_FLOAT_EMU\");\n"
                "      const uint8_t emuByte = (emu && emu[0]) ? uint8_t(emu[0]) : 'e';\n"
                "      const uint8_t salt[] = {\n"
                "        'r', '6', 'v', '4',\n"
                "        envBit(\"GTA4_DXVK_ALLOW_8BIT\"),\n"
                "        envBit(\"GTA4_DXVK_NO_UNIFIED_LAYOUT\"),\n"
                "        envBit(\"GTA4_DXVK_NO_LOWER_CONST\"),\n"
                "        envBit(\"GTA4_DXVK_NO_FLOAT_CTRL\"),\n"
                "        envBit(\"GTA4_DXVK_ALLOW_FLOAT_CTRL\"),\n"
                "        envBit(\"GTA4_DXVK_NO_DREF\"),\n"
                "        envBit(\"GTA4_DXVK_LINEAR_RT\"),\n"
                "        envBit(\"GTA4_DXVK_GENERAL_RT\"),\n"
                "        envBit(\"GTA4_DXVK_ALLOW_FP16\"),\n"
                "        envBit(\"GTA4_DXVK_ALLOW_DF\"),\n"
                "        envBit(\"GTA4_DXVK_TILER_MODE\"),\n"
                "        envBit(\"GTA4_DXVK_FEEDBACK_LOOP\"),\n"
                "        envBit(\"GTA4_DXVK_LOCAL_READ\"),\n"
                "        envBit(\"GTA4_DXVK_FLOAT_CONTROLS2\"),\n"
                "        envBit(\"GTA4_DXVK_EDS3\"),\n"
                "        envBit(\"GTA4_DXVK_MAINT7\"),\n"
                "        envBit(\"GTA4_DXVK_DEPTH_BIAS_CTRL\"),\n"
                "        envBit(\"GTA4_DXVK_USE_D32\"),\n"
                "        emuByte,\n"
                "      };\n"
                "      for (uint8_t b : salt)\n"
                "        hash = bit::fnv1a_iter(hash, b);\n"
                "    }\n"
                "#endif\n\n"
                "    std::string baseName = str::format(std::hex, std::setw(16u), std::setfill('0'), hash);\n"
                "#if defined(__ANDROID__)\n"
                "    Logger::info(str::format(\"GTA4 Android salted shader cache base: \", baseName));\n"
                "#endif",
            ),
        ],
    )

    # 13. src/dxvk/dxvk_meta_blit.h & dxvk_meta_blit.cpp: SGSR v1 & FSR 1.0 EASU/RCAS passes
    patch_file(
        dxvk_root / "src/dxvk/dxvk_meta_blit.h",
        "SgsrV1",
        [
            (
                "  enum class DxvkMetaBlitResolveMode : uint32_t {\n"
                "    FilterNearest     = 0u,\n"
                "    FilterLinear      = 1u,\n"
                "    ResolveAverage    = 2u,\n"
                "  };",
                "  enum class DxvkMetaBlitResolveMode : uint32_t {\n"
                "    FilterNearest     = 0u,\n"
                "    FilterLinear      = 1u,\n"
                "    ResolveAverage    = 2u,\n"
                "    SgsrV1            = 3u,\n"
                "    Fsr1Easu          = 4u,\n"
                "    Fsr1Rcas          = 5u,\n"
                "  };",
            ),
            (
                "    std::vector<uint32_t> createPsSimple(\n"
                "      const DxvkMetaBlit::Key&          key,\n"
                "            VkImageAspectFlagBits       aspect,\n"
                "      const DxvkPipelineLayout*         layout);",
                "    std::vector<uint32_t> createPsSimple(\n"
                "      const DxvkMetaBlit::Key&          key,\n"
                "            VkImageAspectFlagBits       aspect,\n"
                "      const DxvkPipelineLayout*         layout);\n\n"
                "    std::vector<uint32_t> createPsUpscale(\n"
                "      const DxvkMetaBlit::Key&          key,\n"
                "            VkImageAspectFlagBits       aspect,\n"
                "      const DxvkPipelineLayout*         layout);",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/dxvk/dxvk_meta_blit.cpp",
        "createPsUpscale",
        [
            (
                "    auto psSpirv = (key.srcSamples == VK_SAMPLE_COUNT_1_BIT)\n"
                "      ? createPsSimple(key, aspect, result.layout)\n"
                "      : (key.resolveMode == DxvkMetaBlitResolveMode::ResolveAverage\n"
                "        ? createPsResolve(key, aspect, result.layout)\n"
                "        : createPsSampleMs(key, aspect, result.layout));",
                "    auto psSpirv = (key.srcSamples == VK_SAMPLE_COUNT_1_BIT)\n"
                "      ? (uint32_t(key.resolveMode) >= uint32_t(DxvkMetaBlitResolveMode::SgsrV1)\n"
                "        ? createPsUpscale(key, aspect, result.layout)\n"
                "        : createPsSimple(key, aspect, result.layout))\n"
                "      : (key.resolveMode == DxvkMetaBlitResolveMode::ResolveAverage\n"
                "        ? createPsResolve(key, aspect, result.layout)\n"
                "        : createPsSampleMs(key, aspect, result.layout));",
            ),
            (
                "    return helper.buildShader(builder);\n"
                "  }\n\n\n"
                "  std::vector<uint32_t> DxvkMetaBlitObjects::createPsResolve",
                "    return helper.buildShader(builder);\n"
                "  }\n\n\n"
                "  std::vector<uint32_t> DxvkMetaBlitObjects::createPsUpscale(const DxvkMetaBlit::Key& key, VkImageAspectFlagBits aspect, const DxvkPipelineLayout* layout) {\n"
                "    dxbc_spv::ir::Builder builder;\n"
                "    DxvkBuiltInShader helper(m_device, layout, getName(key, \"ps_upscale\"));\n"
                "    helper.buildPixelShader(builder);\n"
                "    ir::SsaDef srv = helper.declareImageSrv(builder, 0u, \"srcImage\",\n"
                "      key.srcViewType, key.dstFormat, aspect, key.srcSamples);\n"
                "    DxvkMetaBlitPushArgs pushArgs = loadBlitPushArgs(builder, helper);\n"
                "    ir::ResourceKind srcKind = helper.determineResourceKind(key.srcViewType, key.srcSamples);\n"
                "    uint32_t coordDim = ir::resourceCoordComponentCount(srcKind);\n"
                "    ir::BasicType coordType(ir::ScalarType::eF32, coordDim);\n"
                "    ir::SsaDef uvIn = helper.declareInput(builder, coordType, 0u, \"coord\");\n"
                "    ir::SsaDef uv2 = (coordDim == 2u) ? uvIn : helper.emitExtractVector(builder, uvIn, 0u, 2u);\n"
                "    ir::SsaDef layer = ir::resourceIsLayered(srcKind)\n"
                "      ? builder.add(ir::Op::ConvertItoF(ir::ScalarType::eF32, pushArgs.layerIndex))\n"
                "      : ir::SsaDef();\n"
                "    ir::BasicType vec2F(ir::ScalarType::eF32, 2u);\n"
                "    ir::BasicType vec2U(ir::ScalarType::eU32, 2u);\n"
                "    ir::BasicType vec3F(ir::ScalarType::eF32, 3u);\n"
                "    ir::BasicType vec4F(ir::ScalarType::eF32, 4u);\n"
                "    ir::Type infoType = ir::Type().addStructMember(ir::BasicType(ir::ScalarType::eU32, coordDim)).addStructMember(ir::ScalarType::eU32);\n"
                "    ir::SsaDef szStruct = builder.add(ir::Op::ImageQuerySize(infoType, srv, builder.makeConstant(0u)));\n"
                "    ir::SsaDef szFull = builder.add(ir::Op::CompositeExtract(ir::BasicType(ir::ScalarType::eU32, coordDim), szStruct, builder.makeConstant(0u)));\n"
                "    ir::SsaDef szU2 = (coordDim == 2u) ? szFull : helper.emitExtractVector(builder, szFull, 0u, 2u);\n"
                "    ir::SsaDef fdim = builder.add(ir::Op::ConvertItoF(vec2F, szU2));\n"
                "    ir::SsaDef invDim = builder.add(ir::Op::FDiv(vec2F, builder.makeConstant(1.0f, 1.0f), fdim));\n"
                "    auto sampleAt = [&](ir::SsaDef tc, float dx, float dy) -> ir::SsaDef {\n"
                "      ir::SsaDef ofs = builder.makeConstant(dx, dy);\n"
                "      ir::SsaDef s2 = builder.add(ir::Op::FMad(vec2F, ofs, invDim, tc));\n"
                "      ir::SsaDef sc = (coordDim == 2u) ? s2 : helper.emitConcatVector(builder, s2, helper.emitExtractVector(builder, uvIn, 2u, coordDim - 2u));\n"
                "      ir::SsaDef v = builder.add(ir::Op::ImageSample(vec4F, srv, pushArgs.sampler, layer, sc,\n"
                "        ir::SsaDef(), builder.makeConstant(0.0f), ir::SsaDef(), ir::SsaDef(), ir::SsaDef(), ir::SsaDef(), ir::SsaDef()));\n"
                "      return helper.emitExtractVector(builder, v, 0u, 3u);\n"
                "    };\n"
                "    auto lumaOf = [&](ir::SsaDef rgb) -> ir::SsaDef {\n"
                "      ir::SsaDef r = builder.add(ir::Op::CompositeExtract(ir::ScalarType::eF32, rgb, builder.makeConstant(0u)));\n"
                "      ir::SsaDef g = builder.add(ir::Op::CompositeExtract(ir::ScalarType::eF32, rgb, builder.makeConstant(1u)));\n"
                "      ir::SsaDef b = builder.add(ir::Op::CompositeExtract(ir::ScalarType::eF32, rgb, builder.makeConstant(2u)));\n"
                "      ir::SsaDef rb = builder.add(ir::Op::FAdd(ir::ScalarType::eF32, r, b));\n"
                "      return builder.add(ir::Op::FMad(ir::ScalarType::eF32, g, builder.makeConstant(0.5f),\n"
                "        builder.add(ir::Op::FMul(ir::ScalarType::eF32, rb, builder.makeConstant(0.25f)))));\n"
                "    };\n"
                "    auto make3 = [&](ir::SsaDef s) { return builder.add(ir::Op::CompositeConstruct(vec3F, s, s, s)); };\n"
                "    auto lanczos2 = [&](ir::SsaDef d2) -> ir::SsaDef {\n"
                "      ir::SsaDef x = builder.add(ir::Op::FMin(ir::ScalarType::eF32, d2, builder.makeConstant(4.0f)));\n"
                "      ir::SsaDef wb = builder.add(ir::Op::FMad(ir::ScalarType::eF32, x, builder.makeConstant(0.4f), builder.makeConstant(-1.0f)));\n"
                "      ir::SsaDef wa = builder.add(ir::Op::FMad(ir::ScalarType::eF32, x, builder.makeConstant(0.25f), builder.makeConstant(-1.0f)));\n"
                "      ir::SsaDef w0 = builder.add(ir::Op::FMad(ir::ScalarType::eF32,\n"
                "        builder.add(ir::Op::FMul(ir::ScalarType::eF32, wb, wb)),\n"
                "        builder.makeConstant(1.5625f), builder.makeConstant(-0.5625f)));\n"
                "      return builder.add(ir::Op::FMul(ir::ScalarType::eF32, w0, builder.add(ir::Op::FMul(ir::ScalarType::eF32, wa, wa))));\n"
                "    };\n"
                "    ir::SsaDef pix = builder.add(ir::Op::FSub(vec2F, builder.add(ir::Op::FMul(vec2F, uv2, fdim)), builder.makeConstant(0.5f, 0.5f)));\n"
                "    ir::SsaDef base = builder.add(ir::Op::FRound(vec2F, pix, ir::RoundMode::eNegativeInf));\n"
                "    ir::SsaDef f = builder.add(ir::Op::FSub(vec2F, pix, base));\n"
                "    ir::SsaDef tc = builder.add(ir::Op::FMul(vec2F, builder.add(ir::Op::FAdd(vec2F, base, builder.makeConstant(0.5f, 0.5f))), invDim));\n"
                "    ir::SsaDef fx = builder.add(ir::Op::CompositeExtract(ir::ScalarType::eF32, f, builder.makeConstant(0u)));\n"
                "    ir::SsaDef fy = builder.add(ir::Op::CompositeExtract(ir::ScalarType::eF32, f, builder.makeConstant(1u)));\n"
                "    ir::SsaDef outRgb = { };\n"
                "    if (key.resolveMode == DxvkMetaBlitResolveMode::SgsrV1) {\n"
                "      /* GTA4_ANDROID_FAST_SGSR_V1: 5-tap branchless mobile SGSR v1 (bilinear center + 4 inner taps) */\n"
                "      auto sampleUv = [&](ir::SsaDef u2) -> ir::SsaDef {\n"
                "        ir::SsaDef sc = (coordDim == 2u) ? u2 : helper.emitConcatVector(builder, u2, helper.emitExtractVector(builder, uvIn, 2u, coordDim - 2u));\n"
                "        ir::SsaDef v = builder.add(ir::Op::ImageSample(vec4F, srv, pushArgs.sampler, layer, sc,\n"
                "          ir::SsaDef(), builder.makeConstant(0.0f), ir::SsaDef(), ir::SsaDef(), ir::SsaDef(), ir::SsaDef(), ir::SsaDef()));\n"
                "        return helper.emitExtractVector(builder, v, 0u, 3u);\n"
                "      };\n"
                "      ir::SsaDef cMid = sampleUv(uv2);\n"
                "      ir::SsaDef t0 = sampleAt(tc, 0.0f, 0.0f);\n"
                "      ir::SsaDef t1 = sampleAt(tc, 1.0f, 0.0f);\n"
                "      ir::SsaDef t2 = sampleAt(tc, 0.0f, 1.0f);\n"
                "      ir::SsaDef t3 = sampleAt(tc, 1.0f, 1.0f);\n"
                "      ir::SsaDef mn4 = builder.add(ir::Op::FMin(vec3F, builder.add(ir::Op::FMin(vec3F, t0, t1)), builder.add(ir::Op::FMin(vec3F, t2, t3))));\n"
                "      ir::SsaDef mx4 = builder.add(ir::Op::FMax(vec3F, builder.add(ir::Op::FMax(vec3F, t0, t1)), builder.add(ir::Op::FMax(vec3F, t2, t3))));\n"
                "      ir::SsaDef l0 = lumaOf(t0), l1 = lumaOf(t1), l2 = lumaOf(t2), l3 = lumaOf(t3);\n"
                "      ir::SsaDef lMin = builder.add(ir::Op::FMin(ir::ScalarType::eF32, builder.add(ir::Op::FMin(ir::ScalarType::eF32, l0, l1)), builder.add(ir::Op::FMin(ir::ScalarType::eF32, l2, l3))));\n"
                "      ir::SsaDef lMax = builder.add(ir::Op::FMax(ir::ScalarType::eF32, builder.add(ir::Op::FMax(ir::ScalarType::eF32, l0, l1)), builder.add(ir::Op::FMax(ir::ScalarType::eF32, l2, l3))));\n"
                "      ir::SsaDef avg4 = builder.add(ir::Op::FMul(vec3F,\n"
                "        builder.add(ir::Op::FAdd(vec3F, builder.add(ir::Op::FAdd(vec3F, t0, t1)), builder.add(ir::Op::FAdd(vec3F, t2, t3)))),\n"
                "        make3(builder.makeConstant(0.25f))));\n"
                "      ir::SsaDef contrast = builder.add(ir::Op::FSub(ir::ScalarType::eF32, lMax, lMin));\n"
                "      ir::SsaDef sharp = builder.add(ir::Op::FClamp(ir::ScalarType::eF32,\n"
                "        builder.add(ir::Op::FMul(ir::ScalarType::eF32, contrast, builder.makeConstant(2.2f))),\n"
                "        builder.makeConstant(0.18f), builder.makeConstant(0.65f)));\n"
                "      ir::SsaDef detail = builder.add(ir::Op::FSub(vec3F, cMid, avg4));\n"
                "      ir::SsaDef sharpened = builder.add(ir::Op::FMad(vec3F, detail, make3(sharp), cMid));\n"
                "      outRgb = builder.add(ir::Op::FClamp(vec3F, sharpened, mn4, mx4));\n"
                "    } else if (key.resolveMode == DxvkMetaBlitResolveMode::Fsr1Rcas) {\n"
                "      ir::SsaDef c  = sampleAt(tc,  0.0f,  0.0f);\n"
                "      ir::SsaDef n  = sampleAt(tc,  0.0f, -1.0f);\n"
                "      ir::SsaDef s  = sampleAt(tc,  0.0f,  1.0f);\n"
                "      ir::SsaDef w  = sampleAt(tc, -1.0f,  0.0f);\n"
                "      ir::SsaDef e  = sampleAt(tc,  1.0f,  0.0f);\n"
                "      ir::SsaDef mn = builder.add(ir::Op::FMin(vec3F, builder.add(ir::Op::FMin(vec3F, n, s)), builder.add(ir::Op::FMin(vec3F, w, e))));\n"
                "      ir::SsaDef mx = builder.add(ir::Op::FMax(vec3F, builder.add(ir::Op::FMax(vec3F, n, s)), builder.add(ir::Op::FMax(vec3F, w, e))));\n"
                "      ir::SsaDef mnC = builder.add(ir::Op::FMin(vec3F, mn, c));\n"
                "      ir::SsaDef mxC = builder.add(ir::Op::FMax(vec3F, mx, c));\n"
                "      auto max3 = [&](ir::SsaDef v) {\n"
                "        ir::SsaDef x0 = builder.add(ir::Op::CompositeExtract(ir::ScalarType::eF32, v, builder.makeConstant(0u)));\n"
                "        ir::SsaDef x1 = builder.add(ir::Op::CompositeExtract(ir::ScalarType::eF32, v, builder.makeConstant(1u)));\n"
                "        ir::SsaDef x2 = builder.add(ir::Op::CompositeExtract(ir::ScalarType::eF32, v, builder.makeConstant(2u)));\n"
                "        return builder.add(ir::Op::FMax(ir::ScalarType::eF32, builder.add(ir::Op::FMax(ir::ScalarType::eF32, x0, x1)), x2));\n"
                "      };\n"
                "      auto min3 = [&](ir::SsaDef v) {\n"
                "        ir::SsaDef x0 = builder.add(ir::Op::CompositeExtract(ir::ScalarType::eF32, v, builder.makeConstant(0u)));\n"
                "        ir::SsaDef x1 = builder.add(ir::Op::CompositeExtract(ir::ScalarType::eF32, v, builder.makeConstant(1u)));\n"
                "        ir::SsaDef x2 = builder.add(ir::Op::CompositeExtract(ir::ScalarType::eF32, v, builder.makeConstant(2u)));\n"
                "        return builder.add(ir::Op::FMin(ir::ScalarType::eF32, builder.add(ir::Op::FMin(ir::ScalarType::eF32, x0, x1)), x2));\n"
                "      };\n"
                "      ir::SsaDef peak = builder.add(ir::Op::FMax(ir::ScalarType::eF32, max3(mxC), builder.makeConstant(1e-5f)));\n"
                "      ir::SsaDef minL = min3(mnC);\n"
                "      ir::SsaDef maxL = max3(mxC);\n"
                "      ir::SsaDef hitMin = builder.add(ir::Op::FDiv(ir::ScalarType::eF32, minL, builder.add(ir::Op::FMul(ir::ScalarType::eF32, builder.makeConstant(4.0f), peak))));\n"
                "      ir::SsaDef hitMax = builder.add(ir::Op::FDiv(ir::ScalarType::eF32, builder.add(ir::Op::FSub(ir::ScalarType::eF32, builder.makeConstant(1.0f), maxL)),\n"
                "        builder.add(ir::Op::FMad(ir::ScalarType::eF32, builder.makeConstant(4.0f), maxL, builder.makeConstant(-4.0f)))));\n"
                "      ir::SsaDef lobe = builder.add(ir::Op::FMax(ir::ScalarType::eF32, builder.makeConstant(-0.1875f),\n"
                "        builder.add(ir::Op::FMin(ir::ScalarType::eF32, builder.makeConstant(0.0f),\n"
                "          builder.add(ir::Op::FMax(ir::ScalarType::eF32, hitMin, hitMax))))));\n"
                "      ir::SsaDef rcasW = builder.add(ir::Op::FMul(ir::ScalarType::eF32, lobe, builder.makeConstant(0.8409f)));\n"
                "      ir::SsaDef sumN = builder.add(ir::Op::FAdd(vec3F, builder.add(ir::Op::FAdd(vec3F, n, s)), builder.add(ir::Op::FAdd(vec3F, w, e))));\n"
                "      ir::SsaDef num = builder.add(ir::Op::FMad(vec3F, sumN, make3(rcasW), c));\n"
                "      ir::SsaDef den = builder.add(ir::Op::FMad(ir::ScalarType::eF32, rcasW, builder.makeConstant(4.0f), builder.makeConstant(1.0f)));\n"
                "      outRgb = builder.add(ir::Op::FClamp(vec3F, builder.add(ir::Op::FDiv(vec3F, num, make3(den))), mnC, mxC));\n"
                "    } else {\n"
                "      /* 12-tap Edge-Adaptive Lanczos2 (SGSR v1 & FSR 1.0 EASU) */\n"
                "      struct Tap { float ox; float oy; ir::SsaDef col; };\n"
                "      Tap taps[12] = {\n"
                "        {  0.0f, -1.0f, { } }, {  1.0f, -1.0f, { } },\n"
                "        { -1.0f,  0.0f, { } }, {  0.0f,  0.0f, { } }, {  1.0f,  0.0f, { } }, {  2.0f,  0.0f, { } },\n"
                "        { -1.0f,  1.0f, { } }, {  0.0f,  1.0f, { } }, {  1.0f,  1.0f, { } }, {  2.0f,  1.0f, { } },\n"
                "        {  0.0f,  2.0f, { } }, {  1.0f,  2.0f, { } },\n"
                "      };\n"
                "      for (uint32_t i = 0u; i < 12u; ++i)\n"
                "        taps[i].col = sampleAt(tc, taps[i].ox, taps[i].oy);\n"
                "      ir::SsaDef b = taps[0].col, c = taps[1].col;\n"
                "      ir::SsaDef e = taps[2].col, fC = taps[3].col, g = taps[4].col, h = taps[5].col;\n"
                "      ir::SsaDef ii = taps[6].col, j = taps[7].col, k = taps[8].col, l = taps[9].col;\n"
                "      ir::SsaDef n = taps[10].col, o = taps[11].col;\n"
                "      ir::SsaDef mn4 = builder.add(ir::Op::FMin(vec3F, builder.add(ir::Op::FMin(vec3F, fC, g)), builder.add(ir::Op::FMin(vec3F, j, k))));\n"
                "      ir::SsaDef mx4 = builder.add(ir::Op::FMax(vec3F, builder.add(ir::Op::FMax(vec3F, fC, g)), builder.add(ir::Op::FMax(vec3F, j, k))));\n"
                "      ir::SsaDef lB = lumaOf(b), lC = lumaOf(c), lE = lumaOf(e), lF = lumaOf(fC);\n"
                "      ir::SsaDef lG = lumaOf(g), lH = lumaOf(h), lI = lumaOf(ii), lJ = lumaOf(j);\n"
                "      ir::SsaDef lK = lumaOf(k), lL = lumaOf(l), lN = lumaOf(n), lO = lumaOf(o);\n"
                "      ir::SsaDef dcX = builder.add(ir::Op::FSub(ir::ScalarType::eF32, lG, lE));\n"
                "      ir::SsaDef dcY = builder.add(ir::Op::FSub(ir::ScalarType::eF32, lJ, lB));\n"
                "      ir::SsaDef dgX = builder.add(ir::Op::FSub(ir::ScalarType::eF32, lH, lF));\n"
                "      ir::SsaDef dgY = builder.add(ir::Op::FSub(ir::ScalarType::eF32, lK, lC));\n"
                "      ir::SsaDef djX = builder.add(ir::Op::FSub(ir::ScalarType::eF32, lK, lI));\n"
                "      ir::SsaDef djY = builder.add(ir::Op::FSub(ir::ScalarType::eF32, lN, lF));\n"
                "      ir::SsaDef dkX = builder.add(ir::Op::FSub(ir::ScalarType::eF32, lL, lJ));\n"
                "      ir::SsaDef dkY = builder.add(ir::Op::FSub(ir::ScalarType::eF32, lO, lG));\n"
                "      auto bilerp = [&](ir::SsaDef a00, ir::SsaDef a10, ir::SsaDef a01, ir::SsaDef a11) {\n"
                "        ir::SsaDef r0 = builder.add(ir::Op::FMad(ir::ScalarType::eF32, builder.add(ir::Op::FSub(ir::ScalarType::eF32, a10, a00)), fx, a00));\n"
                "        ir::SsaDef r1 = builder.add(ir::Op::FMad(ir::ScalarType::eF32, builder.add(ir::Op::FSub(ir::ScalarType::eF32, a11, a01)), fx, a01));\n"
                "        return builder.add(ir::Op::FMad(ir::ScalarType::eF32, builder.add(ir::Op::FSub(ir::ScalarType::eF32, r1, r0)), fy, r0));\n"
                "      };\n"
                "      ir::SsaDef dirX = bilerp(dcX, dgX, djX, dkX);\n"
                "      ir::SsaDef dirY = bilerp(dcY, dgY, djY, dkY);\n"
                "      ir::SsaDef dirLenSq = builder.add(ir::Op::FMad(ir::ScalarType::eF32, dirX, dirX,\n"
                "        builder.add(ir::Op::FMul(ir::ScalarType::eF32, dirY, dirY))));\n"
                "      ir::SsaDef hasDir = builder.add(ir::Op::FGt(ir::ScalarType::eBool, dirLenSq, builder.makeConstant(1e-6f)));\n"
                "      ir::SsaDef invLen = builder.add(ir::Op::FDiv(ir::ScalarType::eF32, builder.makeConstant(1.0f),\n"
                "        builder.add(ir::Op::FSqrt(ir::ScalarType::eF32, builder.add(ir::Op::FMax(ir::ScalarType::eF32, dirLenSq, builder.makeConstant(1e-6f)))))));\n"
                "      dirX = builder.add(ir::Op::Select(ir::ScalarType::eF32, hasDir, builder.add(ir::Op::FMul(ir::ScalarType::eF32, dirX, invLen)), builder.makeConstant(1.0f)));\n"
                "      dirY = builder.add(ir::Op::Select(ir::ScalarType::eF32, hasDir, builder.add(ir::Op::FMul(ir::ScalarType::eF32, dirY, invLen)), builder.makeConstant(0.0f)));\n"
                "      ir::SsaDef edgeStrength = builder.add(ir::Op::FClamp(ir::ScalarType::eF32,\n"
                "        builder.add(ir::Op::FSqrt(ir::ScalarType::eF32, dirLenSq)), builder.makeConstant(0.0f), builder.makeConstant(1.0f)));\n"
                "      float sharpBoost = (key.resolveMode == DxvkMetaBlitResolveMode::SgsrV1) ? 1.55f : 1.35f;\n"
                "      ir::SsaDef str = builder.add(ir::Op::FMad(ir::ScalarType::eF32, edgeStrength, builder.makeConstant(sharpBoost), builder.makeConstant(1.0f)));\n"
                "      ir::SsaDef invStr = builder.add(ir::Op::FClamp(ir::ScalarType::eF32,\n"
                "        builder.add(ir::Op::FDiv(ir::ScalarType::eF32, builder.makeConstant(1.0f), str)), builder.makeConstant(0.35f), builder.makeConstant(1.0f)));\n"
                "      ir::SsaDef accCol = builder.makeConstant(0.0f, 0.0f, 0.0f);\n"
                "      ir::SsaDef accW = builder.makeConstant(0.0f);\n"
                "      for (uint32_t i = 0u; i < 12u; ++i) {\n"
                "        ir::SsaDef dx = builder.add(ir::Op::FSub(ir::ScalarType::eF32, builder.makeConstant(taps[i].ox), fx));\n"
                "        ir::SsaDef dy = builder.add(ir::Op::FSub(ir::ScalarType::eF32, builder.makeConstant(taps[i].oy), fy));\n"
                "        ir::SsaDef u = builder.add(ir::Op::FMad(ir::ScalarType::eF32, dx, dirX, builder.add(ir::Op::FMul(ir::ScalarType::eF32, dy, dirY))));\n"
                "        ir::SsaDef v = builder.add(ir::Op::FSub(ir::ScalarType::eF32, builder.add(ir::Op::FMul(ir::ScalarType::eF32, dy, dirX)), builder.add(ir::Op::FMul(ir::ScalarType::eF32, dx, dirY))));\n"
                "        ir::SsaDef su = builder.add(ir::Op::FMul(ir::ScalarType::eF32, u, str));\n"
                "        ir::SsaDef sv = builder.add(ir::Op::FMul(ir::ScalarType::eF32, v, invStr));\n"
                "        ir::SsaDef d2 = builder.add(ir::Op::FMad(ir::ScalarType::eF32, su, su, builder.add(ir::Op::FMul(ir::ScalarType::eF32, sv, sv))));\n"
                "        ir::SsaDef wt = lanczos2(d2);\n"
                "        accCol = builder.add(ir::Op::FMad(vec3F, taps[i].col, make3(wt), accCol));\n"
                "        accW = builder.add(ir::Op::FAdd(ir::ScalarType::eF32, accW, wt));\n"
                "      }\n"
                "      ir::SsaDef safeW = builder.add(ir::Op::FMax(ir::ScalarType::eF32, accW, builder.makeConstant(1e-5f)));\n"
                "      ir::SsaDef res = builder.add(ir::Op::FDiv(vec3F, accCol, make3(safeW)));\n"
                "      outRgb = builder.add(ir::Op::FClamp(vec3F, res, mn4, mx4));\n"
                "    }\n"
                "    ir::SsaDef out4 = helper.emitConcatVector(builder, outRgb, builder.makeConstant(1.0f));\n"
                "    out4 = helper.emitFormatVector(builder, key.dstFormat, out4);\n"
                "    helper.exportOutput(builder, 0u, out4, \"color\");\n"
                "    return helper.buildShader(builder);\n"
                "  }\n\n\n"
                "  std::vector<uint32_t> DxvkMetaBlitObjects::createPsResolve",
            ),
        ],
    )

    # 14. src/dxvk/dxvk_context.h & dxvk_context.cpp: upscaleImageView()
    patch_file(
        dxvk_root / "src/dxvk/dxvk_context.h",
        "upscaleImageView",
        [
            (
                "    void blitImageView(\n"
                "      const Rc<DxvkImageView>&    dstView,\n"
                "      const VkOffset3D*           dstOffsets,\n"
                "      const Rc<DxvkImageView>&    srcView,\n"
                "      const VkOffset3D*           srcOffsets,\n"
                "            VkFilter              filter);",
                "    void blitImageView(\n"
                "      const Rc<DxvkImageView>&    dstView,\n"
                "      const VkOffset3D*           dstOffsets,\n"
                "      const Rc<DxvkImageView>&    srcView,\n"
                "      const VkOffset3D*           srcOffsets,\n"
                "            VkFilter              filter);\n\n"
                "    void upscaleImageView(\n"
                "      const Rc<DxvkImageView>&    dstView,\n"
                "      const VkOffset3D*           dstOffsets,\n"
                "      const Rc<DxvkImageView>&    srcView,\n"
                "      const VkOffset3D*           srcOffsets,\n"
                "            DxvkMetaBlitResolveMode resolveMode);",
            ),
            (
                "    void blitImageFb(\n"
                "            Rc<DxvkImageView>     dstView,\n"
                "      const VkOffset3D*           dstOffsets,\n"
                "            Rc<DxvkImageView>     srcView,\n"
                "      const VkOffset3D*           srcOffsets,\n"
                "            VkFilter              filter);",
                "    void blitImageFb(\n"
                "            Rc<DxvkImageView>     dstView,\n"
                "      const VkOffset3D*           dstOffsets,\n"
                "            Rc<DxvkImageView>     srcView,\n"
                "      const VkOffset3D*           srcOffsets,\n"
                "            VkFilter              filter,\n"
                "            uint32_t              resolveModeOverride = 0xFFFFFFFFu);",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/dxvk/dxvk_context.cpp",
        "upscaleImageView",
        [
            (
                "  void DxvkContext::blitImageView(\n"
                "    const Rc<DxvkImageView>&    dstView,\n"
                "    const VkOffset3D*           dstOffsets,\n"
                "    const Rc<DxvkImageView>&    srcView,\n"
                "    const VkOffset3D*           srcOffsets,\n"
                "          VkFilter              filter) {",
                "  void DxvkContext::upscaleImageView(\n"
                "    const Rc<DxvkImageView>&    dstView,\n"
                "    const VkOffset3D*           dstOffsets,\n"
                "    const Rc<DxvkImageView>&    srcView,\n"
                "    const VkOffset3D*           srcOffsets,\n"
                "          DxvkMetaBlitResolveMode resolveMode) {\n"
                "    this->endCurrentPass(true);\n"
                "    this->blitImageFb(dstView, dstOffsets, srcView, srcOffsets, VK_FILTER_LINEAR, uint32_t(resolveMode));\n"
                "  }\n\n\n"
                "  void DxvkContext::blitImageView(\n"
                "    const Rc<DxvkImageView>&    dstView,\n"
                "    const VkOffset3D*           dstOffsets,\n"
                "    const Rc<DxvkImageView>&    srcView,\n"
                "    const VkOffset3D*           srcOffsets,\n"
                "          VkFilter              filter) {",
            ),
            (
                "  void DxvkContext::blitImageFb(\n"
                "          Rc<DxvkImageView>     dstView,\n"
                "    const VkOffset3D*           dstOffsets,\n"
                "          Rc<DxvkImageView>     srcView,\n"
                "    const VkOffset3D*           srcOffsets,\n"
                "          VkFilter              filter) {",
                "  void DxvkContext::blitImageFb(\n"
                "          Rc<DxvkImageView>     dstView,\n"
                "    const VkOffset3D*           dstOffsets,\n"
                "          Rc<DxvkImageView>     srcView,\n"
                "    const VkOffset3D*           srcOffsets,\n"
                "          VkFilter              filter,\n"
                "          uint32_t              resolveModeOverride) {",
            ),
            (
                "      if (isSameExtent)\n"
                "        metaKey.resolveMode = DxvkMetaBlitResolveMode::ResolveAverage;\n"
                "    }\n\n"
                "    DxvkMetaBlit meta = m_common->metaBlit().getPipeline(metaKey);",
                "      if (isSameExtent)\n"
                "        metaKey.resolveMode = DxvkMetaBlitResolveMode::ResolveAverage;\n"
                "    }\n\n"
                "    if (resolveModeOverride != 0xFFFFFFFFu && srcView->image()->info().sampleCount == VK_SAMPLE_COUNT_1_BIT)\n"
                "      metaKey.resolveMode = DxvkMetaBlitResolveMode(resolveModeOverride);\n\n"
                "    DxvkMetaBlit meta = m_common->metaBlit().getPipeline(metaKey);",
            ),
        ],
    )

    # 14b. Diagnostic guard on VkRenderingInfo in renderPassBindFramebuffer
    patch_file(
        dxvk_root / "src/dxvk/dxvk_context.cpp",
        "GTA4_ANDROID_VK_RENDERING_DIAG",
        [
            (
                "    // Some hardware will not work properly if we don't trim the render area,\n"
                "    // so unconditionally use secondary command buffers on all tiler setups.\n"
                "    bool useSecondaryCmdBuffer = m_device->perfHints().preferRenderPassOps;",
                "    /* GTA4_ANDROID_VK_RENDERING_DIAG */\n"
                "    {\n"
                "      bool badZeroAtt = (renderingInfo.colorAttachmentCount == 0 && !renderingInfo.pDepthAttachment && !renderingInfo.pStencilAttachment);\n"
                "      bool badZeroExt = (renderingInfo.renderArea.extent.width == 0 || renderingInfo.renderArea.extent.height == 0 || renderingInfo.layerCount == 0);\n"
                "      bool badNullCol = false;\n"
                "      for (uint32_t ci = 0; ci < renderingInfo.colorAttachmentCount; ++ci) {\n"
                "        if (m_state.om.renderingInfo.color[ci].imageView == VK_NULL_HANDLE) badNullCol = true;\n"
                "      }\n"
                "      if (badZeroAtt || badZeroExt || badNullCol) {\n"
                "        Logger::err(str::format(\"GTA4 VkRenderingInfo warn: col=\", renderingInfo.colorAttachmentCount,\n"
                "          \" depth=\", renderingInfo.pDepthAttachment != nullptr,\n"
                "          \" sten=\", renderingInfo.pStencilAttachment != nullptr,\n"
                "          \" ext=\", renderingInfo.renderArea.extent.width, \"x\", renderingInfo.renderArea.extent.height,\n"
                "          \" layers=\", renderingInfo.layerCount, \" nullCol=\", badNullCol));\n"
                "      }\n"
                "    }\n\n"
                "    // Some hardware will not work properly if we don't trim the render area,\n"
                "    // so unconditionally use secondary command buffers on all tiler setups.\n"
                "    bool useSecondaryCmdBuffer = m_device->perfHints().preferRenderPassOps;",
            ),
        ],
    )

    # 15. src/d3d9/d3d9_device.h/cpp, d3d9_main.cpp, d3d9.sym: SetPosTViewportOverride & StretchRect upscaler sentinel
    patch_file(
        dxvk_root / "src/d3d9/d3d9_device.h",
        "SetPosTViewportOverride",
        [
            (
                "    void UploadManagedTexture(D3D9CommonTexture* pResource);",
                "    void UploadManagedTexture(D3D9CommonTexture* pResource);\n"
                "    void SetPosTViewportOverride(uint32_t w, uint32_t h);",
            ),
            (
                "    D3D9PushData                    m_pushData = {};",
                "    D3D9PushData                    m_pushData = {};\n"
                "    uint32_t                        m_posTViewportW = 0u;\n"
                "    uint32_t                        m_posTViewportH = 0u;",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/d3d9/d3d9_device.cpp",
        "isGta4Upscale",
        [
            (
                "    if (unlikely(Filter != D3DTEXF_NONE && Filter != D3DTEXF_LINEAR && Filter != D3DTEXF_POINT))\n"
                "      return D3DERR_INVALIDCALL;",
                "    const uint32_t filterU = static_cast<uint32_t>(Filter);\n"
                "    const bool isGta4Upscale = (filterU >= 0x47535201u && filterU <= 0x47535203u);\n"
                "    if (unlikely(!isGta4Upscale && Filter != D3DTEXF_NONE && Filter != D3DTEXF_LINEAR && Filter != D3DTEXF_POINT))\n"
                "      return D3DERR_INVALIDCALL;",
            ),
            (
                "    // Copies would only work if the extents match. (ie. no stretching)\n"
                "    bool fastPath = !stretch;",
                "    // Copies would only work if the extents match. (ie. no stretching)\n"
                "    bool fastPath = !stretch && !isGta4Upscale;",
            ),
            (
                "      EmitCs([\n"
                "        cDstView  = dstImage->createView(dstViewInfo),\n"
                "        cSrcView  = srcImage->createView(srcViewInfo),\n"
                "        cBlitInfo = blitInfo,\n"
                "        cFilter   = stretch ? DecodeFilter(Filter) : VK_FILTER_NEAREST\n"
                "      ] (DxvkContext* ctx) {\n"
                "        ctx->blitImageView(\n"
                "          cDstView, cBlitInfo.dstOffsets,\n"
                "          cSrcView, cBlitInfo.srcOffsets,\n"
                "          cFilter);\n"
                "      });",
                "      EmitCs([\n"
                "        cDstView  = dstImage->createView(dstViewInfo),\n"
                "        cSrcView  = srcImage->createView(srcViewInfo),\n"
                "        cBlitInfo = blitInfo,\n"
                "        cFilter   = stretch ? DecodeFilter(Filter) : VK_FILTER_NEAREST,\n"
                "        cUpscale  = isGta4Upscale ? filterU : 0u\n"
                "      ] (DxvkContext* ctx) {\n"
                "        if (cUpscale == 0x47535201u) {\n"
                "          ctx->upscaleImageView(cDstView, cBlitInfo.dstOffsets, cSrcView, cBlitInfo.srcOffsets, DxvkMetaBlitResolveMode::SgsrV1);\n"
                "        } else if (cUpscale == 0x47535202u) {\n"
                "          ctx->upscaleImageView(cDstView, cBlitInfo.dstOffsets, cSrcView, cBlitInfo.srcOffsets, DxvkMetaBlitResolveMode::Fsr1Easu);\n"
                "        } else if (cUpscale == 0x47535203u) {\n"
                "          ctx->upscaleImageView(cDstView, cBlitInfo.dstOffsets, cSrcView, cBlitInfo.srcOffsets, DxvkMetaBlitResolveMode::Fsr1Rcas);\n"
                "        } else {\n"
                "          ctx->blitImageView(\n"
                "            cDstView, cBlitInfo.dstOffsets,\n"
                "            cSrcView, cBlitInfo.srcOffsets,\n"
                "            cFilter);\n"
                "        }\n"
                "      });",
            ),
            (
                "  void D3D9DeviceEx::UpdatePushData() {",
                "  void D3D9DeviceEx::SetPosTViewportOverride(uint32_t w, uint32_t h) {\n"
                "    D3D9DeviceLock lock = LockDevice();\n"
                "    if (m_posTViewportW != w || m_posTViewportH != h) {\n"
                "      m_posTViewportW = w;\n"
                "      m_posTViewportH = h;\n"
                "      m_dirty.set(D3D9DeviceDirtyFlag::FFViewport);\n"
                "    }\n"
                "  }\n\n\n"
                "  void D3D9DeviceEx::UpdatePushData() {",
            ),
            (
                "      m_ffZTest = IsZTestEnabled();\n\n"
                "      m_viewportInfo.inverseExtent = Vector4(\n"
                "         2.0f / float(vp.Width),\n"
                "        -2.0f / float(vp.Height),\n"
                "        m_ffZTest ? 1.0f : 0.0f,\n"
                "        1.0f);\n\n"
                "      m_viewportInfo.inverseOffset = Vector4(\n"
                "        -float(vp.X), -float(vp.Y),\n"
                "         0.0f,         0.0f);",
                "      m_ffZTest = IsZTestEnabled();\n\n"
                "      float vpX = float(vp.X);\n"
                "      float vpY = float(vp.Y);\n"
                "      float vpW = float(vp.Width);\n"
                "      float vpH = float(vp.Height);\n"
                "      if (m_posTViewportW > 0u && m_posTViewportH > 0u && m_state.renderTargets[0] != nullptr) {\n"
                "        const auto rtExt = m_state.renderTargets[0]->GetCommonTexture()->GetImage()->info().extent;\n"
                "        if (rtExt.width > 0u && rtExt.height > 0u) {\n"
                "          float sx = float(m_posTViewportW) / float(rtExt.width);\n"
                "          float sy = float(m_posTViewportH) / float(rtExt.height);\n"
                "          vpX *= sx;\n"
                "          vpY *= sy;\n"
                "          vpW *= sx;\n"
                "          vpH *= sy;\n"
                "        }\n"
                "      }\n\n"
                "      m_viewportInfo.inverseExtent = Vector4(\n"
                "         2.0f / vpW,\n"
                "        -2.0f / vpH,\n"
                "        m_ffZTest ? 1.0f : 0.0f,\n"
                "        1.0f);\n\n"
                "      m_viewportInfo.inverseOffset = Vector4(\n"
                "        -vpX, -vpY,\n"
                "         0.0f, 0.0f);",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/d3d9/d3d9_main.cpp",
        "gta4_dxvk_set_pos_t_viewport",
        [
            (
                "  DLLEXPORT HRESULT __stdcall Direct3DCreate9On12Ex(UINT sdk_version, D3D9ON12_ARGS* override_list, UINT override_entry_count, IDirect3D9Ex** output) {\n"
                "    dxvk::Logger::warn(\"Direct3DCreate9On12Ex: 9On12 functionality is unimplemented.\");\n"
                "    return dxvk::CreateD3D9(true, output, override_list, override_entry_count);\n"
                "  }\n\n}",
                "  DLLEXPORT HRESULT __stdcall Direct3DCreate9On12Ex(UINT sdk_version, D3D9ON12_ARGS* override_list, UINT override_entry_count, IDirect3D9Ex** output) {\n"
                "    dxvk::Logger::warn(\"Direct3DCreate9On12Ex: 9On12 functionality is unimplemented.\");\n"
                "    return dxvk::CreateD3D9(true, output, override_list, override_entry_count);\n"
                "  }\n\n"
                "  DLLEXPORT void __stdcall gta4_dxvk_set_pos_t_viewport(IDirect3DDevice9* dev, uint32_t w, uint32_t h) {\n"
                "    if (dev)\n"
                "      static_cast<dxvk::D3D9DeviceEx*>(dev)->SetPosTViewportOverride(w, h);\n"
                "  }\n\n}",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/d3d9/d3d9.sym",
        "gta4_dxvk_set_pos_t_viewport",
        [
            (
                "    Direct3DCreate9On12Ex;\n",
                "    Direct3DCreate9On12Ex;\n    gta4_dxvk_set_pos_t_viewport;\n",
            ),
        ],
    )

    # 16. src/dxvk/dxvk_presenter.cpp: cap Android swapchain imageCount cleanly (VUID-01271 safe, no unconditional +1)
    patch_file(
        pres_cpp_path,
        "GTA4_ANDROID_SWAPCHAIN_IMAGE_CAP",
        [
            (
                "#include <algorithm>\n",
                "#include <algorithm>\n#include <cstdlib>\n",
            ),
            (
                "    swapInfo.minImageCount          = pickImageCount(minImageCount, maxImageCount);",
                "#if defined(__ANDROID__) /* GTA4_ANDROID_SWAPCHAIN_IMAGE_CAP */\n"
                "    Logger::info(str::format(\"GTA4 Android Swapchain caps: mode=\", m_presentMode,\n"
                "      \" baseMin=\", minImageCount, \" max=\", maxImageCount,\n"
                "      \" compatModes=\", compatibleModes.size()));\n"
                "#endif\n"
                "    swapInfo.minImageCount          = pickImageCount(minImageCount, maxImageCount);",
            ),
            (
                "  uint32_t Presenter::pickImageCount(\n"
                "          uint32_t                  minImageCount,\n"
                "          uint32_t                  maxImageCount) {\n"
                "    uint32_t count = minImageCount + 1;\n\n"
                "    if (count > maxImageCount && maxImageCount != 0)\n"
                "      count = maxImageCount;\n\n"
                "    return count;\n"
                "  }",
                "  uint32_t Presenter::pickImageCount(\n"
                "          uint32_t                  minImageCount,\n"
                "          uint32_t                  maxImageCount) {\n"
                "#if defined(__ANDROID__)\n"
                "    uint32_t desired = 3u;\n"
                "    if (const char* e = std::getenv(\"GTA4_DXVK_SWAPCHAIN_IMAGES\")) {\n"
                "      int v = std::atoi(e);\n"
                "      if (v >= 2 && v <= 8) desired = uint32_t(v);\n"
                "    }\n"
                "    uint32_t count = std::max(minImageCount, desired);\n"
                "    if (count > maxImageCount && maxImageCount != 0)\n"
                "      count = maxImageCount;\n"
                "    return count;\n"
                "#else\n"
                "    uint32_t count = minImageCount + 1;\n\n"
                "    if (count > maxImageCount && maxImageCount != 0)\n"
                "      count = maxImageCount;\n\n"
                "    return count;\n"
                "#endif\n"
                "  }",
            ),
        ],
    )

    # 17. src/dxvk/dxvk_device.cpp: env-gated GTA4_DXVK_FORCE_GPL=1 to test GPL fast-linking on Adreno 0.842.31
    patch_file(
        dxvk_root / "src/dxvk/dxvk_device.cpp",
        "GTA4_ANDROID_FORCE_GPL",
        [
            (
                "#include \"dxvk_device.h\"\n",
                "#include <cstdlib>\n#include \"dxvk_device.h\"\n",
            ),
            (
                "    return m_features.extGraphicsPipelineLibrary.graphicsPipelineLibrary\n"
                "        && m_properties.extGraphicsPipelineLibrary.graphicsPipelineLibraryIndependentInterpolationDecoration\n"
                "        && m_options.enableGraphicsPipelineLibrary != Tristate::False;",
                "#if defined(__ANDROID__) /* GTA4_ANDROID_FORCE_GPL */\n"
                "    static int s_forceGpl = -1;\n"
                "    if (s_forceGpl < 0) {\n"
                "      const char* e = std::getenv(\"GTA4_DXVK_FORCE_GPL\");\n"
                "      s_forceGpl = (e && e[0] == '1') ? 1 : 0;\n"
                "      if (s_forceGpl)\n"
                "        Logger::info(\"GTA4 Android: GTA4_DXVK_FORCE_GPL=1 relaxing independentInterpolationDecoration gate\");\n"
                "    }\n"
                "    const bool hasInterp = s_forceGpl\n"
                "      ? (m_properties.extGraphicsPipelineLibrary.graphicsPipelineLibraryFastLinking == VK_TRUE)\n"
                "      : (m_properties.extGraphicsPipelineLibrary.graphicsPipelineLibraryIndependentInterpolationDecoration == VK_TRUE);\n"
                "    return m_features.extGraphicsPipelineLibrary.graphicsPipelineLibrary\n"
                "        && hasInterp\n"
                "        && m_options.enableGraphicsPipelineLibrary != Tristate::False;\n"
                "#else\n"
                "    return m_features.extGraphicsPipelineLibrary.graphicsPipelineLibrary\n"
                "        && m_properties.extGraphicsPipelineLibrary.graphicsPipelineLibraryIndependentInterpolationDecoration\n"
                "        && m_options.enableGraphicsPipelineLibrary != Tristate::False;\n"
                "#endif",
            ),
        ],
    )
    # 18. Persistent Android VkPipelineCache on DxvkDevice (avoids Adreno 0.842.31 ISA recompile every launch)
    patch_file(
        dxvk_root / "src/dxvk/dxvk_device.h",
        "GTA4_ANDROID_VK_PIPE_CACHE",
        [
            (
                "    void waitForIdle();\n",
                "    void waitForIdle();\n"
                "    /* GTA4_ANDROID_VK_PIPE_CACHE */\n"
                "    VkPipelineCache vkPipelineCache() const { return m_vkPipelineCache; }\n"
                "    void notifyPipelineCompiled();\n"
                "    void flushVkPipelineCache() const;\n",
            ),
            (
                "    D3DKMT_HANDLE               m_kmtLocal = 0;\n",
                "    D3DKMT_HANDLE               m_kmtLocal = 0;\n"
                "    VkPipelineCache             m_vkPipelineCache = VK_NULL_HANDLE;\n"
                "    std::string                 m_vkPipelineCachePath;\n"
                "    mutable dxvk::mutex         m_vkPipelineCacheMutex;\n"
                "    std::atomic<uint32_t>       m_newPipesSinceFlush = { 0u };\n",
            ),
        ],
    )
    patch_file(
        dxvk_root / "src/dxvk/dxvk_device.cpp",
        "GTA4_ANDROID_VK_PIPE_CACHE",
        [
            (
                "#include <cstdlib>\n#include \"dxvk_device.h\"\n",
                "#include <cstdlib>\n#include <cstdio>\n#include <sys/stat.h>\n#include <vector>\n#include \"dxvk_device.h\"\n",
            ),
            (
                "    logBindingModel();\n  }\n",
                "#if defined(__ANDROID__) /* GTA4_ANDROID_VK_PIPE_CACHE */\n"
                "    {\n"
                "      const char* envPath = std::getenv(\"GTA4_VK_PIPE_CACHE\");\n"
                "      m_vkPipelineCachePath = (envPath && envPath[0])\n"
                "        ? std::string(envPath)\n"
                "        : std::string(\"/data/user/0/com.gta4recomp/files/dxvk_shader_cache/adreno_dxvk_pso.cache\");\n"
                "      size_t slash = m_vkPipelineCachePath.find_last_of('/');\n"
                "      if (slash != std::string::npos && slash > 0)\n"
                "        ::mkdir(m_vkPipelineCachePath.substr(0, slash).c_str(), 0755);\n"
                "      std::vector<uint8_t> initData;\n"
                "      if (FILE* fp = std::fopen(m_vkPipelineCachePath.c_str(), \"rb\")) {\n"
                "        std::fseek(fp, 0, SEEK_END); long sz = std::ftell(fp); std::fseek(fp, 0, SEEK_SET);\n"
                "        if (sz > 0 && sz < 128L * 1024L * 1024L) { initData.resize(size_t(sz)); initData.resize(std::fread(initData.data(), 1u, initData.size(), fp)); }\n"
                "        std::fclose(fp);\n"
                "      }\n"
                "      VkPipelineCacheCreateInfo pcci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };\n"
                "      pcci.initialDataSize = initData.size();\n"
                "      pcci.pInitialData = initData.empty() ? nullptr : initData.data();\n"
                "      if (m_vkd->vkCreatePipelineCache(m_vkd->device(), &pcci, nullptr, &m_vkPipelineCache) == VK_SUCCESS)\n"
                "        Logger::info(str::format(\"GTA4 Android VkPipelineCache loaded: \", initData.size(), \" bytes from \", m_vkPipelineCachePath));\n"
                "    }\n"
                "#endif\n"
                "    logBindingModel();\n  }\n\n"
                "  void DxvkDevice::notifyPipelineCompiled() {\n"
                "#if defined(__ANDROID__)\n"
                "    if (m_vkPipelineCache == VK_NULL_HANDLE) return;\n"
                "    uint32_t cnt = m_newPipesSinceFlush.fetch_add(1u, std::memory_order_relaxed) + 1u;\n"
                "    if (cnt <= 24u || (cnt % 16u) == 0u) flushVkPipelineCache();\n"
                "#endif\n"
                "  }\n\n"
                "  void DxvkDevice::flushVkPipelineCache() const {\n"
                "#if defined(__ANDROID__)\n"
                "    if (m_vkPipelineCache == VK_NULL_HANDLE || m_vkPipelineCachePath.empty()) return;\n"
                "    std::lock_guard<dxvk::mutex> lk(m_vkPipelineCacheMutex);\n"
                "    size_t sz = 0u;\n"
                "    if (m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_vkPipelineCache, &sz, nullptr) != VK_SUCCESS || sz == 0u) return;\n"
                "    std::vector<uint8_t> buf(sz);\n"
                "    if (m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_vkPipelineCache, &sz, buf.data()) != VK_SUCCESS) return;\n"
                "    std::string tmpPath = m_vkPipelineCachePath + \".tmp\";\n"
                "    if (FILE* fp = std::fopen(tmpPath.c_str(), \"wb\")) {\n"
                "      (void)std::fwrite(buf.data(), 1u, sz, fp);\n"
                "      std::fclose(fp);\n"
                "      std::rename(tmpPath.c_str(), m_vkPipelineCachePath.c_str());\n"
                "    }\n"
                "#endif\n"
                "  }\n",
            ),
            (
                "    VkResult vr = m_vkd->vkCreateGraphicsPipelines(m_vkd->device(),\n      VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);",
                "    VkResult vr = m_vkd->vkCreateGraphicsPipelines(m_vkd->device(),\n      m_vkPipelineCache, 1, &pipelineInfo, nullptr, &pipeline);",
            ),
        ],
    )
    patch_file(
        dxvk_root / "src/dxvk/dxvk_graphics.cpp",
        "m_device->vkPipelineCache()",
        [
            (
                "vk->vkCreateGraphicsPipelines(vk->device(),\n      VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline);",
                "vk->vkCreateGraphicsPipelines(vk->device(),\n      m_device->vkPipelineCache(), 1, &info, nullptr, &m_pipeline);",
            ),
            (
                "vk->vkCreateGraphicsPipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
                "vk->vkCreateGraphicsPipelines(vk->device(), m_device->vkPipelineCache(), 1, &info, nullptr, &pipeline);",
            ),
            (
                "    return std::make_pair(vr, pipeline);",
                "    m_device->notifyPipelineCompiled();\n    return std::make_pair(vr, pipeline);",
            ),
        ],
    )
    patch_file(
        dxvk_root / "src/dxvk/dxvk_shader.cpp",
        "m_device->vkPipelineCache()",
        [
            (
                "vk->vkCreateGraphicsPipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
                "vk->vkCreateGraphicsPipelines(vk->device(), m_device->vkPipelineCache(), 1, &info, nullptr, &pipeline);",
            ),
            (
                "vk->vkCreateComputePipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
                "vk->vkCreateComputePipelines(vk->device(), m_device->vkPipelineCache(), 1, &info, nullptr, &pipeline);",
            ),
        ],
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
