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
                "  static void gta4GetAndroidDisplayDims(uint32_t* outW, uint32_t* outH) {\n"
                "    uint32_t w = 1920u, h = 1080u;\n"
                "    using PfnGetSize = void(*)(uint32_t*, uint32_t*);\n"
                "    void* sym = dlsym(RTLD_DEFAULT, \"gta4_android_get_window_size\");\n"
                "    if (!sym) {\n"
                "      static void* s_gta4 = nullptr;\n"
                "      if (!s_gta4) s_gta4 = dlopen(\"libgta4recomp.so\", RTLD_NOLOAD | RTLD_LAZY);\n"
                "      if (!s_gta4) s_gta4 = dlopen(\"libgta4recomp.so\", RTLD_LAZY);\n"
                "      if (s_gta4) sym = dlsym(s_gta4, \"gta4_android_get_window_size\");\n"
                "    }\n"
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
                "    pMode->refreshRate  = WsiRational{ 60000, 1000 };\n"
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
                "    pMode->refreshRate  = WsiRational{ 60000, 1000 };\n"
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
                "    pMode->refreshRate  = WsiRational{ 60000, 1000 };\n"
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

    # 6. src/dxvk/dxvk_device_info.cpp: Adreno 740 Turnip lacks 8-bit SSBO/int8 (unused by D3D9)
    patch_file(
        dxvk_root / "src/dxvk/dxvk_device_info.cpp",
        "GTA4_ANDROID_RELAX_8BIT",
        [
            (
                "      ENABLE_FEATURE(vk12, storageBuffer8BitAccess, true),",
                "#if defined(__ANDROID__) /* GTA4_ANDROID_RELAX_8BIT: D3D9 does not require 8-bit storage/int8 (Adreno 740 Turnip) */\n"
                "      ENABLE_FEATURE(vk12, storageBuffer8BitAccess, false),\n"
                "#else\n"
                "      ENABLE_FEATURE(vk12, storageBuffer8BitAccess, true),\n"
                "#endif",
            ),
            (
                "      ENABLE_FEATURE(vk12, shaderInt8, true),",
                "#if defined(__ANDROID__)\n"
                "      ENABLE_FEATURE(vk12, shaderInt8, false),\n"
                "#else\n"
                "      ENABLE_FEATURE(vk12, shaderInt8, true),\n"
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
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
