/*
 * runtime/d3d9_bridge/d3d9_ctab.h
 *
 * Real Direct3D 9 CTAB shader constant table parser and ID3DXConstantTable
 * COM implementation.
 */
#ifndef GTA4_D3D9_CTAB_H
#define GTA4_D3D9_CTAB_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Create a guest ID3DXConstantTable COM object by parsing DX9 bytecode at pFunction_va.
 * Returns guest COM object VA (or 0 on failure) and writes HRESULT to *out_hr if non-NULL. */
uint32_t gta4_d3d9_ctab_create(uint32_t pFunction_va, uint32_t *out_hr);

/* Print CTAB parser & constant-binding statistics */
void gta4_d3d9_ctab_print_stats(void);

/* Release all CTAB tables & reset global state for clean in-process restart */
void gta4_d3d9_ctab_shutdown(void);

/* Shared device shader constant register file accessors (implemented in d3d9_shim.c) */
void gta4_d3d9_set_shader_const_f(int is_ps, uint32_t start_reg, const float *data, uint32_t vec4_count);
void gta4_d3d9_set_shader_const_i(int is_ps, uint32_t start_reg, const int32_t *data, uint32_t vec4_count);
void gta4_d3d9_set_shader_const_b(int is_ps, uint32_t start_reg, const uint32_t *data, uint32_t count);
void gta4_d3d9_get_shader_const_f(int is_ps, uint32_t start_reg, float *out, uint32_t vec4_count);
void gta4_d3d9_get_shader_const_i(int is_ps, uint32_t start_reg, int32_t *out, uint32_t vec4_count);
void gta4_d3d9_get_shader_const_b(int is_ps, uint32_t start_reg, uint32_t *out, uint32_t count);

/* Compatibility aliases */
#define dw8_d3d9_ctab_create       gta4_d3d9_ctab_create
#define dw8_d3d9_ctab_print_stats  gta4_d3d9_ctab_print_stats
#define dw8_d3d9_ctab_shutdown     gta4_d3d9_ctab_shutdown
#define dw8_d3d9_set_shader_const_f gta4_d3d9_set_shader_const_f
#define dw8_d3d9_set_shader_const_i gta4_d3d9_set_shader_const_i
#define dw8_d3d9_set_shader_const_b gta4_d3d9_set_shader_const_b
#define dw8_d3d9_get_shader_const_f gta4_d3d9_get_shader_const_f
#define dw8_d3d9_get_shader_const_i gta4_d3d9_get_shader_const_i
#define dw8_d3d9_get_shader_const_b gta4_d3d9_get_shader_const_b

#ifdef __cplusplus
}
#endif

#endif /* GTA4_D3D9_CTAB_H */
