/*
 * runtime/core/dispatch.h
 *
 * Central lifted-function dispatcher (Fibonacci-hashed table + configurable 8192/16384-slot per-thread
 * Inline Cache), native override registration, IAT/COM thunk router, and modular
 * 21-DLL shim registration interface.
 */
#ifndef GTA4_RECOMP_DISPATCH_H
#define GTA4_RECOMP_DISPATCH_H

#include <stdint.h>
#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Lifted function table contract (defined by libgta4_lifted_*.a or test stub) */
typedef struct {
    uint32_t       va;
    gta4_lifted_fn fn;
} gta4_func_entry_t;

extern const gta4_func_entry_t g_gta4_lifted_funcs[];
extern const uint32_t          g_gta4_lifted_count;

/* Shim callback type */
typedef void (*gta4_shim_fn)(CPU *c);

/* Calling convention helpers for x86-32 shims */
#define GTA4_ARG(c, n)                 rd32((c)->esp + 4u + 4u * (uint32_t)(n))
#define GTA4_ARG64(c, n)               ((uint64_t)GTA4_ARG((c), (n)) | ((uint64_t)GTA4_ARG((c), (n) + 1u) << 32))
#define GTA4_RET_STDCALL(c, nargs, v)  do { (c)->eax = (uint32_t)(v); (c)->esp += 4u + 4u * (uint32_t)(nargs); } while (0)
#define GTA4_RET_STDCALL_VOID(c, n)    do { (c)->esp += 4u + 4u * (uint32_t)(n); } while (0)
#define GTA4_RET_CDECL(c, v)           do { (c)->eax = (uint32_t)(v); (c)->esp += 4u; } while (0)
#define GTA4_RET_CDECL_VOID(c)         do { (c)->esp += 4u; } while (0)
#define GTA4_RET_THISCALL(c, nargs, v) do { (c)->eax = (uint32_t)(v); (c)->esp += 4u + 4u * (uint32_t)(nargs); } while (0)

/* Compatibility aliases */
#define DW8_ARG                 GTA4_ARG
#define DW8_ARG64               GTA4_ARG64
#define DW8_RET_STDCALL         GTA4_RET_STDCALL
#define DW8_RET_STDCALL_VOID    GTA4_RET_STDCALL_VOID
#define DW8_RET_CDECL           GTA4_RET_CDECL
#define DW8_RET_CDECL_VOID      GTA4_RET_CDECL_VOID
#define DW8_RET_THISCALL        GTA4_RET_THISCALL

/* Dispatcher initialization & teardown */
int      gta4_dispatch_init(void);
void     gta4_dispatch_shutdown(void);
void     gta4_dispatch_set_trace(int enabled);
void     gta4_pgo_flush_profile(void);
uint32_t gta4_dispatch_get_ic_slots(void);

/* Native override & lifted lookup APIs */
int            gta4_dispatch_register_override(uint32_t va, gta4_lifted_fn fn);
gta4_lifted_fn gta4_dispatch_lookup(uint32_t va);
void           gta4_dispatch_invalidate_ic(CPU *c);

/*
 * Link-time ABI mismatch guard wrappers:
 * Any consumer TU invoking gta4_dispatch_init(), gta4_dispatch_get_ic_slots(),
 * or gta4_dispatch_invalidate_ic() binds directly to GTA4_ABI_IC_SENTINEL_SYM
 * (gta4_abi_ic_slots_8192 or gta4_abi_ic_slots_16384) defined in dispatch.c,
 * while standalone TUs that do not link dispatch.c incur zero undefined refs.
 */
static inline int _gta4_dispatch_init_abi_guard(void) {
    return (GTA4_ABI_IC_SENTINEL_SYM == (uint32_t)GTA4_CPU_IC_SIZE)
               ? gta4_dispatch_init()
               : -1;
}

static inline uint32_t _gta4_dispatch_get_ic_slots_abi_guard(void) {
    return (GTA4_ABI_IC_SENTINEL_SYM == (uint32_t)GTA4_CPU_IC_SIZE)
               ? gta4_dispatch_get_ic_slots()
               : 0u;
}

static inline void _gta4_dispatch_invalidate_ic_abi_guard(CPU *c) {
    if (GTA4_ABI_IC_SENTINEL_SYM == (uint32_t)GTA4_CPU_IC_SIZE) {
        gta4_dispatch_invalidate_ic(c);
    }
}

#if !defined(GTA4_DISPATCH_C)
#define gta4_dispatch_init() _gta4_dispatch_init_abi_guard()
#define gta4_dispatch_get_ic_slots() _gta4_dispatch_get_ic_slots_abi_guard()
#define gta4_dispatch_invalidate_ic(c) _gta4_dispatch_invalidate_ic_abi_guard(c)
#endif

/* Direct-callable native CRT overrides (defined in dispatch.c) */
void gta4_crt_native_memmove(CPU *c);
void gta4_crt_native_memset(CPU *c);

/* Import shim registration & resolution */
uint32_t gta4_register_import(const char *dll, const char *name, gta4_shim_fn fn);
int      gta4_resolve_import(const char *dll, const char *name, uint32_t *out_thunk_va);
uint32_t gta4_lookup_proc_address(const char *dll, const char *name);

/* COM method thunk registration (returns synthetic VA in 0x0E100000..0x0E17FFFF) */
uint32_t gta4_register_com_method(const char *iface_name, const char *method_name, gta4_shim_fn fn);

/* Helper to build a guest COM vtable in the COM arena */
uint32_t gta4_com_build_vtable(const char *iface_name, const char *const *method_names,
                               const gta4_shim_fn *fns, uint32_t count);

/* Diagnostic helpers */
GTA4_COLD void gta4_dump_cpu(const CPU *c, const char *reason, uint32_t target_va);
GTA4_COLD void gta4_dispatch_dump_breadcrumbs(void *file_ptr);
void gta4_dispatch_dump_crash_info(int fd, const CPU *c);

/* Master registration entry point (registers all 21 DLLs / 329 imports & hooks) */
void gta4_register_all_shims(void);

/* Modular subsystem shim registration hooks */
void gta4_register_kernel32_shims(void);
void gta4_register_user32_gdi32_shims(void);
void gta4_register_advapi32_shell32_winmm_ole32_shims(void);
void gta4_register_crypt32_wintrust_shims(void);
void gta4_register_ws2_32_shims(void);
void gta4_register_misc_win32_shims(void); /* VERSION, PSAPI, POWRPROF, RPCRT4, SHLWAPI, OLEAUT32 */
void gta4_register_d3d9_shims(void);
void gta4_register_dinput8_shims(void);
void gta4_register_dsound_shims(void);
void gta4_register_media_shims(void);      /* binkw32 + WMVCore */
void gta4_register_steam_rgsc_shims(void);
void gta4_register_vcomp_shims(void);
void gta4_register_native_overrides(void);
void gta4_register_rage_fixes(void);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_RECOMP_DISPATCH_H */
