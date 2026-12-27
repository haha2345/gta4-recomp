# cmake/gta4_strong_lifted_syms.cmake
#
# Single Source of Truth (SSOT) for anchoring all 120 AOT native-override
# fallback symbols (`L_*_orig`, including `L_012AC1E0_orig`) plus all 39
# direct-called `L_*` guest symbols referenced from `runtime/` and lifted tests.
#
# Emits `-Wl,-u,_L_*` on APPLE (Mach-O ld64) and `-Wl,-u,L_*` on ANDROID / ELF
# (`ld.lld`), preserving ThinLTO `--gc-sections` / `-dead_strip` dead-code
# elimination without `--whole-archive`.
#
# IMPORTANT: Attach ONLY to lifted targets (`gta4_host`, `gta4_neon_override_test`,
# and Android `gta4recomp` when `GTA4_LINK_LIFTED_ARCHIVE` is ON). Never attach
# to non-lifted host unit tests (`smoke_test`, `d3d9_api_telem_test`,
# `gta4_metal_selftest`), which keep `-Wl,-U,_L_*` weak stubs.

include_guard(GLOBAL)

set(GTA4_STRONG_LIFTED_ORIG_SYMS
    L_00D9BA60_orig
    L_00D9E020_orig
    L_00D9E1A0_orig
    L_00D9F5D0_orig
    L_00DAA2F0_orig
    L_00DAA380_orig
    L_00DAA540_orig
    L_00DABA40_orig
    L_00DB1970_orig
    L_00DB20D0_orig
    L_00DB25B0_orig
    L_00DB55C0_orig
    L_00DBC480_orig
    L_00DBC6A0_orig
    L_00DC07F0_orig
    L_00DC0BF0_orig
    L_00DC0CD0_orig
    L_00DC1E40_orig
    L_00DC2820_orig
    L_00DC2A40_orig
    L_00DC2AF0_orig
    L_00DC7170_orig
    L_00DC72B0_orig
    L_00DC73E0_orig
    L_00DC7C40_orig
    L_00DD4C50_orig
    L_00DF6BE0_orig
    L_00F3DB20_orig
    L_00F95C10_orig
    L_00FC7000_orig
    L_00FC71F0_orig
    L_00FC7660_orig
    L_00FC7870_orig
    L_00FCAA40_orig
    L_00FCAFD0_orig
    L_00FCB8B0_orig
    L_00FD5180_orig
    L_00FD6E50_orig
    L_010008D0_orig
    L_010012E0_orig
    L_010086C0_orig
    L_010086E0_orig
    L_010088A0_orig
    L_010089B0_orig
    L_0101FE90_orig
    L_01028950_orig
    L_010334F0_orig
    L_010BFF30_orig
    L_010C2B60_orig
    L_01153270_orig
    L_01184450_orig
    L_01199040_orig
    L_011FD0A0_orig
    L_012096C0_orig
    L_01212AC0_orig
    L_01213BD0_orig
    L_01213F30_orig
    L_01216B50_orig
    L_0121B280_orig
    L_0121FC40_orig
    L_01225A00_orig
    L_01227440_orig
    L_01228280_orig
    L_01236EB0_orig
    L_01238120_orig
    L_01238230_orig
    L_0123DB80_orig
    L_0123F600_orig
    L_012402B0_orig
    L_01241830_orig
    L_01241F50_orig
    L_01242A50_orig
    L_01268F70_orig
    L_012A00A0_orig
    L_012ABDE0_orig
    L_012AC1E0_orig
    L_012AC6C0_orig
    L_012AC7C0_orig
    L_012AF0F0_orig
    L_012AF920_orig
    L_012B1140_orig
    L_012B2BB0_orig
    L_012B5290_orig
    L_012B8AC0_orig
    L_012BBB50_orig
    L_012BD2D0_orig
    L_012BE2A0_orig
    L_012E2080_orig
    L_012E3A90_orig
    L_01352710_orig
    L_013C2530_orig
    L_0146BA40_orig
    L_014743A0_orig
    L_01475CB0_orig
    L_01475D70_orig
    L_014767A0_orig
    L_014777F0_orig
    L_01477990_orig
    L_01478680_orig
    L_01479260_orig
    L_01479400_orig
    L_0147E600_orig
    L_01483640_orig
    L_01491AB0_orig
    L_01492D30_orig
    L_014934E0_orig
    L_01493D30_orig
    L_014E58E0_orig
    L_014E9420_orig
    L_014E9690_orig
    L_01583280_orig
    L_01617B00_orig
    L_016E18D0_orig
    L_016F8730_orig
    L_016F8BC0_orig
    L_01706C10_orig
    L_01707130_orig
    L_01740220_orig
    L_01740450_orig
    L_0178A7D5_orig
)

list(LENGTH GTA4_STRONG_LIFTED_ORIG_SYMS _gta4_orig_len)
if(NOT _gta4_orig_len EQUAL 120)
    message(FATAL_ERROR "gta4_strong_lifted_syms.cmake expected exactly 120 L_*_orig symbols, got ${_gta4_orig_len}")
endif()
unset(_gta4_orig_len)

set(GTA4_STRONG_LIFTED_DIRECT_SYMS
    L_00D936A0
    L_00D965E0
    L_00D9CE60
    L_00DBEBE0
    L_00DEDF60
    L_0112C940
    L_01198FA0
    L_011A80C0
    L_011A8530
    L_011FCBE0
    L_011FCCD0
    L_011FCEA0
    L_011FD070
    L_012214F0
    L_01236DA0
    L_01238020
    L_01238340
    L_012384A0
    L_01238550
    L_0123B680
    L_0123BC70
    L_01240900
    L_01240C80
    L_01290780
    L_012AC150
    L_012E2080
    L_012E3A90
    L_01352F50
    L_0139D720
    L_0141E5F0
    L_01472520
    L_01493B40
    L_0159A800
    L_01617010
    L_01617F40
    L_01744F00
    L_017894F9
    L_01789E88
    L_0178B24D
)

set(GTA4_STRONG_LIFTED_LINK_OPTIONS "")
foreach(_gta4_sym IN LISTS GTA4_STRONG_LIFTED_ORIG_SYMS GTA4_STRONG_LIFTED_DIRECT_SYMS)
    if(APPLE)
        list(APPEND GTA4_STRONG_LIFTED_LINK_OPTIONS "-Wl,-u,_${_gta4_sym}")
    else()
        list(APPEND GTA4_STRONG_LIFTED_LINK_OPTIONS "-Wl,-u,${_gta4_sym}")
    endif()
endforeach()
unset(_gta4_sym)

function(gta4_target_link_strong_lifted_syms target_name)
    target_link_options(${target_name} PRIVATE ${GTA4_STRONG_LIFTED_LINK_OPTIONS})
endfunction()
