/*
 * runtime/core/cpu_fpu_ext.h
 *
 * Extended x87 FPU, BCD, and indirect-jump helpers for gta4-recomp lifted C
 * translation units. Kept separate from runtime/core/cpu.h so lifted chunks
 * can evolve independently of the shared core CPU header.
 */
#ifndef GTA4_RECOMP_CPU_FPU_EXT_H
#define GTA4_RECOMP_CPU_FPU_EXT_H

#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * x87 FXAM: examine ST(0) and update FPU status word condition codes:
 *   C3 = bit 14 (0x4000)
 *   C2 = bit 10 (0x0400)
 *   C1 = bit  9 (0x0200) -> sign bit of ST(0)
 *   C0 = bit  8 (0x0100)
 */
static inline void op_fxam(CPU * __restrict c) {
    double v = *fst(c, 0);
    uint32_t sw = c->fpu_sw & ~0x4700u;
    if (signbit(v)) {
        sw |= 0x0200u; /* C1 = sign */
    }
    switch (fpclassify(v)) {
        case FP_NAN:       sw |= 0x0100u; break; /* C3=0, C2=0, C0=1 */
        case FP_INFINITE:  sw |= 0x0500u; break; /* C3=0, C2=1, C0=1 */
        case FP_ZERO:      sw |= 0x4000u; break; /* C3=1, C2=0, C0=0 */
        case FP_SUBNORMAL: sw |= 0x4400u; break; /* C3=1, C2=1, C0=0 */
        default:           sw |= 0x0400u; break; /* FP_NORMAL: C3=0, C2=1, C0=0 */
    }
    c->fpu_sw = sw;
}

/* x86 AAA: ASCII adjust AL after addition. */
static inline void op_aaa(CPU * __restrict c) {
    uint8_t al = R8L(c->eax);
    if ((al & 0x0Fu) > 9u || c->af) {
        SET16(c->eax, (uint16_t)(R16(c->eax) + 0x0106u));
        c->af = 1u;
        c->cf = 1u;
    } else {
        c->af = 0u;
        c->cf = 0u;
    }
    SET8L(c->eax, R8L(c->eax) & 0x0Fu);
}

/*
 * x87 FNSAVE / FRSTOR (32-bit protected mode, 108-byte state image):
 *   +0  (4B): FCW (low 16 bits)
 *   +4  (4B): FSW (low 16 bits, bits 11..13 = TOP)
 *   +8  (4B): FTW (low 16 bits)
 *   +12..+24: FIP, FCS/FOP, FDP, FDS (16 bytes)
 *   +28..+107 (80B): ST(0)..ST(7) as 80-bit extended doubles
 */
static inline void _gta4_op_fnsave(uint8_t * __restrict m, CPU * __restrict c, uint32_t addr) {
    uint32_t sw = (c->fpu_sw & ~0x3800u) | (((uint32_t)c->fpu_top & 7u) << 11);
    _gta4_wr32(m, addr + 0u,  (uint32_t)cpu_get_fcw(c));
    _gta4_wr32(m, addr + 4u,  sw);
    _gta4_wr32(m, addr + 8u,  0u);
    _gta4_wr32(m, addr + 12u, 0u);
    _gta4_wr32(m, addr + 16u, 0u);
    _gta4_wr32(m, addr + 20u, 0u);
    _gta4_wr32(m, addr + 24u, 0u);
    for (uint32_t i = 0; i < 8u; ++i) {
        _gta4_wrf80(m, addr + 28u + i * 10u, c->st[(c->fpu_top + (int)i) & 7]);
    }
    cpu_set_fcw(c, 0x027Fu);
    c->fpu_sw = 0u;
    c->fpu_top = 0;
}

static inline void _gta4_op_frstor(uint8_t * __restrict m, CPU * __restrict c, uint32_t addr) {
    uint16_t cw = _gta4_rd16(m, addr + 0u);
    uint16_t sw = _gta4_rd16(m, addr + 4u);
    (void)_gta4_rd16(m, addr + 8u);
    cpu_set_fcw(c, cw);
    c->fpu_top = (int)((sw >> 11) & 7u);
    c->fpu_sw = (uint32_t)sw;
    for (uint32_t i = 0; i < 8u; ++i) {
        c->st[(c->fpu_top + (int)i) & 7] = _gta4_rdf80(m, addr + 28u + i * 10u);
    }
}

static inline void op_fnsave(CPU * __restrict c, uint32_t addr) {
    _gta4_op_fnsave(g_gta4_mem_base, c, addr);
}

static inline void op_frstor(CPU * __restrict c, uint32_t addr) {
    _gta4_op_frstor(g_gta4_mem_base, c, addr);
}

#ifdef GTA4_USE_LOCAL_MEM
#define op_fnsave(c, addr) _gta4_op_fnsave(_gta4_m, (c), (addr))
#define op_frstor(c, addr) _gta4_op_frstor(_gta4_m, (c), (addr))
#elif defined(DW8_USE_LOCAL_MEM)
#define op_fnsave(c, addr) _gta4_op_fnsave(_dw8_m, (c), (addr))
#define op_frstor(c, addr) _gta4_op_frstor(_dw8_m, (c), (addr))
#endif

#ifdef __cplusplus
}
#endif

#endif /* GTA4_RECOMP_CPU_FPU_EXT_H */
