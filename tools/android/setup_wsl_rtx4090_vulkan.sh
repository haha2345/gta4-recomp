#!/usr/bin/env bash
# tools/android/setup_wsl_rtx4090_vulkan.sh
#
# Enables Hardware GPU Vulkan (Mesa Dozen `libvulkan_dzn.so` -> D3D12 -> NVIDIA GeForce RTX 4090)
# in WSL2 so dxvk-native (`libdxvk_d3d9.so`) runs on hardware GPU instead of CPU Lavapipe.
#
# Strategy:
#   1. Verify WSL2 D3D12 /dev/dxg + /usr/lib/wsl/lib/{libd3d12.so,libdxcore.so}.
#   2. Check if a DXVK-compatible libvulkan_dzn.so is already installed in $PREFIX.
#   3. Otherwise build ONLY Mesa's standalone Dozen Vulkan driver (`-Dvulkan-drivers=microsoft-experimental`)
#      in /tmp/mesa_dzn_build (16 cores, ~50s) with minimal Vulkan 1.3 + DXVK 3.2.0 compatibility
#      patches (MESA_VK_VERSION_OVERRIDE, VkFormatProperties3, maintenance4/5/6, robustness2,
#      depth_clip_enable, and Vulkan 1.3 dynamic states) and install into $PREFIX.
#   4. Verify `vulkaninfo --summary` reports `Microsoft Direct3D12 (NVIDIA GeForce RTX 4090)`.
#   5. Compile `tests/gta4_dxvk_selftest.cpp` into /tmp/dzn_check and verify Direct3D9 on RTX 4090
#      passes with 0 black tiles.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

MESA_VER="${GTA4_MESA_VER:-25.2.8}"
MESON_VER="${GTA4_MESON_VER:-1.7.0}"
BUILD_ROOT="${GTA4_DZN_BUILD_ROOT:-/tmp/mesa_dzn_build}"
DEBS_DIR="/tmp/dzn_debs"
SYSROOT_DIR="/tmp/dzn_sysroot"
SCRATCH_WIN_DIR="/mnt/c/Users/${USER}/AppData/Local/Temp"

# Prefer /opt/gta4-dzn when writable or passwordless sudo is available; else ~/.local/opt/gta4-dzn
if [[ -n "${GTA4_DZN_PREFIX:-}" ]]; then
    PREFIX="${GTA4_DZN_PREFIX}"
elif [[ -w /opt ]] || [[ -d /opt/gta4-dzn && -w /opt/gta4-dzn ]] || sudo -n true 2>/dev/null; then
    PREFIX="/opt/gta4-dzn"
else
    PREFIX="${HOME}/.local/opt/gta4-dzn"
fi

ICD_JSON="${PREFIX}/share/vulkan/icd.d/dzn_icd.x86_64.json"
LIB_DIR="${PREFIX}/lib/x86_64-linux-gnu"
ENV_FILE="${PREFIX}/dzn_env.sh"

echo "=== WSL2 RTX 4090 Hardware Vulkan (Mesa Dozen dzn) Setup ==="
echo "Repo root : ${REPO_ROOT}"
echo "Install   : ${PREFIX}"
echo "Mesa ver  : ${MESA_VER}"

# 1. Verify WSL2 GPU paravirtualization files
if [[ ! -e /dev/dxg ]]; then
    echo "[ERR] /dev/dxg not found; WSL2 GPU paravirtualization is not active." >&2
    exit 1
fi
for lib in libd3d12.so libd3d12core.so libdxcore.so; do
    if [[ ! -e "/usr/lib/wsl/lib/${lib}" ]]; then
        echo "[ERR] Missing /usr/lib/wsl/lib/${lib}" >&2
        exit 1
    fi
done

# Optional check: see if apt already knows about libvulkan_dzn.so (e.g. kisak-mesa PPA)
if apt-cache show mesa-vulkan-drivers 2>/dev/null | grep -qi "dzn"; then
    echo "[INFO] apt mesa-vulkan-drivers mentions dzn; still building isolated DXVK-ready dzn into ${PREFIX}."
fi

# Helper: fast download via Windows curl.exe under WSL2 NAT when available
download_file() {
    local url="$1"
    local dest="$2"
    if [[ -s "${dest}" ]]; then
        if [[ "${dest}" == *.tar.xz ]] && ! xz -t "${dest}" 2>/dev/null; then
            echo "[WARN] Removing corrupt cached tarball: ${dest}"
            rm -f "${dest}"
        elif [[ "${dest}" == *.tar.gz ]] && ! gzip -t "${dest}" 2>/dev/null; then
            echo "[WARN] Removing corrupt cached tarball: ${dest}"
            rm -f "${dest}"
        else
            echo "[OK] Cached: ${dest}"
            return 0
        fi
    fi
    echo "[DL] ${url} -> ${dest}"
    mkdir -p "$(dirname "${dest}")"
    local tmp="${dest}.part"
    rm -f "${tmp}"
    if [[ -x "/mnt/c/Windows/System32/curl.exe" ]] && command -v wslpath >/dev/null 2>&1; then
        local win_tmp
        win_tmp="$(wslpath -w "${tmp}" 2>/dev/null || true)"
        if [[ -z "${win_tmp}" || "${win_tmp}" == \\\\wsl* ]]; then
            local win_dl="${SCRATCH_WIN_DIR}/$(basename "${dest}").part"
            if [[ -d "${SCRATCH_WIN_DIR}" ]] && /mnt/c/Windows/System32/curl.exe -fL --retry 3 --max-time 180 -o "$(wslpath -w "${win_dl}")" "${url}"; then
                mv -f "${win_dl}" "${dest}"
                return 0
            fi
        elif /mnt/c/Windows/System32/curl.exe -fL --retry 3 --max-time 180 -o "${win_tmp}" "${url}"; then
            mv -f "${tmp}" "${dest}"
            return 0
        fi
        rm -f "${tmp}"
    fi
    curl -fL --retry 3 --max-time 300 -o "${tmp}" "${url}"
    mv -f "${tmp}" "${dest}"
}

# Ensure PREFIX is creatable
if [[ ! -d "${PREFIX}" ]]; then
    if mkdir -p "${PREFIX}" 2>/dev/null; then
        :
    elif sudo -n true 2>/dev/null; then
        sudo mkdir -p "${PREFIX}"
        sudo chown -R "$(id -u):$(id -g)" "${PREFIX}"
    else
        echo "[ERR] Cannot create ${PREFIX} without sudo; set GTA4_DZN_PREFIX to a writable path." >&2
        exit 1
    fi
fi

# 2. Build standalone Mesa Dozen if not already installed (or GTA4_FORCE_REBUILD_DZN=1)
if [[ "${GTA4_FORCE_REBUILD_DZN:-0}" == "1" || ! -s "${LIB_DIR}/libvulkan_dzn.so" || ! -s "${ICD_JSON}" ]]; then
    echo "=== [1/4] Preparing build dependencies ==="
    mkdir -p "${BUILD_ROOT}" "${DEBS_DIR}" "${SYSROOT_DIR}"

    if sudo -n true 2>/dev/null; then
        sudo apt-get update -qq || true
        sudo apt-get install -y --no-install-recommends \
            directx-headers-dev python3-mako python3-yaml bison flex \
            libwayland-dev libx11-xcb-dev libx11-dev libxcb1-dev \
            libxext-dev libxfixes-dev libxcb-dri3-dev libxcb-present-dev \
            libxcb-sync-dev libxcb-xfixes0-dev libxcb-randr0-dev libxcb-shm0-dev \
            libxcb-render0-dev libxcb-shape0-dev libxcb-glx0-dev \
            libxshmfence-dev libexpat1-dev zlib1g-dev libelf-dev libzstd-dev \
            libdrm-dev x11proto-dev >/dev/null
    else
        echo "[INFO] No passwordless sudo; extracting .deb build dependencies into ${SYSROOT_DIR}"
        (
            cd "${DEBS_DIR}"
            apt-get download \
                directx-headers-dev python3-mako python3-markupsafe python3-yaml \
                bison flex libwayland-dev libx11-xcb-dev libx11-dev libxcb1-dev \
                libxext-dev libxfixes-dev libxcb-dri3-dev libxcb-present-dev \
                libxcb-sync-dev libxcb-xfixes0-dev libxcb-randr0-dev libxcb-shm0-dev \
                libxcb-render0-dev libxcb-shape0-dev libxcb-glx0-dev \
                libxshmfence-dev libexpat1-dev zlib1g-dev libelf-dev libzstd-dev \
                libdrm-dev x11proto-dev >/dev/null
        )
        for deb in "${DEBS_DIR}"/*.deb; do
            dpkg-deb -x "${deb}" "${SYSROOT_DIR}"
        done
        # Keep only DirectX static libs in sysroot; repoint dangling .so symlinks to host /usr/lib
        for a in "${SYSROOT_DIR}"/usr/lib/x86_64-linux-gnu/*.a; do
            [[ -e "${a}" ]] || continue
            base="$(basename "${a}")"
            if [[ "${base}" != "libDirectX-Guids.a" && "${base}" != "libd3dx12-format-properties.a" ]]; then
                rm -f "${a}"
            fi
        done
        for s in "${SYSROOT_DIR}"/usr/lib/x86_64-linux-gnu/*.so; do
            if [[ -L "${s}" ]]; then
                tgt="$(readlink "${s}")"
                if [[ "${tgt}" != /* && ! -e "${SYSROOT_DIR}/usr/lib/x86_64-linux-gnu/${tgt}" && -e "/usr/lib/x86_64-linux-gnu/${tgt}" ]]; then
                    ln -sf "/usr/lib/x86_64-linux-gnu/${tgt}" "${s}"
                fi
            fi
        done
        find "${SYSROOT_DIR}" -name "*.pc" -exec sed -i "s|^prefix=/usr|prefix=${SYSROOT_DIR}/usr|g" {} +
        export PATH="${SYSROOT_DIR}/usr/bin:${PATH}"
        export PYTHONPATH="${SYSROOT_DIR}/usr/lib/python3/dist-packages${PYTHONPATH:+:${PYTHONPATH}}"
        export BISON_PKGDATADIR="${SYSROOT_DIR}/usr/share/bison"
        export PKG_CONFIG_PATH="${SYSROOT_DIR}/usr/lib/x86_64-linux-gnu/pkgconfig:${SYSROOT_DIR}/usr/share/pkgconfig${PKG_CONFIG_PATH:+:${PKG_CONFIG_PATH}}"
        export CPATH="${SYSROOT_DIR}/usr/include:${SYSROOT_DIR}/usr/include/x86_64-linux-gnu:/usr/include/xcb${CPATH:+:${CPATH}}"
        export LIBRARY_PATH="${SYSROOT_DIR}/usr/lib/x86_64-linux-gnu${LIBRARY_PATH:+:${LIBRARY_PATH}}"
        export CFLAGS="-isystem ${SYSROOT_DIR}/usr/include -isystem ${SYSROOT_DIR}/usr/include/x86_64-linux-gnu -I/usr/include/xcb"
        export CXXFLAGS="-isystem ${SYSROOT_DIR}/usr/include -isystem ${SYSROOT_DIR}/usr/include/x86_64-linux-gnu -I/usr/include/xcb"
        export LDFLAGS="-L${SYSROOT_DIR}/usr/lib/x86_64-linux-gnu"
    fi

    # Meson >= 1.4.0 required by Mesa 25.2.x
    MESON_BIN="$(command -v meson || true)"
    MESON_OK=0
    if [[ -n "${MESON_BIN}" ]]; then
        if python3 -c "import sys; v=tuple(map(int,'$("${MESON_BIN}" --version)'.split('.')[:2])); sys.exit(0 if v>=(1,4) else 1)" 2>/dev/null; then
            MESON_OK=1
        fi
    fi
    if [[ "${MESON_OK}" == "0" ]]; then
        MESON_TAR="/tmp/meson-${MESON_VER}.tar.gz"
        if [[ ! -f "/tmp/meson-${MESON_VER}/meson.py" ]]; then
            download_file "https://github.com/mesonbuild/meson/releases/download/${MESON_VER}/meson-${MESON_VER}.tar.gz" "${MESON_TAR}"
            tar -xzf "${MESON_TAR}" -C /tmp
        fi
        MESON_CMD=(python3 "/tmp/meson-${MESON_VER}/meson.py")
    else
        MESON_CMD=("${MESON_BIN}")
    fi

    echo "=== [2/4] Fetching & patching Mesa ${MESA_VER} Dozen ==="
    MESA_SRC="${BUILD_ROOT}/mesa-${MESA_VER}"
    MESA_TAR="${BUILD_ROOT}/mesa-${MESA_VER}.tar.xz"
    if [[ ! -f "${MESA_SRC}/meson.build" ]]; then
        download_file "https://archive.mesa3d.org/mesa-${MESA_VER}.tar.xz" "${MESA_TAR}"
        tar -xf "${MESA_TAR}" -C "${BUILD_ROOT}"
    fi

    python3 - "${MESA_SRC}" << 'PYEOF'
from pathlib import Path
import sys

mesa_root = Path(sys.argv[1])

def patch_once(rel_path: str, marker: str, replacements: list[tuple[str, str]]) -> None:
    p = mesa_root / rel_path
    s = p.read_text(encoding="utf-8")
    if marker in s:
        print(f"[OK] Already patched ({marker}): {rel_path}")
        return
    for old, new in replacements:
        if old not in s:
            raise RuntimeError(f"Expected snippet not found in {rel_path}:\n{old}")
        s = s.replace(old, new, 1)
    p.write_text(s, encoding="utf-8")
    print(f"[OK] Patched {rel_path}")

patch_once(
    "src/microsoft/vulkan/dzn_device.c",
    "/* GTA4_DZN_DXVK_PATCH */",
    [
        (
            "#define DZN_API_VERSION VK_MAKE_VERSION(1, 2, VK_HEADER_VERSION)",
            "#define DZN_API_VERSION (vk_get_version_override() ? vk_get_version_override() : VK_MAKE_VERSION(1, 2, VK_HEADER_VERSION))",
        ),
        (
            "      .KHR_imageless_framebuffer             = true,",
            "      /* GTA4_DZN_DXVK_PATCH */\n"
            "      .KHR_imageless_framebuffer             = true,\n"
            "      .KHR_load_store_op_none                = true,\n"
            "      .KHR_maintenance5                      = true,\n"
            "      .KHR_maintenance6                      = true,\n"
            "      .EXT_depth_clip_enable                 = true,\n"
            "      .EXT_robustness2                       = true,",
        ),
        (
            "   bool support_8bit = driQueryOptionb(&instance->dri_options, \"dzn_enable_8bit_loads_stores\") &&\n"
            "      pdev->options4.Native16BitShaderOpsSupported;",
            "   bool support_8bit = pdev->options4.Native16BitShaderOpsSupported;",
        ),
        (
            "      .fullDrawIndexUint32 = false,",
            "      .fullDrawIndexUint32 = true,",
        ),
        (
            "      .dualSrcBlend = false,",
            "      .dualSrcBlend = true,",
        ),
        (
            "      .multiViewport = false,",
            "      .multiViewport = true,",
        ),
        (
            "      .vulkanMemoryModel                  = false,",
            "      .vulkanMemoryModel                  = true,",
        ),
        (
            "      .inlineUniformBlock                 = false,",
            "      .inlineUniformBlock                 = true,",
        ),
        (
            "      .shaderDemoteToHelperInvocation     = false,",
            "      .shaderDemoteToHelperInvocation     = true,",
        ),
        (
            "      .shaderZeroInitializeWorkgroupMemory = false,",
            "      .shaderZeroInitializeWorkgroupMemory = true,",
        ),
        (
            "      .maintenance4                       = false,",
            "      .maintenance4                       = true,",
        ),
        (
            "      .shaderReplicatedComposites         = true,",
            "      .shaderReplicatedComposites         = true,\n"
            "      .depthClipEnable                    = true,\n"
            "      .robustBufferAccess2                = true,\n"
            "      .nullDescriptor                     = true,\n"
            "      .maintenance5                       = true,\n"
            "      .maintenance6                       = true,",
        ),
        (
            "      .maxPushConstantsSize = 128,",
            "      .maxPushConstantsSize = 256,",
        ),
        (
            "      /* VkPhysicalDeviceLayeredDriverPropertiesMSFT */\n"
            "      .underlyingAPI = VK_LAYERED_DRIVER_UNDERLYING_API_D3D12_MSFT,",
            "      /* Core 1.3 / maintenance4 / robustness2 / inlineUniformBlock */\n"
            "      .maxInlineUniformBlockSize = 256,\n"
            "      .maxPerStageDescriptorInlineUniformBlocks = 4,\n"
            "      .maxDescriptorSetInlineUniformBlocks = 4,\n"
            "      .maxBufferSize = (1ULL << 31),\n"
            "      .robustStorageBufferAccessSizeAlignment = 4,\n"
            "      .robustUniformBufferAccessSizeAlignment = 256,\n\n"
            "      /* VkPhysicalDeviceLayeredDriverPropertiesMSFT */\n"
            "      .underlyingAPI = VK_LAYERED_DRIVER_UNDERLYING_API_D3D12_MSFT,",
        ),
        (
            "   /* depth/stencil format shouldn't advertise buffer features */\n"
            "   if (vk_format_is_depth_or_stencil(format))\n"
            "      base_props->bufferFeatures = 0;\n"
            "}",
            "   /* depth/stencil format shouldn't advertise buffer features */\n"
            "   if (vk_format_is_depth_or_stencil(format))\n"
            "      base_props->bufferFeatures = 0;\n\n"
            "   vk_foreach_struct(ext, properties->pNext) {\n"
            "      if (ext->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) {\n"
            "         VkFormatProperties3 *props3 = (VkFormatProperties3 *)ext;\n"
            "         props3->linearTilingFeatures = base_props->linearTilingFeatures;\n"
            "         props3->optimalTilingFeatures = base_props->optimalTilingFeatures;\n"
            "         props3->bufferFeatures = base_props->bufferFeatures;\n"
            "      }\n"
            "   }\n"
            "}",
        ),
        (
            "VKAPI_ATTR VkResult VKAPI_CALL\ndzn_EnumerateInstanceVersion(uint32_t *pApiVersion)",
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_GetRenderingAreaGranularityKHR(VkDevice device,\n"
            "                                   const VkRenderingAreaInfo *pRenderingAreaInfo,\n"
            "                                   VkExtent2D *pGranularity)\n"
            "{\n"
            "   *pGranularity = (VkExtent2D) { 1, 1 };\n"
            "}\n\n"
            "VKAPI_ATTR VkResult VKAPI_CALL\ndzn_EnumerateInstanceVersion(uint32_t *pApiVersion)",
        ),
        (
            "      default:\n"
            "         vk_debug_ignored_stype(ext->sType);\n"
            "         break;\n"
            "      }\n"
            "   }\n"
            "}",
            "      default:\n"
            "         vk_debug_ignored_stype(ext->sType);\n"
            "         break;\n"
            "      }\n"
            "   }\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_GetDeviceBufferMemoryRequirements(VkDevice dev,\n"
            "                                      const VkDeviceBufferMemoryRequirements *pInfo,\n"
            "                                      VkMemoryRequirements2 *pMemoryRequirements)\n"
            "{\n"
            "   VkBuffer buf = VK_NULL_HANDLE;\n"
            "   if (dzn_CreateBuffer(dev, pInfo->pCreateInfo, NULL, &buf) != VK_SUCCESS)\n"
            "      return;\n"
            "   const VkBufferMemoryRequirementsInfo2 req = {\n"
            "      .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2,\n"
            "      .buffer = buf,\n"
            "   };\n"
            "   dzn_GetBufferMemoryRequirements2(dev, &req, pMemoryRequirements);\n"
            "   dzn_DestroyBuffer(dev, buf, NULL);\n"
            "}",
        ),
    ],
)

patch_once(
    "src/microsoft/vulkan/dzn_private.h",
    "/* GTA4_DZN_VULKAN13_DYNSTATE */",
    [
        (
            "#define MAX_PUSH_CONSTANT_DWORDS 32",
            "#define MAX_PUSH_CONSTANT_DWORDS 64",
        ),
        (
            "struct dzn_graphics_pipeline_variant_key {\n"
            "   D3D12_INDEX_BUFFER_STRIP_CUT_VALUE ib_strip_cut;\n"
            "   struct {\n"
            "      int constant_factor;\n"
            "      float slope_factor;\n"
            "      float clamp;\n"
            "   } depth_bias;\n"
            "   struct {\n"
            "      struct {\n"
            "         uint32_t ref, compare_mask, write_mask;\n"
            "      } front, back;\n"
            "   } stencil_test;\n"
            "};",
            "/* GTA4_DZN_VULKAN13_DYNSTATE */\n"
            "struct dzn_graphics_pipeline_variant_key {\n"
            "   D3D12_INDEX_BUFFER_STRIP_CUT_VALUE ib_strip_cut;\n"
            "   struct {\n"
            "      int constant_factor;\n"
            "      float slope_factor;\n"
            "      float clamp;\n"
            "   } depth_bias;\n"
            "   struct {\n"
            "      struct {\n"
            "         uint32_t ref, compare_mask, write_mask;\n"
            "         D3D12_STENCIL_OP fail_op, pass_op, depth_fail_op;\n"
            "         D3D12_COMPARISON_FUNC func;\n"
            "      } front, back;\n"
            "   } stencil_test;\n"
            "   D3D12_CULL_MODE cull_mode;\n"
            "   uint8_t front_ccw;\n"
            "   uint8_t depth_bias_enable;\n"
            "   uint8_t depth_test_enable;\n"
            "   uint8_t depth_write_enable;\n"
            "   uint8_t depth_bounds_test_enable;\n"
            "   uint8_t stencil_test_enable;\n"
            "   D3D12_COMPARISON_FUNC depth_func;\n"
            "};",
        ),
        (
            "   D3D12_VIEWPORT viewports[MAX_VP];",
            "   D3D12_VIEWPORT viewports[MAX_VP];\n   uint32_t viewport_count;\n   uint32_t scissor_count;",
        ),
        (
            "   struct {\n"
            "      unsigned count;\n"
            "      uint32_t strides[MAX_VBS];\n"
            "   } vb;",
            "   struct {\n"
            "      unsigned count;\n"
            "      bool dynamic_stride;\n"
            "      uint32_t strides[MAX_VBS];\n"
            "   } vb;",
        ),
        (
            "   struct {\n"
            "      struct {\n"
            "         bool enable;\n"
            "         bool dynamic_ref;\n"
            "         bool dynamic_write_mask;\n"
            "         bool dynamic_compare_mask;\n"
            "         struct {\n"
            "            uint32_t ref;\n"
            "            uint32_t write_mask;\n"
            "            uint32_t compare_mask;\n"
            "            bool uses_ref;\n"
            "        } front, back;\n"
            "      } stencil_test;\n"
            "      struct {\n"
            "         bool enable;\n"
            "         bool dynamic;\n"
            "         float min, max;\n"
            "      } depth_bounds;\n"
            "      bool dynamic_depth_bias;\n"
            "      DXGI_FORMAT ds_fmt;\n"
            "   } zsa;",
            "   struct {\n"
            "      bool dynamic_cull_mode;\n"
            "      bool dynamic_front_face;\n"
            "      bool dynamic_depth_bias_enable;\n"
            "   } rast;\n\n"
            "   struct {\n"
            "      struct {\n"
            "         bool enable;\n"
            "         bool dynamic_enable;\n"
            "         bool dynamic_op;\n"
            "         bool dynamic_ref;\n"
            "         bool dynamic_write_mask;\n"
            "         bool dynamic_compare_mask;\n"
            "         struct {\n"
            "            uint32_t ref;\n"
            "            uint32_t write_mask;\n"
            "            uint32_t compare_mask;\n"
            "            bool uses_ref;\n"
            "        } front, back;\n"
            "      } stencil_test;\n"
            "      struct {\n"
            "         bool enable;\n"
            "         bool dynamic;\n"
            "         bool dynamic_test_enable;\n"
            "         float min, max;\n"
            "      } depth_bounds;\n"
            "      bool dynamic_depth_bias;\n"
            "      bool dynamic_depth_test;\n"
            "      bool dynamic_depth_write;\n"
            "      bool dynamic_depth_func;\n"
            "      DXGI_FORMAT ds_fmt;\n"
            "   } zsa;",
        ),
        (
            "D3D12_COMPARISON_FUNC dzn_translate_compare_op(VkCompareOp in);",
            "D3D12_COMPARISON_FUNC dzn_translate_compare_op(VkCompareOp in);\n"
            "D3D12_CULL_MODE dzn_translate_cull_mode(VkCullModeFlags in);\n"
            "D3D12_STENCIL_OP dzn_translate_stencil_op(VkStencilOp in);",
        ),
    ],
)

patch_once(
    "src/microsoft/vulkan/dzn_util.c",
    "dzn_translate_cull_mode(",
    [
        (
            "   default: unreachable(\"Invalid compare op\");\n   }\n}",
            "   default: unreachable(\"Invalid compare op\");\n   }\n}\n\n"
            "D3D12_CULL_MODE\n"
            "dzn_translate_cull_mode(VkCullModeFlags in)\n"
            "{\n"
            "   switch (in) {\n"
            "   case VK_CULL_MODE_NONE: return D3D12_CULL_MODE_NONE;\n"
            "   case VK_CULL_MODE_FRONT_BIT: return D3D12_CULL_MODE_FRONT;\n"
            "   case VK_CULL_MODE_BACK_BIT: return D3D12_CULL_MODE_BACK;\n"
            "   case VK_CULL_MODE_FRONT_AND_BACK: return D3D12_CULL_MODE_NONE;\n"
            "   default: unreachable(\"Unsupported cull mode\");\n"
            "   }\n"
            "}\n\n"
            "D3D12_STENCIL_OP\n"
            "dzn_translate_stencil_op(VkStencilOp in)\n"
            "{\n"
            "   switch (in) {\n"
            "   case VK_STENCIL_OP_KEEP: return D3D12_STENCIL_OP_KEEP;\n"
            "   case VK_STENCIL_OP_ZERO: return D3D12_STENCIL_OP_ZERO;\n"
            "   case VK_STENCIL_OP_REPLACE: return D3D12_STENCIL_OP_REPLACE;\n"
            "   case VK_STENCIL_OP_INCREMENT_AND_CLAMP: return D3D12_STENCIL_OP_INCR_SAT;\n"
            "   case VK_STENCIL_OP_DECREMENT_AND_CLAMP: return D3D12_STENCIL_OP_DECR_SAT;\n"
            "   case VK_STENCIL_OP_INVERT: return D3D12_STENCIL_OP_INVERT;\n"
            "   case VK_STENCIL_OP_INCREMENT_AND_WRAP: return D3D12_STENCIL_OP_INCR;\n"
            "   case VK_STENCIL_OP_DECREMENT_AND_WRAP: return D3D12_STENCIL_OP_DECR;\n"
            "   default: unreachable(\"Invalid stencil op\");\n"
            "   }\n"
            "}",
        ),
    ],
)

patch_once(
    "src/microsoft/vulkan/dzn_pipeline.c",
    "PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT",
    [
        (
            "   if (pdev->options19.NarrowQuadrilateralLinesSupported) {\n"
            "      assert(pdev->options16.DynamicDepthBiasSupported);\n"
            "      d3d12_gfx_pipeline_state_stream_new_desc(out, RASTERIZER2, D3D12_RASTERIZER_DESC2, desc);\n"
            "      pipeline->templates.desc_offsets.rast =\n"
            "         (uintptr_t)desc - (uintptr_t)out->pPipelineStateSubobjectStream;\n"
            "      desc->DepthClipEnable = !in_rast->depthClampEnable;",
            "   const VkPipelineRasterizationDepthClipStateCreateInfoEXT *dc_info =\n"
            "      vk_find_struct_const(in_rast->pNext, PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT);\n"
            "   const bool depth_clip_enable = dc_info ? dc_info->depthClipEnable : !in_rast->depthClampEnable;\n\n"
            "   if (pdev->options19.NarrowQuadrilateralLinesSupported) {\n"
            "      assert(pdev->options16.DynamicDepthBiasSupported);\n"
            "      d3d12_gfx_pipeline_state_stream_new_desc(out, RASTERIZER2, D3D12_RASTERIZER_DESC2, desc);\n"
            "      pipeline->templates.desc_offsets.rast =\n"
            "         (uintptr_t)desc - (uintptr_t)out->pPipelineStateSubobjectStream;\n"
            "      desc->DepthClipEnable = depth_clip_enable;",
        ),
        (
            "      pipeline->templates.desc_offsets.rast =\n"
            "         (uintptr_t)desc - (uintptr_t)out->pPipelineStateSubobjectStream;\n"
            "      desc->DepthClipEnable = !in_rast->depthClampEnable;",
            "      pipeline->templates.desc_offsets.rast =\n"
            "         (uintptr_t)desc - (uintptr_t)out->pPipelineStateSubobjectStream;\n"
            "      desc->DepthClipEnable = depth_clip_enable;",
        ),
        (
            "   if (desc.StencilEnable) {\n"
            "      desc.FrontFace.StencilFailOp = translate_stencil_op(in_zsa->front.failOp);\n"
            "      desc.FrontFace.StencilDepthFailOp = translate_stencil_op(in_zsa->front.depthFailOp);\n"
            "      desc.FrontFace.StencilPassOp = translate_stencil_op(in_zsa->front.passOp);\n"
            "      desc.FrontFace.StencilFunc = dzn_translate_compare_op(in_zsa->front.compareOp);\n"
            "      desc.BackFace.StencilFailOp = translate_stencil_op(in_zsa->back.failOp);\n"
            "      desc.BackFace.StencilDepthFailOp = translate_stencil_op(in_zsa->back.depthFailOp);\n"
            "      desc.BackFace.StencilPassOp = translate_stencil_op(in_zsa->back.passOp);\n"
            "      desc.BackFace.StencilFunc = dzn_translate_compare_op(in_zsa->back.compareOp);\n\n"
            "      pipeline->zsa.stencil_test.enable = true;\n\n"
            "      translate_stencil_test(pipeline, &desc, in);\n"
            "   }",
            "   if (desc.StencilEnable || (pipeline->zsa.stencil_test.dynamic_enable && !has_no_stencil)) {\n"
            "      desc.FrontFace.StencilFailOp = translate_stencil_op(in_zsa->front.failOp);\n"
            "      desc.FrontFace.StencilDepthFailOp = translate_stencil_op(in_zsa->front.depthFailOp);\n"
            "      desc.FrontFace.StencilPassOp = translate_stencil_op(in_zsa->front.passOp);\n"
            "      desc.FrontFace.StencilFunc = dzn_translate_compare_op(in_zsa->front.compareOp);\n"
            "      desc.BackFace.StencilFailOp = translate_stencil_op(in_zsa->back.failOp);\n"
            "      desc.BackFace.StencilDepthFailOp = translate_stencil_op(in_zsa->back.depthFailOp);\n"
            "      desc.BackFace.StencilPassOp = translate_stencil_op(in_zsa->back.passOp);\n"
            "      desc.BackFace.StencilFunc = dzn_translate_compare_op(in_zsa->back.compareOp);\n\n"
            "      pipeline->zsa.stencil_test.enable = true;\n\n"
            "      translate_stencil_test(pipeline, &desc, in);\n"
            "   }",
        ),
        (
            "         case VK_DYNAMIC_STATE_LINE_WIDTH:\n"
            "            /* Nothing to do since we just support lineWidth = 1. */\n"
            "            break;\n"
            "         default: unreachable(\"Unsupported dynamic state\");",
            "         case VK_DYNAMIC_STATE_LINE_WIDTH:\n"
            "            /* Nothing to do since we just support lineWidth = 1. */\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE:\n"
            "            pipeline->vb.dynamic_stride = true;\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT:\n"
            "            pipeline->vp.dynamic = true;\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT:\n"
            "            pipeline->scissor.dynamic = true;\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_CULL_MODE:\n"
            "            pipeline->rast.dynamic_cull_mode = true;\n"
            "            ret = dzn_graphics_pipeline_prepare_for_variants(device, pipeline);\n"
            "            if (ret) goto out;\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_FRONT_FACE:\n"
            "            pipeline->rast.dynamic_front_face = true;\n"
            "            ret = dzn_graphics_pipeline_prepare_for_variants(device, pipeline);\n"
            "            if (ret) goto out;\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE:\n"
            "            pipeline->rast.dynamic_depth_bias_enable = true;\n"
            "            ret = dzn_graphics_pipeline_prepare_for_variants(device, pipeline);\n"
            "            if (ret) goto out;\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE:\n"
            "            pipeline->zsa.depth_bounds.dynamic_test_enable = true;\n"
            "            ret = dzn_graphics_pipeline_prepare_for_variants(device, pipeline);\n"
            "            if (ret) goto out;\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE:\n"
            "            pipeline->zsa.dynamic_depth_test = true;\n"
            "            ret = dzn_graphics_pipeline_prepare_for_variants(device, pipeline);\n"
            "            if (ret) goto out;\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE:\n"
            "            pipeline->zsa.dynamic_depth_write = true;\n"
            "            ret = dzn_graphics_pipeline_prepare_for_variants(device, pipeline);\n"
            "            if (ret) goto out;\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP:\n"
            "            pipeline->zsa.dynamic_depth_func = true;\n"
            "            ret = dzn_graphics_pipeline_prepare_for_variants(device, pipeline);\n"
            "            if (ret) goto out;\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE:\n"
            "            pipeline->zsa.stencil_test.dynamic_enable = true;\n"
            "            ret = dzn_graphics_pipeline_prepare_for_variants(device, pipeline);\n"
            "            if (ret) goto out;\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_STENCIL_OP:\n"
            "            pipeline->zsa.stencil_test.dynamic_op = true;\n"
            "            ret = dzn_graphics_pipeline_prepare_for_variants(device, pipeline);\n"
            "            if (ret) goto out;\n"
            "            break;\n"
            "         case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY:\n"
            "         case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE:\n"
            "         case VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE:\n"
            "            break;\n"
            "         default: unreachable(\"Unsupported dynamic state\");",
        ),
        (
            "   if (!pdev->options16.DynamicDepthBiasSupported &&",
            "   if (dzn_graphics_pipeline_get_desc_template(pipeline, rast)) {\n"
            "      if (pipeline->rast.dynamic_cull_mode)\n"
            "         masked_key.cull_mode = key->cull_mode;\n"
            "      if (pipeline->rast.dynamic_front_face)\n"
            "         masked_key.front_ccw = key->front_ccw;\n"
            "      if (pipeline->rast.dynamic_depth_bias_enable)\n"
            "         masked_key.depth_bias_enable = key->depth_bias_enable;\n"
            "   }\n"
            "   if (dzn_graphics_pipeline_get_desc_template(pipeline, ds)) {\n"
            "      if (pipeline->zsa.dynamic_depth_test)\n"
            "         masked_key.depth_test_enable = key->depth_test_enable;\n"
            "      if (pipeline->zsa.dynamic_depth_write)\n"
            "         masked_key.depth_write_enable = key->depth_write_enable;\n"
            "      if (pipeline->zsa.dynamic_depth_func)\n"
            "         masked_key.depth_func = key->depth_func;\n"
            "      if (pipeline->zsa.depth_bounds.dynamic_test_enable)\n"
            "         masked_key.depth_bounds_test_enable = key->depth_bounds_test_enable;\n"
            "      if (pipeline->zsa.stencil_test.dynamic_enable)\n"
            "         masked_key.stencil_test_enable = key->stencil_test_enable;\n"
            "      if (pipeline->zsa.stencil_test.dynamic_op) {\n"
            "         masked_key.stencil_test.front.fail_op = key->stencil_test.front.fail_op;\n"
            "         masked_key.stencil_test.front.pass_op = key->stencil_test.front.pass_op;\n"
            "         masked_key.stencil_test.front.depth_fail_op = key->stencil_test.front.depth_fail_op;\n"
            "         masked_key.stencil_test.front.func = key->stencil_test.front.func;\n"
            "         masked_key.stencil_test.back.fail_op = key->stencil_test.back.fail_op;\n"
            "         masked_key.stencil_test.back.pass_op = key->stencil_test.back.pass_op;\n"
            "         masked_key.stencil_test.back.depth_fail_op = key->stencil_test.back.depth_fail_op;\n"
            "         masked_key.stencil_test.back.func = key->stencil_test.back.func;\n"
            "      }\n"
            "   }\n\n"
            "   if (!pdev->options16.DynamicDepthBiasSupported &&",
        ),
        (
            "      update_stencil_state(pdev, pipeline, stream_buf, &masked_key);",
            "      if (rast) {\n"
            "         if (pipeline->rast.dynamic_cull_mode)\n"
            "            rast->CullMode = masked_key.cull_mode;\n"
            "         if (pipeline->rast.dynamic_front_face)\n"
            "            rast->FrontCounterClockwise = masked_key.front_ccw;\n"
            "         if (pipeline->rast.dynamic_depth_bias_enable && !masked_key.depth_bias_enable) {\n"
            "            rast->DepthBias = 0;\n"
            "            rast->DepthBiasClamp = 0.0f;\n"
            "            rast->SlopeScaledDepthBias = 0.0f;\n"
            "         }\n"
            "      }\n\n"
            "      if (pdev->options14.IndependentFrontAndBackStencilRefMaskSupported) {\n"
            "         D3D12_DEPTH_STENCIL_DESC2 *ds = dzn_graphics_pipeline_get_desc(pipeline, stream_buf, ds);\n"
            "         if (ds) {\n"
            "            if (pipeline->zsa.depth_bounds.dynamic_test_enable)\n"
            "               ds->DepthBoundsTestEnable = masked_key.depth_bounds_test_enable;\n"
            "            if (pipeline->zsa.dynamic_depth_test || pipeline->zsa.depth_bounds.dynamic_test_enable) {\n"
            "               bool dtest = pipeline->zsa.dynamic_depth_test ? masked_key.depth_test_enable : ds->DepthEnable;\n"
            "               ds->DepthEnable = (dtest || ds->DepthBoundsTestEnable);\n"
            "            }\n"
            "            if (pipeline->zsa.dynamic_depth_write)\n"
            "               ds->DepthWriteMask = masked_key.depth_write_enable ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;\n"
            "            if (pipeline->zsa.dynamic_depth_func)\n"
            "               ds->DepthFunc = masked_key.depth_func;\n"
            "            if (pipeline->zsa.stencil_test.dynamic_enable)\n"
            "               ds->StencilEnable = masked_key.stencil_test_enable;\n"
            "            if (pipeline->zsa.stencil_test.dynamic_op) {\n"
            "               ds->FrontFace.StencilFailOp = masked_key.stencil_test.front.fail_op;\n"
            "               ds->FrontFace.StencilPassOp = masked_key.stencil_test.front.pass_op;\n"
            "               ds->FrontFace.StencilDepthFailOp = masked_key.stencil_test.front.depth_fail_op;\n"
            "               ds->FrontFace.StencilFunc = masked_key.stencil_test.front.func;\n"
            "               ds->BackFace.StencilFailOp = masked_key.stencil_test.back.fail_op;\n"
            "               ds->BackFace.StencilPassOp = masked_key.stencil_test.back.pass_op;\n"
            "               ds->BackFace.StencilDepthFailOp = masked_key.stencil_test.back.depth_fail_op;\n"
            "               ds->BackFace.StencilFunc = masked_key.stencil_test.back.func;\n"
            "            }\n"
            "         }\n"
            "      } else {\n"
            "         D3D12_DEPTH_STENCIL_DESC1 *ds = dzn_graphics_pipeline_get_desc(pipeline, stream_buf, ds);\n"
            "         if (ds) {\n"
            "            if (pipeline->zsa.depth_bounds.dynamic_test_enable)\n"
            "               ds->DepthBoundsTestEnable = masked_key.depth_bounds_test_enable;\n"
            "            if (pipeline->zsa.dynamic_depth_test || pipeline->zsa.depth_bounds.dynamic_test_enable) {\n"
            "               bool dtest = pipeline->zsa.dynamic_depth_test ? masked_key.depth_test_enable : ds->DepthEnable;\n"
            "               ds->DepthEnable = (dtest || ds->DepthBoundsTestEnable);\n"
            "            }\n"
            "            if (pipeline->zsa.dynamic_depth_write)\n"
            "               ds->DepthWriteMask = masked_key.depth_write_enable ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;\n"
            "            if (pipeline->zsa.dynamic_depth_func)\n"
            "               ds->DepthFunc = masked_key.depth_func;\n"
            "            if (pipeline->zsa.stencil_test.dynamic_enable)\n"
            "               ds->StencilEnable = masked_key.stencil_test_enable;\n"
            "            if (pipeline->zsa.stencil_test.dynamic_op) {\n"
            "               ds->FrontFace.StencilFailOp = masked_key.stencil_test.front.fail_op;\n"
            "               ds->FrontFace.StencilPassOp = masked_key.stencil_test.front.pass_op;\n"
            "               ds->FrontFace.StencilDepthFailOp = masked_key.stencil_test.front.depth_fail_op;\n"
            "               ds->FrontFace.StencilFunc = masked_key.stencil_test.front.func;\n"
            "               ds->BackFace.StencilFailOp = masked_key.stencil_test.back.fail_op;\n"
            "               ds->BackFace.StencilPassOp = masked_key.stencil_test.back.pass_op;\n"
            "               ds->BackFace.StencilDepthFailOp = masked_key.stencil_test.back.depth_fail_op;\n"
            "               ds->BackFace.StencilFunc = masked_key.stencil_test.back.func;\n"
            "            }\n"
            "         }\n"
            "      }\n\n"
            "      update_stencil_state(pdev, pipeline, stream_buf, &masked_key);",
        ),
    ],
)

patch_once(
    "src/microsoft/vulkan/dzn_cmd_buffer.c",
    "dzn_CmdBindDescriptorSets2KHR",
    [
        (
            "static void\n"
            "dzn_cmd_buffer_update_viewports(struct dzn_cmd_buffer *cmdbuf)\n"
            "{\n"
            "   const struct dzn_graphics_pipeline *pipeline =\n"
            "      (const struct dzn_graphics_pipeline *)cmdbuf->state.pipeline;\n\n"
            "   if (!(cmdbuf->state.dirty & DZN_CMD_DIRTY_VIEWPORTS) ||\n"
            "       !pipeline->vp.count)\n"
            "      return;\n\n"
            "   ID3D12GraphicsCommandList1_RSSetViewports(cmdbuf->cmdlist, pipeline->vp.count, cmdbuf->state.viewports);\n"
            "}\n\n"
            "static void\n"
            "dzn_cmd_buffer_update_scissors(struct dzn_cmd_buffer *cmdbuf)\n"
            "{\n"
            "   const struct dzn_graphics_pipeline *pipeline =\n"
            "      (const struct dzn_graphics_pipeline *)cmdbuf->state.pipeline;\n\n"
            "   if (!(cmdbuf->state.dirty & DZN_CMD_DIRTY_SCISSORS))\n"
            "      return;\n\n"
            "   if (!pipeline->scissor.count) {\n"
            "      /* Apply a scissor delimiting the render area. */\n"
            "      ID3D12GraphicsCommandList1_RSSetScissorRects(cmdbuf->cmdlist, 1, &cmdbuf->state.render.area);\n"
            "      return;\n"
            "   }\n\n"
            "   D3D12_RECT scissors[MAX_SCISSOR];\n\n"
            "   memcpy(scissors, cmdbuf->state.scissors, sizeof(D3D12_RECT) * pipeline->scissor.count);\n"
            "   for (uint32_t i = 0; i < pipeline->scissor.count; i++) {\n"
            "      scissors[i].left = MAX2(scissors[i].left, cmdbuf->state.render.area.left);\n"
            "      scissors[i].top = MAX2(scissors[i].top, cmdbuf->state.render.area.top);\n"
            "      scissors[i].right = MIN2(scissors[i].right, cmdbuf->state.render.area.right);\n"
            "      scissors[i].bottom = MIN2(scissors[i].bottom, cmdbuf->state.render.area.bottom);\n"
            "   }\n\n"
            "   ID3D12GraphicsCommandList1_RSSetScissorRects(cmdbuf->cmdlist, pipeline->scissor.count, scissors);\n"
            "}",
            "static void\n"
            "dzn_cmd_buffer_update_viewports(struct dzn_cmd_buffer *cmdbuf)\n"
            "{\n"
            "   const struct dzn_graphics_pipeline *pipeline =\n"
            "      (const struct dzn_graphics_pipeline *)cmdbuf->state.pipeline;\n"
            "   uint32_t vp_count = pipeline->vp.count ? pipeline->vp.count : cmdbuf->state.viewport_count;\n\n"
            "   if (!(cmdbuf->state.dirty & DZN_CMD_DIRTY_VIEWPORTS) ||\n"
            "       !vp_count)\n"
            "      return;\n\n"
            "   ID3D12GraphicsCommandList1_RSSetViewports(cmdbuf->cmdlist, vp_count, cmdbuf->state.viewports);\n"
            "}\n\n"
            "static void\n"
            "dzn_cmd_buffer_update_scissors(struct dzn_cmd_buffer *cmdbuf)\n"
            "{\n"
            "   const struct dzn_graphics_pipeline *pipeline =\n"
            "      (const struct dzn_graphics_pipeline *)cmdbuf->state.pipeline;\n"
            "   uint32_t sc_count = pipeline->scissor.count ? pipeline->scissor.count : cmdbuf->state.scissor_count;\n\n"
            "   if (!(cmdbuf->state.dirty & DZN_CMD_DIRTY_SCISSORS))\n"
            "      return;\n\n"
            "   if (!sc_count) {\n"
            "      /* Apply a scissor delimiting the render area. */\n"
            "      ID3D12GraphicsCommandList1_RSSetScissorRects(cmdbuf->cmdlist, 1, &cmdbuf->state.render.area);\n"
            "      return;\n"
            "   }\n\n"
            "   D3D12_RECT scissors[MAX_SCISSOR];\n\n"
            "   memcpy(scissors, cmdbuf->state.scissors, sizeof(D3D12_RECT) * sc_count);\n"
            "   for (uint32_t i = 0; i < sc_count; i++) {\n"
            "      scissors[i].left = MAX2(scissors[i].left, cmdbuf->state.render.area.left);\n"
            "      scissors[i].top = MAX2(scissors[i].top, cmdbuf->state.render.area.top);\n"
            "      scissors[i].right = MIN2(scissors[i].right, cmdbuf->state.render.area.right);\n"
            "      scissors[i].bottom = MIN2(scissors[i].bottom, cmdbuf->state.render.area.bottom);\n"
            "   }\n\n"
            "   ID3D12GraphicsCommandList1_RSSetScissorRects(cmdbuf->cmdlist, sc_count, scissors);\n"
            "}",
        ),
        (
            "      for (uint32_t vb = 0; vb < gfx->vb.count; vb++)\n"
            "         cmdbuf->state.vb.views[vb].StrideInBytes = gfx->vb.strides[vb];",
            "      if (!gfx->vb.dynamic_stride) {\n"
            "         for (uint32_t vb = 0; vb < gfx->vb.count; vb++)\n"
            "            cmdbuf->state.vb.views[vb].StrideInBytes = gfx->vb.strides[vb];\n"
            "      }",
        ),
        (
            "   cmdbuf->state.bindpoint[pipelineBindPoint].dirty |= dirty;\n}",
            "   cmdbuf->state.bindpoint[pipelineBindPoint].dirty |= dirty;\n}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdBindDescriptorSets2KHR(VkCommandBuffer commandBuffer,\n"
            "                             const VkBindDescriptorSetsInfo *pBindDescriptorSetsInfo)\n"
            "{\n"
            "   if (pBindDescriptorSetsInfo->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS) {\n"
            "      dzn_CmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,\n"
            "                                pBindDescriptorSetsInfo->layout,\n"
            "                                pBindDescriptorSetsInfo->firstSet,\n"
            "                                pBindDescriptorSetsInfo->descriptorSetCount,\n"
            "                                pBindDescriptorSetsInfo->pDescriptorSets,\n"
            "                                pBindDescriptorSetsInfo->dynamicOffsetCount,\n"
            "                                pBindDescriptorSetsInfo->pDynamicOffsets);\n"
            "   }\n"
            "   if (pBindDescriptorSetsInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {\n"
            "      dzn_CmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,\n"
            "                                pBindDescriptorSetsInfo->layout,\n"
            "                                pBindDescriptorSetsInfo->firstSet,\n"
            "                                pBindDescriptorSetsInfo->descriptorSetCount,\n"
            "                                pBindDescriptorSetsInfo->pDescriptorSets,\n"
            "                                pBindDescriptorSetsInfo->dynamicOffsetCount,\n"
            "                                pBindDescriptorSetsInfo->pDynamicOffsets);\n"
            "   }\n"
            "}",
        ),
        (
            "   for (uint32_t i = 0; i < num_states; i++) {\n"
            "      memcpy(((char *)states[i]->values) + offset, pValues, size);\n"
            "      states[i]->offset =\n"
            "         states[i]->end > 0 ? MIN2(states[i]->offset, offset) : offset;\n"
            "      states[i]->end = MAX2(states[i]->end, offset + size);\n"
            "   }\n}",
            "   for (uint32_t i = 0; i < num_states; i++) {\n"
            "      memcpy(((char *)states[i]->values) + offset, pValues, size);\n"
            "      states[i]->offset =\n"
            "         states[i]->end > 0 ? MIN2(states[i]->offset, offset) : offset;\n"
            "      states[i]->end = MAX2(states[i]->end, offset + size);\n"
            "   }\n}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdPushConstants2KHR(VkCommandBuffer commandBuffer,\n"
            "                        const VkPushConstantsInfo *pPushConstantsInfo)\n"
            "{\n"
            "   dzn_CmdPushConstants(commandBuffer, pPushConstantsInfo->layout,\n"
            "                        pPushConstantsInfo->stageFlags, pPushConstantsInfo->offset,\n"
            "                        pPushConstantsInfo->size, pPushConstantsInfo->pValues);\n"
            "}",
        ),
        (
            "   if (pipeline &&\n"
            "       dzn_graphics_pipeline_get_desc_template(pipeline, ib_strip_cut))\n"
            "      cmdbuf->state.bindpoint[VK_PIPELINE_BIND_POINT_GRAPHICS].dirty |= DZN_CMD_BINDPOINT_DIRTY_PIPELINE;\n}",
            "   if (pipeline &&\n"
            "       dzn_graphics_pipeline_get_desc_template(pipeline, ib_strip_cut))\n"
            "      cmdbuf->state.bindpoint[VK_PIPELINE_BIND_POINT_GRAPHICS].dirty |= DZN_CMD_BINDPOINT_DIRTY_PIPELINE;\n}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdBindIndexBuffer2KHR(VkCommandBuffer commandBuffer,\n"
            "                          VkBuffer buffer,\n"
            "                          VkDeviceSize offset,\n"
            "                          VkDeviceSize size,\n"
            "                          VkIndexType indexType)\n"
            "{\n"
            "   dzn_CmdBindIndexBuffer(commandBuffer, buffer, offset, indexType);\n"
            "   if (size != VK_WHOLE_SIZE) {\n"
            "      VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "      cmdbuf->state.ib.view.SizeInBytes = (UINT)size;\n"
            "   }\n"
            "}",
        ),
        (
            "   BITSET_SET_RANGE(cmdbuf->state.vb.dirty, firstBinding,\n"
            "                    firstBinding + bindingCount - 1);\n}",
            "   BITSET_SET_RANGE(cmdbuf->state.vb.dirty, firstBinding,\n"
            "                    firstBinding + bindingCount - 1);\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdBindVertexBuffers2(VkCommandBuffer commandBuffer,\n"
            "                          uint32_t firstBinding,\n"
            "                          uint32_t bindingCount,\n"
            "                          const VkBuffer *pBuffers,\n"
            "                          const VkDeviceSize *pOffsets,\n"
            "                          const VkDeviceSize *pSizes,\n"
            "                          const VkDeviceSize *pStrides)\n"
            "{\n"
            "   VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "   if (!bindingCount)\n"
            "      return;\n"
            "   D3D12_VERTEX_BUFFER_VIEW *vbviews = cmdbuf->state.vb.views;\n"
            "   for (uint32_t i = 0; i < bindingCount; i++) {\n"
            "      VK_FROM_HANDLE(dzn_buffer, buf, pBuffers[i]);\n"
            "      if (buf) {\n"
            "         vbviews[firstBinding + i].BufferLocation = buf->gpuva + pOffsets[i];\n"
            "         vbviews[firstBinding + i].SizeInBytes =\n"
            "            (pSizes && pSizes[i] != VK_WHOLE_SIZE) ? (UINT)pSizes[i] : (UINT)(buf->size - pOffsets[i]);\n"
            "      } else {\n"
            "         vbviews[firstBinding + i].BufferLocation = 0;\n"
            "         vbviews[firstBinding + i].SizeInBytes = 0;\n"
            "      }\n"
            "      if (pStrides)\n"
            "         vbviews[firstBinding + i].StrideInBytes = (UINT)pStrides[i];\n"
            "   }\n"
            "   BITSET_SET_RANGE(cmdbuf->state.vb.dirty, firstBinding, firstBinding + bindingCount - 1);\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetViewportWithCount(VkCommandBuffer commandBuffer, uint32_t viewportCount, const VkViewport *pViewports)\n"
            "{\n"
            "   VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "   cmdbuf->state.viewport_count = viewportCount;\n"
            "   dzn_CmdSetViewport(commandBuffer, 0, viewportCount, pViewports);\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetScissorWithCount(VkCommandBuffer commandBuffer, uint32_t scissorCount, const VkRect2D *pScissors)\n"
            "{\n"
            "   VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "   cmdbuf->state.scissor_count = scissorCount;\n"
            "   dzn_CmdSetScissor(commandBuffer, 0, scissorCount, pScissors);\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetCullMode(VkCommandBuffer commandBuffer, VkCullModeFlags cullMode)\n"
            "{\n"
            "   VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "   cmdbuf->state.pipeline_variant.cull_mode = dzn_translate_cull_mode(cullMode);\n"
            "   cmdbuf->state.bindpoint[VK_PIPELINE_BIND_POINT_GRAPHICS].dirty |= DZN_CMD_BINDPOINT_DIRTY_PIPELINE;\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetFrontFace(VkCommandBuffer commandBuffer, VkFrontFace frontFace)\n"
            "{\n"
            "   VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "   cmdbuf->state.pipeline_variant.front_ccw = (frontFace == VK_FRONT_FACE_COUNTER_CLOCKWISE);\n"
            "   cmdbuf->state.bindpoint[VK_PIPELINE_BIND_POINT_GRAPHICS].dirty |= DZN_CMD_BINDPOINT_DIRTY_PIPELINE;\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetDepthBiasEnable(VkCommandBuffer commandBuffer, VkBool32 depthBiasEnable)\n"
            "{\n"
            "   VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "   cmdbuf->state.pipeline_variant.depth_bias_enable = !!depthBiasEnable;\n"
            "   cmdbuf->state.bindpoint[VK_PIPELINE_BIND_POINT_GRAPHICS].dirty |= DZN_CMD_BINDPOINT_DIRTY_PIPELINE;\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetDepthBoundsTestEnable(VkCommandBuffer commandBuffer, VkBool32 depthBoundsTestEnable)\n"
            "{\n"
            "   VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "   cmdbuf->state.pipeline_variant.depth_bounds_test_enable = !!depthBoundsTestEnable;\n"
            "   cmdbuf->state.bindpoint[VK_PIPELINE_BIND_POINT_GRAPHICS].dirty |= DZN_CMD_BINDPOINT_DIRTY_PIPELINE;\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetDepthTestEnable(VkCommandBuffer commandBuffer, VkBool32 depthTestEnable)\n"
            "{\n"
            "   VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "   cmdbuf->state.pipeline_variant.depth_test_enable = !!depthTestEnable;\n"
            "   cmdbuf->state.bindpoint[VK_PIPELINE_BIND_POINT_GRAPHICS].dirty |= DZN_CMD_BINDPOINT_DIRTY_PIPELINE;\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetDepthWriteEnable(VkCommandBuffer commandBuffer, VkBool32 depthWriteEnable)\n"
            "{\n"
            "   VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "   cmdbuf->state.pipeline_variant.depth_write_enable = !!depthWriteEnable;\n"
            "   cmdbuf->state.bindpoint[VK_PIPELINE_BIND_POINT_GRAPHICS].dirty |= DZN_CMD_BINDPOINT_DIRTY_PIPELINE;\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetDepthCompareOp(VkCommandBuffer commandBuffer, VkCompareOp depthCompareOp)\n"
            "{\n"
            "   VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "   cmdbuf->state.pipeline_variant.depth_func = dzn_translate_compare_op(depthCompareOp);\n"
            "   cmdbuf->state.bindpoint[VK_PIPELINE_BIND_POINT_GRAPHICS].dirty |= DZN_CMD_BINDPOINT_DIRTY_PIPELINE;\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetStencilTestEnable(VkCommandBuffer commandBuffer, VkBool32 stencilTestEnable)\n"
            "{\n"
            "   VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "   cmdbuf->state.pipeline_variant.stencil_test_enable = !!stencilTestEnable;\n"
            "   cmdbuf->state.bindpoint[VK_PIPELINE_BIND_POINT_GRAPHICS].dirty |= DZN_CMD_BINDPOINT_DIRTY_PIPELINE;\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetStencilOp(VkCommandBuffer commandBuffer,\n"
            "                    VkStencilFaceFlags faceMask,\n"
            "                    VkStencilOp failOp,\n"
            "                    VkStencilOp passOp,\n"
            "                    VkStencilOp depthFailOp,\n"
            "                    VkCompareOp compareOp)\n"
            "{\n"
            "   VK_FROM_HANDLE(dzn_cmd_buffer, cmdbuf, commandBuffer);\n"
            "   if (faceMask & VK_STENCIL_FACE_FRONT_BIT) {\n"
            "      cmdbuf->state.pipeline_variant.stencil_test.front.fail_op = dzn_translate_stencil_op(failOp);\n"
            "      cmdbuf->state.pipeline_variant.stencil_test.front.pass_op = dzn_translate_stencil_op(passOp);\n"
            "      cmdbuf->state.pipeline_variant.stencil_test.front.depth_fail_op = dzn_translate_stencil_op(depthFailOp);\n"
            "      cmdbuf->state.pipeline_variant.stencil_test.front.func = dzn_translate_compare_op(compareOp);\n"
            "   }\n"
            "   if (faceMask & VK_STENCIL_FACE_BACK_BIT) {\n"
            "      cmdbuf->state.pipeline_variant.stencil_test.back.fail_op = dzn_translate_stencil_op(failOp);\n"
            "      cmdbuf->state.pipeline_variant.stencil_test.back.pass_op = dzn_translate_stencil_op(passOp);\n"
            "      cmdbuf->state.pipeline_variant.stencil_test.back.depth_fail_op = dzn_translate_stencil_op(depthFailOp);\n"
            "      cmdbuf->state.pipeline_variant.stencil_test.back.func = dzn_translate_compare_op(compareOp);\n"
            "   }\n"
            "   cmdbuf->state.bindpoint[VK_PIPELINE_BIND_POINT_GRAPHICS].dirty |= DZN_CMD_BINDPOINT_DIRTY_PIPELINE;\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetPrimitiveTopology(VkCommandBuffer commandBuffer, VkPrimitiveTopology primitiveTopology) {}\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetPrimitiveRestartEnable(VkCommandBuffer commandBuffer, VkBool32 primitiveRestartEnable) {}\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_CmdSetRasterizerDiscardEnable(VkCommandBuffer commandBuffer, VkBool32 rasterizerDiscardEnable) {}",
        ),
    ],
)

patch_once(
    "src/microsoft/vulkan/dzn_image.c",
    "dzn_GetImageSubresourceLayout2KHR",
    [
        (
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_GetImageSubresourceLayout(VkDevice _device,",
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_GetDeviceImageMemoryRequirements(VkDevice _device,\n"
            "                                     const VkDeviceImageMemoryRequirements *pInfo,\n"
            "                                     VkMemoryRequirements2 *pMemoryRequirements)\n"
            "{\n"
            "   VkImage img = VK_NULL_HANDLE;\n"
            "   if (dzn_CreateImage(_device, pInfo->pCreateInfo, NULL, &img) != VK_SUCCESS)\n"
            "      return;\n"
            "   const VkImageMemoryRequirementsInfo2 req = {\n"
            "      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,\n"
            "      .image = img,\n"
            "   };\n"
            "   dzn_GetImageMemoryRequirements2(_device, &req, pMemoryRequirements);\n"
            "   dzn_DestroyImage(_device, img, NULL);\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_GetDeviceImageSparseMemoryRequirements(VkDevice device,\n"
            "                                           const VkDeviceImageMemoryRequirements *pInfo,\n"
            "                                           uint32_t *pSparseMemoryRequirementCount,\n"
            "                                           VkSparseImageMemoryRequirements2 *pSparseMemoryRequirements)\n"
            "{\n"
            "   *pSparseMemoryRequirementCount = 0;\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_GetImageSubresourceLayout(VkDevice _device,",
        ),
        (
            "      layout->arrayPitch = layout->depthPitch; // uuuh... why is this even here?\n"
            "      layout->size = total_size;\n"
            "   }\n}",
            "      layout->arrayPitch = layout->depthPitch; // uuuh... why is this even here?\n"
            "      layout->size = total_size;\n"
            "   }\n}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_GetImageSubresourceLayout2KHR(VkDevice _device,\n"
            "                                 VkImage _image,\n"
            "                                 const VkImageSubresource2 *pSubresource,\n"
            "                                 VkSubresourceLayout2 *pLayout)\n"
            "{\n"
            "   dzn_GetImageSubresourceLayout(_device, _image, &pSubresource->imageSubresource,\n"
            "                                 &pLayout->subresourceLayout);\n"
            "   VkSubresourceHostMemcpySize *size =\n"
            "      vk_find_struct(pLayout, SUBRESOURCE_HOST_MEMCPY_SIZE);\n"
            "   if (size)\n"
            "      size->size = pLayout->subresourceLayout.size;\n"
            "}\n\n"
            "VKAPI_ATTR void VKAPI_CALL\n"
            "dzn_GetDeviceImageSubresourceLayoutKHR(VkDevice _device,\n"
            "                                       const VkDeviceImageSubresourceInfo *pInfo,\n"
            "                                       VkSubresourceLayout2 *pLayout)\n"
            "{\n"
            "   VkImage image;\n"
            "   if (dzn_CreateImage(_device, pInfo->pCreateInfo, NULL, &image) != VK_SUCCESS)\n"
            "      return;\n"
            "   dzn_GetImageSubresourceLayout2KHR(_device, image, pInfo->pSubresource, pLayout);\n"
            "   dzn_DestroyImage(_device, image, NULL);\n"
            "}",
        ),
    ],
)

patch_once(
    "src/microsoft/vulkan/dzn_descriptor_set.c",
    "/* GTA4_DZN_NULL_DESCRIPTOR */",
    [
        (
            "   D3D12_CPU_DESCRIPTOR_HANDLE view_handle =\n"
            "      dzn_descriptor_heap_get_cpu_handle(heap, desc_offset);\n"
            "   struct dzn_image *image = container_of(iview->vk.image, struct dzn_image, vk);",
            "   /* GTA4_DZN_NULL_DESCRIPTOR */\n"
            "   D3D12_CPU_DESCRIPTOR_HANDLE view_handle =\n"
            "      dzn_descriptor_heap_get_cpu_handle(heap, desc_offset);\n"
            "   if (!iview) {\n"
            "      if (writeable) {\n"
            "         D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {\n"
            "            .Format = DXGI_FORMAT_R32G32B32A32_FLOAT,\n"
            "            .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D,\n"
            "         };\n"
            "         ID3D12Device1_CreateUnorderedAccessView(device->dev, NULL, NULL, &uav, view_handle);\n"
            "      } else {\n"
            "         D3D12_SHADER_RESOURCE_VIEW_DESC srv = {\n"
            "            .Format = DXGI_FORMAT_R32G32B32A32_FLOAT,\n"
            "            .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,\n"
            "            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,\n"
            "            .Texture2D = { .MipLevels = 1 },\n"
            "         };\n"
            "         ID3D12Device1_CreateShaderResourceView(device->dev, NULL, &srv, view_handle);\n"
            "      }\n"
            "      return;\n"
            "   }\n"
            "   struct dzn_image *image = container_of(iview->vk.image, struct dzn_image, vk);",
        ),
        (
            "   D3D12_CPU_DESCRIPTOR_HANDLE view_handle =\n"
            "      dzn_descriptor_heap_get_cpu_handle(heap, desc_offset);\n\n"
            "   if (writeable)\n"
            "      ID3D12Device1_CreateUnorderedAccessView(device->dev, bview->buffer->res, NULL, &bview->uav_desc, view_handle);\n"
            "   else\n"
            "      ID3D12Device1_CreateShaderResourceView(device->dev, bview->buffer->res, &bview->srv_desc, view_handle);",
            "   D3D12_CPU_DESCRIPTOR_HANDLE view_handle =\n"
            "      dzn_descriptor_heap_get_cpu_handle(heap, desc_offset);\n\n"
            "   if (!bview) {\n"
            "      if (writeable) {\n"
            "         D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {\n"
            "            .Format = DXGI_FORMAT_R32G32B32A32_FLOAT,\n"
            "            .ViewDimension = D3D12_UAV_DIMENSION_BUFFER,\n"
            "         };\n"
            "         ID3D12Device1_CreateUnorderedAccessView(device->dev, NULL, NULL, &uav, view_handle);\n"
            "      } else {\n"
            "         D3D12_SHADER_RESOURCE_VIEW_DESC srv = {\n"
            "            .Format = DXGI_FORMAT_R32G32B32A32_FLOAT,\n"
            "            .ViewDimension = D3D12_SRV_DIMENSION_BUFFER,\n"
            "            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,\n"
            "         };\n"
            "         ID3D12Device1_CreateShaderResourceView(device->dev, NULL, &srv, view_handle);\n"
            "      }\n"
            "      return;\n"
            "   }\n\n"
            "   if (writeable)\n"
            "      ID3D12Device1_CreateUnorderedAccessView(device->dev, bview->buffer->res, NULL, &bview->uav_desc, view_handle);\n"
            "   else\n"
            "      ID3D12Device1_CreateShaderResourceView(device->dev, bview->buffer->res, &bview->srv_desc, view_handle);",
        ),
        (
            "   D3D12_CPU_DESCRIPTOR_HANDLE view_handle =\n"
            "      dzn_descriptor_heap_get_cpu_handle(heap, desc_offset);\n\n"
            "   VkDeviceSize size =",
            "   D3D12_CPU_DESCRIPTOR_HANDLE view_handle =\n"
            "      dzn_descriptor_heap_get_cpu_handle(heap, desc_offset);\n\n"
            "   if (!info->buffer) {\n"
            "      if (info->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||\n"
            "          info->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {\n"
            "         ID3D12Device1_CreateConstantBufferView(device->dev, NULL, view_handle);\n"
            "      } else if (writeable) {\n"
            "         D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {\n"
            "            .Format = DXGI_FORMAT_R32_TYPELESS,\n"
            "            .ViewDimension = D3D12_UAV_DIMENSION_BUFFER,\n"
            "            .Buffer = { .Flags = D3D12_BUFFER_UAV_FLAG_RAW },\n"
            "         };\n"
            "         ID3D12Device1_CreateUnorderedAccessView(device->dev, NULL, NULL, &uav, view_handle);\n"
            "      } else {\n"
            "         D3D12_SHADER_RESOURCE_VIEW_DESC srv = {\n"
            "            .Format = DXGI_FORMAT_R32_TYPELESS,\n"
            "            .ViewDimension = D3D12_SRV_DIMENSION_BUFFER,\n"
            "            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,\n"
            "            .Buffer = { .Flags = D3D12_BUFFER_SRV_FLAG_RAW },\n"
            "         };\n"
            "         ID3D12Device1_CreateShaderResourceView(device->dev, NULL, &srv, view_handle);\n"
            "      }\n"
            "      return;\n"
            "   }\n\n"
            "   VkDeviceSize size =",
        ),
        (
            "   switch (type) {\n"
            "   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:\n"
            "      map[desc_offset].texture_idx = iview->uav_bindless_slot;",
            "   if (!iview) {\n"
            "      map[desc_offset].texture_idx = 0;\n"
            "      return;\n"
            "   }\n"
            "   switch (type) {\n"
            "   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:\n"
            "      map[desc_offset].texture_idx = iview->uav_bindless_slot;",
        ),
        (
            "   switch (type) {\n"
            "   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:\n"
            "      map[desc_offset].texture_idx = bview->srv_bindless_slot;",
            "   if (!bview) {\n"
            "      map[desc_offset].texture_idx = 0;\n"
            "      return;\n"
            "   }\n"
            "   switch (type) {\n"
            "   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:\n"
            "      map[desc_offset].texture_idx = bview->srv_bindless_slot;",
        ),
        (
            "   dzn_buffer_get_bindless_buffer_descriptor(device, info, &map[desc_offset]);",
            "   if (!info->buffer) {\n"
            "      map[desc_offset].buffer_idx = 0;\n"
            "      return;\n"
            "   }\n"
            "   dzn_buffer_get_bindless_buffer_descriptor(device, info, &map[desc_offset]);",
        ),
        (
            "         if (iview)\n"
            "            dzn_descriptor_set_ptr_write_image_view_desc(device, pDescriptorWrite->descriptorType,\n"
            "                                                         set, &ptr, cube_as_2darray, iview);",
            "         dzn_descriptor_set_ptr_write_image_view_desc(device, pDescriptorWrite->descriptorType,\n"
            "                                                      set, &ptr, cube_as_2darray, iview);",
        ),
        (
            "         if (iview)\n"
            "            dzn_descriptor_set_ptr_write_image_view_desc(device, pDescriptorWrite->descriptorType,\n"
            "                                                         set, &ptr, cube_as_2darray, iview);",
            "         dzn_descriptor_set_ptr_write_image_view_desc(device, pDescriptorWrite->descriptorType,\n"
            "                                                      set, &ptr, cube_as_2darray, iview);",
        ),
        (
            "         if (desc.buffer)\n"
            "            dzn_descriptor_set_ptr_write_buffer_desc(device, pDescriptorWrite->descriptorType, set, &ptr, &desc);",
            "         dzn_descriptor_set_ptr_write_buffer_desc(device, pDescriptorWrite->descriptorType, set, &ptr, &desc);",
        ),
        (
            "         if (bview)\n"
            "            dzn_descriptor_set_ptr_write_buffer_view_desc(device, pDescriptorWrite->descriptorType,\n"
            "                                                          set, &ptr, bview);",
            "         dzn_descriptor_set_ptr_write_buffer_view_desc(device, pDescriptorWrite->descriptorType,\n"
            "                                                       set, &ptr, bview);",
        ),
    ],
)

patch_once(
    "src/microsoft/spirv_to_dxil/dxil_spirv_nir.c",
    ".DemoteToHelperInvocation = true",
    [
        (
            "   .PhysicalStorageBufferAddresses = true,\n};",
            "   .PhysicalStorageBufferAddresses = true,\n"
            "   .DemoteToHelperInvocation = true,\n"
            "   .VulkanMemoryModel = true,\n"
            "   .VulkanMemoryModelDeviceScope = true,\n"
            "   .WorkgroupMemoryExplicitLayoutKHR = true,\n"
            "   .WorkgroupMemoryExplicitLayout8BitAccessKHR = true,\n"
            "   .WorkgroupMemoryExplicitLayout16BitAccessKHR = true,\n"
            "};",
        ),
    ],
)
PYEOF

    echo "=== [3/4] Building & installing Mesa Dozen into ${PREFIX} ==="
    MESA_BUILD="${BUILD_ROOT}/build"
    if [[ "${GTA4_FORCE_REBUILD_DZN:-0}" == "1" || ! -f "${MESA_BUILD}/build.ninja" ]]; then
        rm -rf "${MESA_BUILD}"
        "${MESON_CMD[@]}" setup "${MESA_BUILD}" "${MESA_SRC}" \
            --prefix="${PREFIX}" \
            --buildtype=release \
            -Dplatforms=x11 \
            -Dvulkan-drivers=microsoft-experimental \
            -Dgallium-drivers= \
            -Dopengl=false \
            -Dglx=disabled \
            -Degl=disabled \
            -Dgbm=disabled \
            -Dllvm=disabled \
            -Dshared-llvm=disabled \
            -Dtools= \
            -Dbuild-tests=false
    fi
    ninja -C "${MESA_BUILD}" -j "$(nproc)"
    "${MESON_CMD[@]}" install -C "${MESA_BUILD}" >/dev/null
else
    echo "[OK] Mesa Dozen already installed at ${PREFIX} (set GTA4_FORCE_REBUILD_DZN=1 to rebuild)"
fi

cat > "${ENV_FILE}" <<EOF
export VK_ICD_FILENAMES="${ICD_JSON}"
export LD_LIBRARY_PATH="/usr/lib/wsl/lib:${LIB_DIR}\${LD_LIBRARY_PATH:+:\${LD_LIBRARY_PATH}}"
export MESA_VK_VERSION_OVERRIDE="1.3"
export dzn_enable_8bit_loads_stores="true"
EOF
chmod +x "${ENV_FILE}"

echo "=== [4/4] Verifying NVIDIA GeForce RTX 4090 Vulkan & DXVK Direct3D9 ==="
# shellcheck source=/dev/null
source "${ENV_FILE}"

VK_SUMMARY="$(vulkaninfo --summary 2>&1)"
echo "${VK_SUMMARY}" | grep -E "deviceName|driverName|driverInfo|apiVersion|deviceType" || true
if ! echo "${VK_SUMMARY}" | grep -q "NVIDIA GeForce RTX 4090"; then
    echo "[ERR] Expected NVIDIA GeForce RTX 4090 in vulkaninfo --summary!" >&2
    exit 1
fi
if echo "${VK_SUMMARY}" | grep -qi "llvmpipe"; then
    echo "[ERR] Detected llvmpipe instead of hardware GPU!" >&2
    exit 1
fi

SELFTEST_OBJ="/tmp/dzn_check_objs"
mkdir -p "${SELFTEST_OBJ}"
SDL_CFLAGS="$(pkg-config --cflags sdl2)"
SDL_LIBS="$(pkg-config --libs sdl2)"

for csrc in \
    runtime/core/mem.c \
    runtime/core/dispatch.c \
    runtime/d3d9_bridge/d3d9_shim.c \
    runtime/d3d9_bridge/d3d9_ctab.c \
    runtime/d3d9_bridge/rp6_glyphs.c; do
    /usr/bin/clang -O2 -DGTA4_ENABLE_DXVK_NATIVE=1 -Wno-macro-redefined \
        -I"${REPO_ROOT}/runtime" -I"${REPO_ROOT}/runtime/core" \
        -I"${REPO_ROOT}/runtime/d3d9_bridge" -I"${REPO_ROOT}/runtime/d3d9_bridge/sal_compat" \
        -I"${REPO_ROOT}/build/deps_x64/dxvk/include/dxvk" \
        -I"${REPO_ROOT}/build/deps_x64/dxvk/include" \
        -I"${REPO_ROOT}/build/deps_x64/zlib-ng/include" \
        ${SDL_CFLAGS} -c "${REPO_ROOT}/${csrc}" -o "${SELFTEST_OBJ}/$(basename "${csrc}").o"
done

for cppsrc in \
    tests/gta4_dxvk_selftest.cpp \
    runtime/d3d9_bridge/d3dx9_math.cpp \
    runtime/d3d9_bridge/d3dx9_c_bridge.cpp \
    runtime/d3d9_bridge/dxvk_backend.cpp; do
    /usr/bin/clang++ -O2 -std=c++20 -DGTA4_ENABLE_DXVK_NATIVE=1 -Wno-macro-redefined \
        -I"${REPO_ROOT}/runtime" -I"${REPO_ROOT}/runtime/core" \
        -I"${REPO_ROOT}/runtime/d3d9_bridge" -I"${REPO_ROOT}/runtime/d3d9_bridge/sal_compat" \
        -I"${REPO_ROOT}/build/deps_x64/dxvk/include/dxvk" \
        -I"${REPO_ROOT}/build/deps_x64/dxvk/include" \
        -I"${REPO_ROOT}/build/deps_x64/DirectXMath/Inc" \
        -I"${REPO_ROOT}/build/deps_x64/zlib-ng/include" \
        ${SDL_CFLAGS} -c "${REPO_ROOT}/${cppsrc}" -o "${SELFTEST_OBJ}/$(basename "${cppsrc}").o"
done

/usr/bin/clang++ \
    "${SELFTEST_OBJ}"/*.o \
    -Wl,-rpath,"${REPO_ROOT}/build/deps_x64/dxvk/lib" \
    -L"${REPO_ROOT}/build/deps_x64/dxvk/lib" -ldxvk_d3d9 \
    -L"${REPO_ROOT}/build/deps_x64/zlib-ng/lib" -lz \
    ${SDL_LIBS} -lm -pthread -ldl \
    -o /tmp/dzn_check

SELFTEST_OUT="$(
    cd "${REPO_ROOT}" && \
    DXVK_LOG_LEVEL=info \
    DXVK_CONFIG="dxvk.enableGraphicsPipelineLibrary = False; dxvk.numCompilerThreads = 3; dxvk.trackPipelineLifetime = True; dxvk.maxMemoryBudget = 3072; d3d9.maxAvailableMemory = 2048; d3d9.deferSurfaceCreation = True; d3d9.maxFrameLatency = 1; d3d9.numBackBuffers = 3; d3d9.customVendorId = 1002" \
    xvfb-run -a /tmp/dzn_check 2>&1
)"
echo "${SELFTEST_OUT}" | grep -E "Found device:|Creating device:|black_tiles=|SELFTEST PASS" || true
if ! echo "${SELFTEST_OUT}" | grep -q "SELFTEST PASS"; then
    echo "${SELFTEST_OUT}" >&2
    echo "[ERR] /tmp/dzn_check failed!" >&2
    exit 1
fi

echo ""
echo "[OK] Hardware GPU Vulkan verified on NVIDIA GeForce RTX 4090!"
echo "     VK_ICD_FILENAMES=${VK_ICD_FILENAMES}"
echo "     LD_LIBRARY_PATH=${LD_LIBRARY_PATH}"
echo "     MESA_VK_VERSION_OVERRIDE=${MESA_VK_VERSION_OVERRIDE}"
echo "     dzn_enable_8bit_loads_stores=${dzn_enable_8bit_loads_stores}"
