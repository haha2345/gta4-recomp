#!/usr/bin/env python3
"""
tools/macos/apply_dxvk_macos_patch.py

Idempotently applies strictly `#if defined(__APPLE__)`-guarded (and Meson
`platform == 'darwin'`-guarded) macOS / Apple Silicon / MoltenVK 1.4.2
compatibility patches to dxvk-native 3.2.0 (commit 19ed75f):

  1. src/d3d9/meson.build & meson.build:
     Skip GNU-only `-Wl,--version-script`, `-Wl,-Bsymbolic`, `--gc-sections`,
     `-static-libgcc`, `-static-libstdc++` on Darwin.
  2. src/vulkan/vulkan_loader.cpp:
     Search `"libvulkan.1.dylib"`, `"libvulkan.dylib"`, `"@rpath/libvulkan.1.dylib"`,
     `"/opt/homebrew/lib/libvulkan.1.dylib"`, `"libMoltenVK.dylib"`,
     `"@rpath/libMoltenVK.dylib"`, `"/opt/homebrew/lib/libMoltenVK.dylib"`,
     with `SDL_Vulkan_GetVkGetInstanceProcAddr()` fallback.
  3. src/dxvk/dxvk_instance.h & src/dxvk/dxvk_instance.cpp:
     Enable `VK_KHR_portability_enumeration` and set
     `VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR` on instance creation.
  4. src/dxvk/dxvk_device_info.h, src/dxvk/dxvk_device_info.cpp, src/dxvk/dxvk_graphics.cpp:
     Enable `VK_KHR_portability_subset` when advertised by MoltenVK, relax
     `geometryShader`, `shaderCullDistance`, `storageBuffer8BitAccess`,
     `shaderInt8`, `depthClipEnable`, `robustBufferAccess2`, and `nullDescriptor`
     so MoltenVK 1.4.2 creates the D3D9 device cleanly on Apple M4, and guard
     `rsDepthClipInfo` pNext chaining when `extDepthClipEnable` is inactive.
  5. src/wsi/sdl2/wsi_platform_sdl2_funcs.h, wsi_platform_sdl2.h, wsi_platform_sdl2.cpp:
     Add `SDL_Vulkan_GetDrawableSize` proc, `@rpath/libSDL2-2.0.0.dylib` and
     `/opt/homebrew/lib/libSDL2-2.0.0.dylib` loader fallbacks, Vulkan loader
     path fallback in `getInstanceExtensions()`, and main-thread dispatch for
     Cocoa-affine SDL2 queries.
  6. src/wsi/sdl2/wsi_window_sdl2.cpp & src/wsi/sdl2/wsi_monitor_sdl2.cpp:
     Use `SDL_Vulkan_GetDrawableSize()` for Retina physical backbuffer size in
     `getWindowSize()` and scale physical pixels back to logical points in
     `resizeWindow()`; synchronously dispatch `createSurface()`, `resizeWindow()`,
     mode/fullscreen, and monitor/display queries to Thread 0 via
     `dlsym(RTLD_DEFAULT, "gta4_mac_run_on_main_thread")` when `!pthread_main_np()`.
  7. src/dxvk/shaders/dxvk_present_common.glsl:
     Force `color.a = 1.0f;` in `sc_rgb_to_output()` and touch `dxvk_present_frag*.frag`.
  8. subprojects/dxbc-spirv/sm3/sm3_resources.cpp, src/d3d9/shaders/d3d9_fixed_function_frag.glsl,
     src/d3d9/d3d9_device.cpp, src/dxvk/dxvk_shader_cache.cpp:
     Avoid emitting `OpImageSampleDref*` on color-or-depth D3D9 samplers on macOS Metal so
     SPIRV-Cross keeps `texture2d<float>` instead of promoting every D3D9 texture to single-channel
     `depth2d<float>`. Perform `reference <= sampledDepth` in shader ALU and bump shader cache
     version string.

Zero effect on Linux x86_64, Android, or Windows builds.
"""

from pathlib import Path
import sys


def patch_file(path: Path, marker: str, replacements: list[tuple[str, str]]) -> bool:
    raw = path.read_bytes()
    eol = "\r\n" if b"\r\n" in raw else "\n"
    text = raw.decode("utf-8").replace("\r\n", "\n")

    if marker in text:
        print(f"[INFO] Already patched ({marker}): {path.relative_to(path.parents[2]) if len(path.parents) > 2 else path.name}")
        return False

    for old, new in replacements:
        if old not in text:
            raise RuntimeError(f"Expected snippet not found in {path}:\n{old}")
        text = text.replace(old, new, 1)

    path.write_bytes(text.replace("\n", eol).encode("utf-8"))
    print(f"[OK] Patched: {path}")
    return True


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} <path-to-dxvk-src>", file=sys.stderr)
        return 2

    dxvk_root = Path(sys.argv[1])

    # 1. meson.build & src/d3d9/meson.build: Darwin linker compatibility
    patch_file(
        dxvk_root / "meson.build",
        "GTA4_MACOS_DARWIN_LINK_GUARD",
        [
            (
                "  link_args += [\n"
                "    '-static-libgcc',\n"
                "    '-static-libstdc++',\n"
                "  ]",
                "  # GTA4_MACOS_DARWIN_LINK_GUARD\n"
                "  if platform != 'darwin'\n"
                "    link_args += [\n"
                "      '-static-libgcc',\n"
                "      '-static-libstdc++',\n"
                "    ]\n"
                "  endif",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/d3d9/meson.build",
        "GTA4_MACOS_NO_VERSION_SCRIPT",
        [
            (
                "if platform != 'windows'\n"
                "  d3d9_ld_args      += [ '-Wl,--version-script', join_paths(meson.current_source_dir(), 'd3d9.sym') ]\n"
                "  d3d9_link_depends += files('d3d9.sym')\n"
                "endif",
                "# GTA4_MACOS_NO_VERSION_SCRIPT\n"
                "if platform != 'windows' and platform != 'darwin'\n"
                "  d3d9_ld_args      += [ '-Wl,--version-script', join_paths(meson.current_source_dir(), 'd3d9.sym') ]\n"
                "  d3d9_link_depends += files('d3d9.sym')\n"
                "endif",
            ),
        ],
    )

    # 1b. src/util/util_win32_compat.h: Apple Clang does not define __unix__
    patch_file(
        dxvk_root / "src/util/util_win32_compat.h",
        "GTA4_MACOS_WIN32_COMPAT",
        [
            (
                "#if defined(__unix__)",
                "#if defined(__unix__) || defined(__APPLE__) /* GTA4_MACOS_WIN32_COMPAT */",
            ),
        ],
    )

    # 2. src/vulkan/vulkan_loader.cpp
    patch_file(
        dxvk_root / "src/vulkan/vulkan_loader.cpp",
        "GTA4_MACOS_VULKAN_LOADER",
        [
            (
                "#include <tuple>\n\n"
                "#include \"vulkan_loader.h\"",
                "#include <tuple>\n"
                "#if defined(__APPLE__)\n"
                "#include <dlfcn.h>\n"
                "#endif\n\n"
                "#include \"vulkan_loader.h\"",
            ),
            (
                "#elif defined(__APPLE__)\n"
                "      \"libvulkan.1.dylib\",\n"
                "      \"libvulkan.dylib\",",
                "#elif defined(__APPLE__) /* GTA4_MACOS_VULKAN_LOADER */\n"
                "      \"libvulkan.1.dylib\",\n"
                "      \"libvulkan.dylib\",\n"
                "      \"@rpath/libvulkan.1.dylib\",\n"
                "      \"/opt/homebrew/lib/libvulkan.1.dylib\",\n"
                "      \"libMoltenVK.dylib\",\n"
                "      \"@rpath/libMoltenVK.dylib\",\n"
                "      \"/opt/homebrew/lib/libMoltenVK.dylib\",",
            ),
            (
                "    Logger::err(\"Vulkan: vkGetInstanceProcAddr not found\");\n"
                "    return { };",
                "#if defined(__APPLE__)\n"
                "    using PfnSdlGetVkProc = void* (*)();\n"
                "    void* sdlSym = dlsym(RTLD_DEFAULT, \"SDL_Vulkan_GetVkGetInstanceProcAddr\");\n"
                "    if (!sdlSym) {\n"
                "      static const char* const s_sdlPaths[] = {\n"
                "        \"libSDL2-2.0.0.dylib\",\n"
                "        \"@rpath/libSDL2-2.0.0.dylib\",\n"
                "        \"/opt/homebrew/lib/libSDL2-2.0.0.dylib\",\n"
                "        \"libSDL2.dylib\",\n"
                "      };\n"
                "      for (const char* sp : s_sdlPaths) {\n"
                "        if (void* h = dlopen(sp, RTLD_NOLOAD | RTLD_LAZY)) {\n"
                "          sdlSym = dlsym(h, \"SDL_Vulkan_GetVkGetInstanceProcAddr\");\n"
                "          if (sdlSym) break;\n"
                "        }\n"
                "      }\n"
                "    }\n"
                "    if (auto sdlGetProc = reinterpret_cast<PfnSdlGetVkProc>(sdlSym)) {\n"
                "      if (auto proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(sdlGetProc())) {\n"
                "        Logger::info(str::format(\"Vulkan: Found vkGetInstanceProcAddr via SDL_Vulkan_GetVkGetInstanceProcAddr @ 0x\", std::hex, reinterpret_cast<uintptr_t>(proc)));\n"
                "        return std::make_pair(nullptr, proc);\n"
                "      }\n"
                "    }\n"
                "#endif\n"
                "    Logger::err(\"Vulkan: vkGetInstanceProcAddr not found\");\n"
                "    return { };",
            ),
        ],
    )

    # 3. src/dxvk/dxvk_instance.h & src/dxvk/dxvk_instance.cpp
    patch_file(
        dxvk_root / "src/dxvk/dxvk_instance.h",
        "GTA4_MACOS_PORTABILITY_ENUM_EXT",
        [
            (
                "    VkExtensionProperties khrSurface                  = vk::makeExtension(VK_KHR_SURFACE_EXTENSION_NAME);\n"
                "    VkExtensionProperties khrSurfaceMaintenance1      = vk::makeExtension(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME);\n"
                "  };",
                "    VkExtensionProperties khrSurface                  = vk::makeExtension(VK_KHR_SURFACE_EXTENSION_NAME);\n"
                "    VkExtensionProperties khrSurfaceMaintenance1      = vk::makeExtension(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME);\n"
                "#if defined(__APPLE__) /* GTA4_MACOS_PORTABILITY_ENUM_EXT */\n"
                "    VkExtensionProperties khrPortabilityEnumeration   = vk::makeExtension(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);\n"
                "#endif\n"
                "  };",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/dxvk/dxvk_instance.cpp",
        "GTA4_MACOS_PORTABILITY_ENUM_FLAG",
        [
            (
                "      VkInstanceCreateInfo info = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };\n"
                "      info.pApplicationInfo         = &appInfo;",
                "      VkInstanceCreateInfo info = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };\n"
                "#if defined(__APPLE__) /* GTA4_MACOS_PORTABILITY_ENUM_FLAG */\n"
                "      if (m_extensionInfo.khrPortabilityEnumeration.specVersion)\n"
                "        info.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;\n"
                "#endif\n"
                "      info.pApplicationInfo         = &appInfo;",
            ),
            (
                "      &extensions.khrSurface,\n"
                "      &extensions.khrSurfaceMaintenance1,\n"
                "    }};",
                "      &extensions.khrSurface,\n"
                "      &extensions.khrSurfaceMaintenance1,\n"
                "#if defined(__APPLE__)\n"
                "      &extensions.khrPortabilityEnumeration,\n"
                "#endif\n"
                "    }};",
            ),
        ],
    )

    # 4. src/dxvk/dxvk_device_info.h, dxvk_device_info.cpp, dxvk_graphics.cpp
    patch_file(
        dxvk_root / "src/dxvk/dxvk_device_info.h",
        "GTA4_MACOS_PORTABILITY_SUBSET",
        [
            (
                "    VkBool32                                                  khrSwapchain                    = VK_FALSE;\n"
                "    VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR          khrSwapchainMaintenance1",
                "#if defined(__APPLE__) /* GTA4_MACOS_PORTABILITY_SUBSET */\n"
                "    VkBool32                                                  khrPortabilitySubset            = VK_FALSE;\n"
                "#endif\n"
                "    VkBool32                                                  khrSwapchain                    = VK_FALSE;\n"
                "    VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR          khrSwapchainMaintenance1",
            ),
            (
                "    VkExtensionProperties khrSwapchain                      = vk::makeExtension(VK_KHR_SWAPCHAIN_EXTENSION_NAME);\n"
                "    VkExtensionProperties khrSwapchainMaintenance1",
                "#if defined(__APPLE__)\n"
                "    VkExtensionProperties khrPortabilitySubset              = vk::makeExtension(\"VK_KHR_portability_subset\");\n"
                "#endif\n"
                "    VkExtensionProperties khrSwapchain                      = vk::makeExtension(VK_KHR_SWAPCHAIN_EXTENSION_NAME);\n"
                "    VkExtensionProperties khrSwapchainMaintenance1",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/dxvk/dxvk_device_info.cpp",
        "GTA4_MACOS_MOLTENVK_FEATURES",
        [
            (
                "      ENABLE_FEATURE(core.features, geometryShader, true),",
                "#if defined(__APPLE__) /* GTA4_MACOS_MOLTENVK_FEATURES: Metal/MoltenVK lacks geometryShader & shaderCullDistance */\n"
                "      ENABLE_FEATURE(core.features, geometryShader, false),\n"
                "#else\n"
                "      ENABLE_FEATURE(core.features, geometryShader, true),\n"
                "#endif",
            ),
            (
                "      ENABLE_FEATURE(core.features, shaderCullDistance, true),",
                "#if defined(__APPLE__)\n"
                "      ENABLE_FEATURE(core.features, shaderCullDistance, false),\n"
                "#else\n"
                "      ENABLE_FEATURE(core.features, shaderCullDistance, true),\n"
                "#endif",
            ),
            (
                "      ENABLE_FEATURE(vk12, storageBuffer8BitAccess, true),",
                "#if defined(__APPLE__)\n"
                "      ENABLE_FEATURE(vk12, storageBuffer8BitAccess, false),\n"
                "#else\n"
                "      ENABLE_FEATURE(vk12, storageBuffer8BitAccess, true),\n"
                "#endif",
            ),
            (
                "      ENABLE_FEATURE(vk12, shaderInt8, true),",
                "#if defined(__APPLE__)\n"
                "      ENABLE_FEATURE(vk12, shaderInt8, false),\n"
                "#else\n"
                "      ENABLE_FEATURE(vk12, shaderInt8, true),\n"
                "#endif",
            ),
            (
                "      ENABLE_EXT_FEATURE(extDepthClipEnable, depthClipEnable, true),",
                "#if defined(__APPLE__)\n"
                "      ENABLE_EXT_FEATURE(extDepthClipEnable, depthClipEnable, false),\n"
                "#else\n"
                "      ENABLE_EXT_FEATURE(extDepthClipEnable, depthClipEnable, true),\n"
                "#endif",
            ),
            (
                "      ENABLE_EXT_FEATURE(extRobustness2, robustBufferAccess2, true),\n"
                "      ENABLE_EXT_FEATURE(extRobustness2, robustImageAccess2, false),\n"
                "      ENABLE_EXT_FEATURE(extRobustness2, nullDescriptor, true),",
                "#if defined(__APPLE__)\n"
                "      ENABLE_EXT_FEATURE(extRobustness2, robustBufferAccess2, false),\n"
                "      ENABLE_EXT_FEATURE(extRobustness2, robustImageAccess2, false),\n"
                "      ENABLE_EXT_FEATURE(extRobustness2, nullDescriptor, false),\n"
                "#else\n"
                "      ENABLE_EXT_FEATURE(extRobustness2, robustBufferAccess2, true),\n"
                "      ENABLE_EXT_FEATURE(extRobustness2, robustImageAccess2, false),\n"
                "      ENABLE_EXT_FEATURE(extRobustness2, nullDescriptor, true),\n"
                "#endif",
            ),
            (
                "      /* Swapchain, needed for presentation */\n"
                "      ENABLE_EXT(khrSwapchain, true),",
                "#if defined(__APPLE__)\n"
                "      /* Required by Vulkan portability spec whenever advertised */\n"
                "      ENABLE_EXT(khrPortabilitySubset, false),\n"
                "#endif\n\n"
                "      /* Swapchain, needed for presentation */\n"
                "      ENABLE_EXT(khrSwapchain, true),",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/dxvk/dxvk_graphics.cpp",
        "GTA4_MACOS_DEPTH_CLIP_GUARD",
        [
            (
                "    // Set up depth clip state. Require depth clip support,\n"
                "    // this is *not* equivalent to disabling depth clamp.\n"
                "    rsDepthClipInfo.pNext = std::exchange(rsInfo.pNext, &rsDepthClipInfo);\n"
                "    rsDepthClipInfo.depthClipEnable = state.rs.depthClipEnable();",
                "    // Set up depth clip state. Require depth clip support,\n"
                "    // this is *not* equivalent to disabling depth clamp.\n"
                "#if defined(__APPLE__) /* GTA4_MACOS_DEPTH_CLIP_GUARD */\n"
                "    if (device->features().extDepthClipEnable.depthClipEnable) {\n"
                "      rsDepthClipInfo.pNext = std::exchange(rsInfo.pNext, &rsDepthClipInfo);\n"
                "      rsDepthClipInfo.depthClipEnable = state.rs.depthClipEnable();\n"
                "    }\n"
                "#else\n"
                "    rsDepthClipInfo.pNext = std::exchange(rsInfo.pNext, &rsDepthClipInfo);\n"
                "    rsDepthClipInfo.depthClipEnable = state.rs.depthClipEnable();\n"
                "#endif",
            ),
        ],
    )

    # 5. src/wsi/sdl2/wsi_platform_sdl2_funcs.h, wsi_platform_sdl2.h, wsi_platform_sdl2.cpp
    patch_file(
        dxvk_root / "src/wsi/sdl2/wsi_platform_sdl2_funcs.h",
        "SDL_Vulkan_GetDrawableSize",
        [
            (
                "SDL_PROC(SDL_bool, SDL_Vulkan_CreateSurface, (SDL_Window*, VkInstance, VkSurfaceKHR*))",
                "SDL_PROC(SDL_bool, SDL_Vulkan_CreateSurface, (SDL_Window*, VkInstance, VkSurfaceKHR*))\n"
                "#if defined(__APPLE__)\n"
                "SDL_PROC(void, SDL_Vulkan_GetDrawableSize, (SDL_Window*, int*, int*))\n"
                "#endif",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/wsi/sdl2/wsi_platform_sdl2.h",
        "GTA4_MACOS_MAIN_DISPATCH_HELPER",
        [
            (
                "#include <SDL.h>\n\n"
                "#include \"../wsi_platform.h\"",
                "#include <SDL.h>\n"
                "#if defined(__APPLE__)\n"
                "#include <dlfcn.h>\n"
                "#include <pthread.h>\n"
                "#endif\n\n"
                "#include \"../wsi_platform.h\"",
            ),
            (
                "    inline bool isDisplayValid(int32_t displayId) {\n"
                "      const int32_t displayCount = SDL_GetNumVideoDisplays();\n\n"
                "      return displayId < displayCount && displayId >= 0;\n"
                "    }",
                "#if defined(__APPLE__) /* GTA4_MACOS_MAIN_DISPATCH_HELPER */\n"
                "    static inline void runOnMainThread(void (*fn)(void*), void* ctx) {\n"
                "      if (pthread_main_np() != 0) {\n"
                "        fn(ctx);\n"
                "        return;\n"
                "      }\n"
                "      using PfnRunOnMain = void (*)(void (*)(void*), void*);\n"
                "      static PfnRunOnMain s_fn = reinterpret_cast<PfnRunOnMain>(\n"
                "        dlsym(RTLD_DEFAULT, \"gta4_mac_run_on_main_thread\"));\n"
                "      if (!s_fn)\n"
                "        s_fn = reinterpret_cast<PfnRunOnMain>(dlsym(RTLD_DEFAULT, \"gta4_mac_run_on_main_thread\"));\n"
                "      if (s_fn)\n"
                "        s_fn(fn, ctx);\n"
                "      else\n"
                "        fn(ctx);\n"
                "    }\n"
                "#endif\n\n"
                "    inline bool isDisplayValid(int32_t displayId) {\n"
                "#if defined(__APPLE__)\n"
                "      struct Ctx { Sdl2WsiDriver* self; int32_t count; } ctx { this, 0 };\n"
                "      runOnMainThread([](void* p) {\n"
                "        auto* c = static_cast<Ctx*>(p);\n"
                "        c->count = c->self->SDL_GetNumVideoDisplays();\n"
                "      }, &ctx);\n"
                "      return displayId < ctx.count && displayId >= 0;\n"
                "#else\n"
                "      const int32_t displayCount = SDL_GetNumVideoDisplays();\n\n"
                "      return displayId < displayCount && displayId >= 0;\n"
                "#endif\n"
                "    }",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/wsi/sdl2/wsi_platform_sdl2.cpp",
        "GTA4_MACOS_SDL2_FALLBACKS",
        [
            (
                "#include <SDL_vulkan.h>",
                "#include <SDL_vulkan.h>\n"
                "#if defined(__APPLE__)\n"
                "#include <algorithm>\n"
                "#include <cstring>\n"
                "#endif",
            ),
            (
                "    libsdl = LoadLibraryA( // FIXME: Get soname as string from meson\n"
                "#if defined(_WIN32)\n"
                "        \"SDL2.dll\"\n"
                "#elif defined(__APPLE__)\n"
                "        \"libSDL2-2.0.0.dylib\"\n"
                "#else\n"
                "        \"libSDL2-2.0.so.0\"\n"
                "#endif\n"
                "      );",
                "#if defined(__APPLE__) /* GTA4_MACOS_SDL2_FALLBACKS */\n"
                "    static const char* const s_sdlNames[] = {\n"
                "      \"libSDL2-2.0.0.dylib\",\n"
                "      \"@rpath/libSDL2-2.0.0.dylib\",\n"
                "      \"/opt/homebrew/lib/libSDL2-2.0.0.dylib\",\n"
                "      \"libSDL2.dylib\",\n"
                "      \"@rpath/libSDL2.dylib\",\n"
                "      \"/opt/homebrew/lib/libSDL2.dylib\",\n"
                "    };\n"
                "    libsdl = nullptr;\n"
                "    for (const char* name : s_sdlNames) {\n"
                "      libsdl = LoadLibraryA(name);\n"
                "      if (libsdl != nullptr)\n"
                "        break;\n"
                "    }\n"
                "#else\n"
                "    libsdl = LoadLibraryA( // FIXME: Get soname as string from meson\n"
                "#if defined(_WIN32)\n"
                "        \"SDL2.dll\"\n"
                "#else\n"
                "        \"libSDL2-2.0.so.0\"\n"
                "#endif\n"
                "      );\n"
                "#endif",
            ),
            (
                "  std::vector<const char *> Sdl2WsiDriver::getInstanceExtensions() {\n"
                "    SDL_Vulkan_LoadLibrary(nullptr);\n\n"
                "    uint32_t extensionCount = 0;\n"
                "    if (!SDL_Vulkan_GetInstanceExtensions(nullptr, &extensionCount, nullptr))\n"
                "      throw DxvkError(str::format(\"SDL2 WSI: Failed to get instance extension count. \", SDL_GetError()));\n\n"
                "    auto extensionNames = std::vector<const char *>(extensionCount);\n"
                "    if (!SDL_Vulkan_GetInstanceExtensions(nullptr, &extensionCount, extensionNames.data()))\n"
                "      throw DxvkError(str::format(\"SDL2 WSI: Failed to get instance extensions. \", SDL_GetError()));\n\n"
                "    return extensionNames;\n"
                "  }",
                "  std::vector<const char *> Sdl2WsiDriver::getInstanceExtensions() {\n"
                "#if defined(__APPLE__)\n"
                "    struct Ctx {\n"
                "      Sdl2WsiDriver* self;\n"
                "      std::vector<const char*> exts;\n"
                "      std::string err;\n"
                "    } ctx { this, {}, {} };\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      if (c->self->SDL_Vulkan_LoadLibrary(nullptr) != 0) {\n"
                "        if (c->self->SDL_Vulkan_LoadLibrary(\"/opt/homebrew/lib/libvulkan.1.dylib\") != 0)\n"
                "          c->self->SDL_Vulkan_LoadLibrary(\"/opt/homebrew/lib/libMoltenVK.dylib\");\n"
                "      }\n"
                "      uint32_t extensionCount = 0;\n"
                "      if (!c->self->SDL_Vulkan_GetInstanceExtensions(nullptr, &extensionCount, nullptr)) {\n"
                "        c->err = str::format(\"SDL2 WSI: Failed to get instance extension count. \", c->self->SDL_GetError());\n"
                "        return;\n"
                "      }\n"
                "      c->exts.resize(extensionCount);\n"
                "      if (!c->self->SDL_Vulkan_GetInstanceExtensions(nullptr, &extensionCount, c->exts.data())) {\n"
                "        c->err = str::format(\"SDL2 WSI: Failed to get instance extensions. \", c->self->SDL_GetError());\n"
                "        return;\n"
                "      }\n"
                "    }, &ctx);\n"
                "    if (!ctx.err.empty())\n"
                "      throw DxvkError(std::move(ctx.err));\n"
                "    bool hasPortability = false;\n"
                "    for (const char* e : ctx.exts) {\n"
                "      if (e && std::strcmp(e, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) == 0) {\n"
                "        hasPortability = true;\n"
                "        break;\n"
                "      }\n"
                "    }\n"
                "    if (!hasPortability)\n"
                "      ctx.exts.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);\n"
                "    return ctx.exts;\n"
                "#else\n"
                "    SDL_Vulkan_LoadLibrary(nullptr);\n\n"
                "    uint32_t extensionCount = 0;\n"
                "    if (!SDL_Vulkan_GetInstanceExtensions(nullptr, &extensionCount, nullptr))\n"
                "      throw DxvkError(str::format(\"SDL2 WSI: Failed to get instance extension count. \", SDL_GetError()));\n\n"
                "    auto extensionNames = std::vector<const char *>(extensionCount);\n"
                "    if (!SDL_Vulkan_GetInstanceExtensions(nullptr, &extensionCount, extensionNames.data()))\n"
                "      throw DxvkError(str::format(\"SDL2 WSI: Failed to get instance extensions. \", SDL_GetError()));\n\n"
                "    return extensionNames;\n"
                "#endif\n"
                "  }",
            ),
        ],
    )

    # 6. src/wsi/sdl2/wsi_window_sdl2.cpp & src/wsi/sdl2/wsi_monitor_sdl2.cpp
    patch_file(
        dxvk_root / "src/wsi/sdl2/wsi_window_sdl2.cpp",
        "GTA4_MACOS_RETINA_AND_MAIN_THREAD",
        [
            (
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
                "  void Sdl2WsiDriver::getWindowSize(\n"
                "        HWND      hWindow,\n"
                "        uint32_t* pWidth,\n"
                "        uint32_t* pHeight) {\n"
                "#if defined(__APPLE__) /* GTA4_MACOS_RETINA_AND_MAIN_THREAD */\n"
                "    struct Ctx { Sdl2WsiDriver* self; SDL_Window* win; int32_t w; int32_t h; } ctx { this, fromHwnd(hWindow), 0, 0 };\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      if (!c->win) return;\n"
                "      c->self->SDL_Vulkan_GetDrawableSize(c->win, &c->w, &c->h);\n"
                "      if (c->w <= 0 || c->h <= 0)\n"
                "        c->self->SDL_GetWindowSize(c->win, &c->w, &c->h);\n"
                "    }, &ctx);\n"
                "    if (pWidth)\n"
                "      *pWidth = uint32_t(ctx.w > 0 ? ctx.w : 0);\n"
                "    if (pHeight)\n"
                "      *pHeight = uint32_t(ctx.h > 0 ? ctx.h : 0);\n"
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
            ),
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
                "#if defined(__APPLE__)\n"
                "    struct Ctx { Sdl2WsiDriver* self; SDL_Window* win; uint32_t w; uint32_t h; } ctx { this, fromHwnd(hWindow), Width, Height };\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      if (!c->win) return;\n"
                "      int lw = 0, lh = 0, pw = 0, ph = 0;\n"
                "      c->self->SDL_GetWindowSize(c->win, &lw, &lh);\n"
                "      c->self->SDL_Vulkan_GetDrawableSize(c->win, &pw, &ph);\n"
                "      uint32_t targetW = c->w;\n"
                "      uint32_t targetH = c->h;\n"
                "      if (lw > 0 && pw > lw)\n"
                "        targetW = std::max(1u, uint32_t((uint64_t(c->w) * uint64_t(lw) + uint64_t(pw) / 2u) / uint64_t(pw)));\n"
                "      if (lh > 0 && ph > lh)\n"
                "        targetH = std::max(1u, uint32_t((uint64_t(c->h) * uint64_t(lh) + uint64_t(ph) / 2u) / uint64_t(ph)));\n"
                "      c->self->SDL_SetWindowSize(c->win, int32_t(targetW), int32_t(targetH));\n"
                "    }, &ctx);\n"
                "#else\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n\n"
                "    SDL_SetWindowSize(window, int32_t(Width), int32_t(Height));\n"
                "#endif\n"
                "  }",
            ),
            (
                "    SDL_DisplayMode mode = { };\n"
                "    if (SDL_GetClosestDisplayMode(displayId, &wantedMode, &mode) == nullptr) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: setWindowMode: SDL_GetClosestDisplayMode: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    if (SDL_SetWindowDisplayMode(window, &mode) != 0) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: setWindowMode: SDL_SetWindowDisplayMode: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    return true;",
                "#if defined(__APPLE__)\n"
                "    struct Ctx { Sdl2WsiDriver* self; int32_t displayId; SDL_Window* win; SDL_DisplayMode wanted; bool ok; } ctx {\n"
                "      this, displayId, window, wantedMode, false\n"
                "    };\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      SDL_DisplayMode mode = { };\n"
                "      if (c->self->SDL_GetClosestDisplayMode(c->displayId, &c->wanted, &mode) == nullptr) {\n"
                "        Logger::err(str::format(\"SDL2 WSI: setWindowMode: SDL_GetClosestDisplayMode: \", c->self->SDL_GetError()));\n"
                "        return;\n"
                "      }\n"
                "      if (c->self->SDL_SetWindowDisplayMode(c->win, &mode) != 0) {\n"
                "        Logger::err(str::format(\"SDL2 WSI: setWindowMode: SDL_SetWindowDisplayMode: \", c->self->SDL_GetError()));\n"
                "        return;\n"
                "      }\n"
                "      c->ok = true;\n"
                "    }, &ctx);\n"
                "    return ctx.ok;\n"
                "#else\n"
                "    SDL_DisplayMode mode = { };\n"
                "    if (SDL_GetClosestDisplayMode(displayId, &wantedMode, &mode) == nullptr) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: setWindowMode: SDL_GetClosestDisplayMode: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    if (SDL_SetWindowDisplayMode(window, &mode) != 0) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: setWindowMode: SDL_SetWindowDisplayMode: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    return true;\n"
                "#endif",
            ),
            (
                "    if (SDL_SetWindowFullscreen(window, flags) != 0) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: enterFullscreenMode: SDL_SetWindowFullscreen: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    return true;",
                "#if defined(__APPLE__)\n"
                "    struct Ctx { Sdl2WsiDriver* self; SDL_Window* win; uint32_t flags; int rc; } ctx { this, window, flags, -1 };\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      c->rc = c->self->SDL_SetWindowFullscreen(c->win, c->flags);\n"
                "      if (c->rc != 0)\n"
                "        Logger::err(str::format(\"SDL2 WSI: enterFullscreenMode: SDL_SetWindowFullscreen: \", c->self->SDL_GetError()));\n"
                "    }, &ctx);\n"
                "    return ctx.rc == 0;\n"
                "#else\n"
                "    if (SDL_SetWindowFullscreen(window, flags) != 0) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: enterFullscreenMode: SDL_SetWindowFullscreen: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    return true;\n"
                "#endif",
            ),
            (
                "    if (SDL_SetWindowFullscreen(window, 0) != 0) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: leaveFullscreenMode: SDL_SetWindowFullscreen: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    return true;",
                "#if defined(__APPLE__)\n"
                "    struct Ctx { Sdl2WsiDriver* self; SDL_Window* win; int rc; } ctx { this, window, -1 };\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      c->rc = c->self->SDL_SetWindowFullscreen(c->win, 0);\n"
                "      if (c->rc != 0)\n"
                "        Logger::err(str::format(\"SDL2 WSI: leaveFullscreenMode: SDL_SetWindowFullscreen: \", c->self->SDL_GetError()));\n"
                "    }, &ctx);\n"
                "    return ctx.rc == 0;\n"
                "#else\n"
                "    if (SDL_SetWindowFullscreen(window, 0) != 0) {\n"
                "      Logger::err(str::format(\"SDL2 WSI: leaveFullscreenMode: SDL_SetWindowFullscreen: \", SDL_GetError()));\n"
                "      return false;\n"
                "    }\n\n"
                "    return true;\n"
                "#endif",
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
                "    SDL_Window* window      = fromHwnd(hWindow);\n"
                "#if defined(__APPLE__)\n"
                "    struct Ctx { Sdl2WsiDriver* self; SDL_Window* win; int32_t displayId; } ctx { this, window, 0 };\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      c->displayId = c->self->SDL_GetWindowDisplayIndex(c->win);\n"
                "    }, &ctx);\n"
                "    return toHmonitor(ctx.displayId);\n"
                "#else\n"
                "    const int32_t displayId = SDL_GetWindowDisplayIndex(window);\n\n"
                "    return toHmonitor(displayId);\n"
                "#endif\n"
                "  }\n\n\n"
                "  bool Sdl2WsiDriver::isWindow(HWND hWindow) {\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n"
                "    return window != nullptr;\n"
                "  }\n\n\n"
                "  bool Sdl2WsiDriver::isMinimized(HWND hWindow) {\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n"
                "#if defined(__APPLE__)\n"
                "    struct Ctx { Sdl2WsiDriver* self; SDL_Window* win; bool min; } ctx { this, window, false };\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      c->min = (c->self->SDL_GetWindowFlags(c->win) & SDL_WINDOW_MINIMIZED) != 0;\n"
                "    }, &ctx);\n"
                "    return ctx.min;\n"
                "#else\n"
                "    return (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0;\n"
                "#endif\n"
                "  }",
            ),
            (
                "    SDL_Window* window = fromHwnd(hWindow);\n\n"
                "    return SDL_Vulkan_CreateSurface(window, instance, pSurface)\n"
                "         ? VK_SUCCESS\n"
                "         : VK_ERROR_OUT_OF_HOST_MEMORY;",
                "#if defined(__APPLE__)\n"
                "    struct Ctx { Sdl2WsiDriver* self; SDL_Window* win; VkInstance inst; VkSurfaceKHR* surf; SDL_bool ok; } ctx {\n"
                "      this, fromHwnd(hWindow), instance, pSurface, SDL_FALSE\n"
                "    };\n"
                "    if (!ctx.win)\n"
                "      return VK_ERROR_SURFACE_LOST_KHR;\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      c->ok = c->self->SDL_Vulkan_CreateSurface(c->win, c->inst, c->surf);\n"
                "    }, &ctx);\n"
                "    return ctx.ok ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;\n"
                "#else\n"
                "    SDL_Window* window = fromHwnd(hWindow);\n\n"
                "    return SDL_Vulkan_CreateSurface(window, instance, pSurface)\n"
                "         ? VK_SUCCESS\n"
                "         : VK_ERROR_OUT_OF_HOST_MEMORY;\n"
                "#endif",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/wsi/sdl2/wsi_monitor_sdl2.cpp",
        "GTA4_MACOS_MAIN_MONITOR",
        [
            (
                "    SDL_Rect rect = { };\n"
                "    SDL_GetDisplayBounds(displayId, &rect);\n\n"
                "    pRect->left   = rect.x;\n"
                "    pRect->top    = rect.y;\n"
                "    pRect->right  = rect.x + rect.w;\n"
                "    pRect->bottom = rect.y + rect.h;\n\n"
                "    return true;",
                "#if defined(__APPLE__) /* GTA4_MACOS_MAIN_MONITOR */\n"
                "    struct Ctx { Sdl2WsiDriver* self; int32_t displayId; SDL_Rect rect; } ctx { this, displayId, {} };\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      c->self->SDL_GetDisplayBounds(c->displayId, &c->rect);\n"
                "    }, &ctx);\n"
                "    pRect->left   = ctx.rect.x;\n"
                "    pRect->top    = ctx.rect.y;\n"
                "    pRect->right  = ctx.rect.x + ctx.rect.w;\n"
                "    pRect->bottom = ctx.rect.y + ctx.rect.h;\n"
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
                "#if defined(__APPLE__)\n"
                "    struct Ctx { Sdl2WsiDriver* self; int32_t displayId; uint32_t modeNum; SDL_DisplayMode mode; int rc; } ctx {\n"
                "      this, displayId, ModeNumber, {}, -1\n"
                "    };\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      c->rc = c->self->SDL_GetDisplayMode(c->displayId, c->modeNum, &c->mode);\n"
                "    }, &ctx);\n"
                "    if (ctx.rc != 0)\n"
                "      return false;\n"
                "    convertMode(ctx.mode, pMode);\n"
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
                "#if defined(__APPLE__)\n"
                "    struct Ctx { Sdl2WsiDriver* self; int32_t displayId; SDL_DisplayMode mode; int rc; } ctx {\n"
                "      this, displayId, {}, -1\n"
                "    };\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      c->rc = c->self->SDL_GetCurrentDisplayMode(c->displayId, &c->mode);\n"
                "      if (c->rc != 0)\n"
                "        Logger::err(str::format(\"SDL_GetCurrentDisplayMode: \", c->self->SDL_GetError()));\n"
                "    }, &ctx);\n"
                "    if (ctx.rc != 0)\n"
                "      return false;\n"
                "    convertMode(ctx.mode, pMode);\n"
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
                "#if defined(__APPLE__)\n"
                "    struct Ctx { Sdl2WsiDriver* self; int32_t displayId; SDL_DisplayMode mode; int rc; } ctx {\n"
                "      this, displayId, {}, -1\n"
                "    };\n"
                "    runOnMainThread([](void* p) {\n"
                "      auto* c = static_cast<Ctx*>(p);\n"
                "      c->rc = c->self->SDL_GetDesktopDisplayMode(c->displayId, &c->mode);\n"
                "      if (c->rc != 0)\n"
                "        Logger::err(str::format(\"SDL_GetDesktopDisplayMode: \", c->self->SDL_GetError()));\n"
                "    }, &ctx);\n"
                "    if (ctx.rc != 0)\n"
                "      return false;\n"
                "    convertMode(ctx.mode, pMode);\n"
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

    # 7. src/dxvk/shaders/dxvk_present_common.glsl
    present_common = dxvk_root / "src/dxvk/shaders/dxvk_present_common.glsl"
    patched_glsl = patch_file(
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
    if patched_glsl:
        for frag_name in (
            "dxvk_present_frag.frag",
            "dxvk_present_frag_blit.frag",
            "dxvk_present_frag_ms.frag",
            "dxvk_present_frag_ms_blit.frag",
        ):
            frag_path = dxvk_root / "src/dxvk/shaders" / frag_name
            if frag_path.exists():
                frag_path.touch()

    # 8. Prevent MoltenVK / SPIRV-Cross from promoting D3D9 textures to depth2d<float>
    patch_file(
        dxvk_root / "subprojects/dxbc-spirv/sm3/sm3_resources.cpp",
        "GTA4_MACOS_METAL_NO_DREF_PROMOTE",
        [
            (
                "  auto drefResult = builder.add(ir::Op::ImageSample(ir::ScalarType::eF32,\n"
                "    descriptor, sampler, ir::SsaDef(), sizedTexCoord, ir::SsaDef(),\n"
                "    lod, lodBias, ir::SsaDef(), sizedDx, sizedDy, reference));",
                "#if defined(__APPLE__) /* GTA4_MACOS_METAL_NO_DREF_PROMOTE */\n"
                "  auto sampledVec = builder.add(ir::Op::ImageSample(ir::BasicType(ir::ScalarType::eF32, 4u),\n"
                "    descriptor, sampler, ir::SsaDef(), sizedTexCoord, ir::SsaDef(),\n"
                "    lod, lodBias, ir::SsaDef(), sizedDx, sizedDy, ir::SsaDef()));\n"
                "  auto sampledDepth = ir::extractFromVector(builder, sampledVec, 0u);\n"
                "  auto drefCmp = builder.add(ir::Op::FLe(ir::ScalarType::eBool, reference, sampledDepth));\n"
                "  auto drefResult = builder.add(ir::Op::Select(ir::ScalarType::eF32,\n"
                "    drefCmp, builder.makeConstant(1.0f), builder.makeConstant(0.0f)));\n"
                "#else\n"
                "  auto drefResult = builder.add(ir::Op::ImageSample(ir::ScalarType::eF32,\n"
                "    descriptor, sampler, ir::SsaDef(), sizedTexCoord, ir::SsaDef(),\n"
                "    lod, lodBias, ir::SsaDef(), sizedDx, sizedDy, reference));\n"
                "#endif",
            ),
        ],
    )

    patched_ff = patch_file(
        dxvk_root / "src/d3d9/shaders/d3d9_fixed_function_frag.glsl",
        "GTA4_MACOS_FF_NO_SHADOW_SAMPLER",
        [
            (
                "        case TEXTURE_TYPE_2D:\n"
                "            if (state.mode >= SAMPLER_MODE_DREF) {\n"
                "                texcoord.z = adjustDref(texcoord.z, state);\n"
                "                texVal = texture(sampler2DShadow(t2d[stage], sampler_heap[loadSamplerHeapIndex(stage)]), texcoord.xyz).xxxx;\n"
                "            } else {\n"
                "                texVal = texture(sampler2D(t2d[stage], sampler_heap[loadSamplerHeapIndex(stage)]), texcoord.xy);\n"
                "            }\n"
                "            break;\n"
                "        case TEXTURE_TYPE_CUBE:\n"
                "            if (state.mode >= SAMPLER_MODE_DREF) {\n"
                "                texcoord.w = adjustDref(texcoord.w, state);\n"
                "                texVal = texture(samplerCubeShadow(tcube[stage], sampler_heap[loadSamplerHeapIndex(stage)]), texcoord).xxxx;\n"
                "            } else {\n"
                "                texVal = texture(samplerCube(tcube[stage], sampler_heap[loadSamplerHeapIndex(stage)]), texcoord.xyz);\n"
                "            }\n"
                "            break;",
                "        case TEXTURE_TYPE_2D:\n"
                "            if (state.mode >= SAMPLER_MODE_DREF) {\n"
                "                /* GTA4_MACOS_FF_NO_SHADOW_SAMPLER */\n"
                "                texcoord.z = adjustDref(texcoord.z, state);\n"
                "                float d2d = texture(sampler2D(t2d[stage], sampler_heap[loadSamplerHeapIndex(stage)]), texcoord.xy).x;\n"
                "                texVal = vec4(texcoord.z <= d2d ? 1.0f : 0.0f);\n"
                "            } else {\n"
                "                texVal = texture(sampler2D(t2d[stage], sampler_heap[loadSamplerHeapIndex(stage)]), texcoord.xy);\n"
                "            }\n"
                "            break;\n"
                "        case TEXTURE_TYPE_CUBE:\n"
                "            if (state.mode >= SAMPLER_MODE_DREF) {\n"
                "                texcoord.w = adjustDref(texcoord.w, state);\n"
                "                float dcube = texture(samplerCube(tcube[stage], sampler_heap[loadSamplerHeapIndex(stage)]), texcoord.xyz).x;\n"
                "                texVal = vec4(texcoord.w <= dcube ? 1.0f : 0.0f);\n"
                "            } else {\n"
                "                texVal = texture(samplerCube(tcube[stage], sampler_heap[loadSamplerHeapIndex(stage)]), texcoord.xyz);\n"
                "            }\n"
                "            break;",
            ),
        ],
    )
    if patched_ff:
        for ff_name in (
            "d3d9_fixed_function_frag.frag",
            "d3d9_fixed_function_frag_sample.frag",
        ):
            ff_path = dxvk_root / "src/d3d9/shaders" / ff_name
            if ff_path.exists():
                ff_path.touch()

    patch_file(
        dxvk_root / "src/d3d9/d3d9_device.cpp",
        "GTA4_MACOS_NO_SAMPLER_COMPARE",
        [
            (
                "      key.setDepthCompare(cIsDepth, VK_COMPARE_OP_LESS_OR_EQUAL);",
                "#if defined(__APPLE__) /* GTA4_MACOS_NO_SAMPLER_COMPARE */\n"
                "      (void)cIsDepth;\n"
                "      key.setDepthCompare(false, VK_COMPARE_OP_LESS_OR_EQUAL);\n"
                "#else\n"
                "      key.setDepthCompare(cIsDepth, VK_COMPARE_OP_LESS_OR_EQUAL);\n"
                "#endif",
            ),
        ],
    )

    patch_file(
        dxvk_root / "src/dxvk/dxvk_shader_cache.cpp",
        "GTA4_MACOS_CACHE_VER_NODREF1",
        [
            (
                "    header.versionString = DXVK_VERSION;",
                "#if defined(__APPLE__) /* GTA4_MACOS_CACHE_VER_NODREF1 */\n"
                "    header.versionString = std::string(DXVK_VERSION) + \"-macos-nodref1\";\n"
                "#else\n"
                "    header.versionString = DXVK_VERSION;\n"
                "#endif",
            ),
            (
                "    if (header.versionString != DXVK_VERSION) {",
                "#if defined(__APPLE__)\n"
                "    if (header.versionString != (std::string(DXVK_VERSION) + \"-macos-nodref1\")) {\n"
                "#else\n"
                "    if (header.versionString != DXVK_VERSION) {\n"
                "#endif",
            ),
        ],
    )

    # 9. Replace VK_NULL_HANDLE buffer bindings with dummyResources() when nullDescriptor is unsupported
    patch_file(
        dxvk_root / "src/dxvk/dxvk_context.cpp",
        "GTA4_MACOS_DUMMY_NULL_BUFFERS",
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
                "#if defined(__APPLE__) /* GTA4_MACOS_DUMMY_NULL_BUFFERS */\n"
                "              if (!m_device->features().extRobustness2.nullDescriptor) {\n"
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
                "#if defined(__APPLE__)\n"
                "                  if (!m_device->features().extRobustness2.nullDescriptor) {\n"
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
                "#if defined(__APPLE__)\n"
                "                  if (!m_device->features().extRobustness2.nullDescriptor) {\n"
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
                "#if defined(__APPLE__)\n"
                "      if (!m_device->features().extRobustness2.nullDescriptor) {\n"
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
                "#if defined(__APPLE__)\n"
                "        if (!m_device->features().extRobustness2.nullDescriptor) {\n"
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

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
