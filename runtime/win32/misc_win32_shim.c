/*
 * runtime/win32/misc_win32_shim.c
 *
 * Clean-room shims for:
 *   - ADVAPI32.dll (6 imports)
 *   - SHELL32.dll  (4 imports + redirected save dir)
 *   - WINMM.dll    (9 imports: delegates to gta4_register_winmm_audio_shims when linked)
 *   - ole32.dll    (6 imports + WbemLocator "Adreno (TM) 840" + COM delegation hooks)
 *   - VERSION.dll  (5 imports -> 1.2.0.59)
 *   - PSAPI.DLL    (2 imports)
 *   - POWRPROF.dll (1 import)
 *   - RPCRT4.dll   (1 import)
 *   - SHLWAPI.dll  (4 imports)
 *   - OLEAUT32.dll (5 ordinals #2,#6,#7,#8,#9)
 *   - vcomp        (OpenMP/concurrency dynamic stubs)
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "win32_common.h"
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Optional audio subsystem hooks (resolved when runtime/audio/ is linked) */
#ifdef __APPLE__
__attribute__((weak)) void gta4_register_winmm_audio_shims(void) {}
__attribute__((weak)) uint32_t gta4_dsound_create_com_instance(const uint8_t *riid_bytes) {
    (void)riid_bytes;
    return 0u;
}
__attribute__((weak)) uint32_t gta4_wmvcore_create_reader(int sync_mode) {
    (void)sync_mode;
    return 0u;
}
#else
__attribute__((weak)) extern void gta4_register_winmm_audio_shims(void);
__attribute__((weak)) extern uint32_t gta4_dsound_create_com_instance(const uint8_t *riid_bytes);
__attribute__((weak)) extern uint32_t gta4_wmvcore_create_reader(int sync_mode);
#endif

/* ============================================================================
 * ADVAPI32.dll (6 imports) - in-memory registry store + CryptAcquireContextA
 * ============================================================================ */
#define GTA4_MAX_REG_VALS 128

typedef struct {
    int      used;
    char     name[128];
    uint32_t type;
    uint8_t  data[256];
    uint32_t size;
} reg_val_t;

static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static reg_val_t       g_reg_vals[GTA4_MAX_REG_VALS];
static uint32_t        g_next_hkey = 0x00400010u;
static int             g_reg_defaults_inited = 0;

static void reg_upsert_dword(const char *name, uint32_t val, int overwrite) {
    int free_slot = -1;
    for (int i = 0; i < GTA4_MAX_REG_VALS; ++i) {
        if (g_reg_vals[i].used && strcasecmp(g_reg_vals[i].name, name) == 0) {
            if (!overwrite) return;
            g_reg_vals[i].type = 4u;
            g_reg_vals[i].size = 4u;
            memcpy(g_reg_vals[i].data, &val, 4u);
            return;
        }
        if (free_slot < 0 && !g_reg_vals[i].used) free_slot = i;
    }
    if (free_slot >= 0) {
        g_reg_vals[free_slot].used = 1;
        snprintf(g_reg_vals[free_slot].name, sizeof(g_reg_vals[free_slot].name), "%s", name);
        g_reg_vals[free_slot].type = 4u;
        g_reg_vals[free_slot].size = 4u;
        memcpy(g_reg_vals[free_slot].data, &val, 4u);
    }
}

static char *trim_ws(char *s) {
    while (*s && isspace((unsigned char)*s)) ++s;
    size_t len = strlen(s);
    while (len > 0u && isspace((unsigned char)s[len - 1u])) s[--len] = '\0';
    return s;
}

static void reg_load_config_ini(const char *ini_path) {
    if (!ini_path || !ini_path[0]) return;
    FILE *fp = fopen(ini_path, "r");
    if (!fp) return;
    char line[512];
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *p = trim_ws(line);
        if (!p[0] || p[0] == '#' || p[0] == ';' || p[0] == '[') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim_ws(p);
        char *val_str = trim_ws(eq + 1);
        if (!key[0] || !val_str[0]) continue;
        char *endptr = NULL;
        unsigned long parsed = strtoul(val_str, &endptr, 0);
        if (endptr != val_str) reg_upsert_dword(key, (uint32_t)parsed, 1);
    }
    fclose(fp);
}

static void reg_ensure_defaults(void) {
    if (g_reg_defaults_inited) return;
    g_reg_defaults_inited = 1;
    reg_upsert_dword("InstallComplete", 1u, 0);
    reg_upsert_dword("Language", 1033u, 0);
    reg_upsert_dword("DLC Ready", 1u, 0);
    reg_load_config_ini(getenv("GTA4_CONFIG_INI"));
}

void gta4_reg_reload_config_ini(void) {
    pthread_mutex_lock(&g_reg_lock);
    reg_ensure_defaults();
    reg_load_config_ini(getenv("GTA4_CONFIG_INI"));
    pthread_mutex_unlock(&g_reg_lock);
}

static void adv_RegOpenKeyExA(CPU *c) {
    char sub[256] = "";
    if (GTA4_ARG(c, 1)) gta4_read_cstr(GTA4_ARG(c, 1), sub, sizeof(sub));
    uint32_t phk = GTA4_ARG(c, 4);
    pthread_mutex_lock(&g_reg_lock);
    reg_ensure_defaults();
    uint32_t hk = g_next_hkey++;
    pthread_mutex_unlock(&g_reg_lock);
    if (phk) wr32(phk, hk);
    const char *tr = getenv("GTA4_TRACE_FILES");
    if (tr && tr[0] == '1') fprintf(stderr, "[HLE] RegOpenKeyExA(0x%08X, '%s') -> 0x%08X\n", GTA4_ARG(c, 0), sub, hk);
    GTA4_RET_STDCALL(c, 5, GTA4_ERROR_SUCCESS);
}

static void adv_RegOpenKeyA(CPU *c) {
    char sub[256] = "";
    if (GTA4_ARG(c, 1)) gta4_read_cstr(GTA4_ARG(c, 1), sub, sizeof(sub));
    uint32_t phk = GTA4_ARG(c, 2);
    pthread_mutex_lock(&g_reg_lock);
    reg_ensure_defaults();
    uint32_t hk = g_next_hkey++;
    pthread_mutex_unlock(&g_reg_lock);
    if (phk) wr32(phk, hk);
    const char *tr = getenv("GTA4_TRACE_FILES");
    if (tr && tr[0] == '1') fprintf(stderr, "[HLE] RegOpenKeyA(0x%08X, '%s') -> 0x%08X\n", GTA4_ARG(c, 0), sub, hk);
    GTA4_RET_STDCALL(c, 3, GTA4_ERROR_SUCCESS);
}

static void adv_RegCloseKey(CPU *c) {
    GTA4_RET_STDCALL(c, 1, GTA4_ERROR_SUCCESS);
}

static void adv_RegEnumKeyA(CPU *c) {
    GTA4_RET_STDCALL(c, 4, GTA4_ERROR_NO_MORE_ITEMS);
}

static void adv_RegQueryValueExA(CPU *c) {
    char vname[128];
    gta4_read_cstr(GTA4_ARG(c, 1), vname, sizeof(vname));
    uint32_t type_va = GTA4_ARG(c, 3);
    uint32_t data_va = GTA4_ARG(c, 4);
    uint32_t len_va  = GTA4_ARG(c, 5);

    pthread_mutex_lock(&g_reg_lock);
    reg_ensure_defaults();
    for (int i = 0; i < GTA4_MAX_REG_VALS; ++i) {
        if (g_reg_vals[i].used && strcasecmp(g_reg_vals[i].name, vname) == 0) {
            if (type_va) wr32(type_va, g_reg_vals[i].type);
            uint32_t cap = len_va ? rd32(len_va) : 0u;
            if (len_va) wr32(len_va, g_reg_vals[i].size);
            if (data_va != 0u && cap < g_reg_vals[i].size) {
                pthread_mutex_unlock(&g_reg_lock);
                GTA4_RET_STDCALL(c, 6, GTA4_ERROR_MORE_DATA);
                return;
            }
            if (data_va != 0u && g_reg_vals[i].size > 0u) {
                memcpy(GTA4_PTR(data_va), g_reg_vals[i].data, g_reg_vals[i].size);
            }
            pthread_mutex_unlock(&g_reg_lock);
            GTA4_RET_STDCALL(c, 6, GTA4_ERROR_SUCCESS);
            return;
        }
    }
    pthread_mutex_unlock(&g_reg_lock);
    const char *tr = getenv("GTA4_TRACE_FILES");
    if (tr && tr[0] == '1') fprintf(stderr, "[HLE] RegQueryValueExA(0x%08X, '%s') -> NOT_FOUND\n", GTA4_ARG(c, 0), vname);
    GTA4_RET_STDCALL(c, 6, GTA4_ERROR_FILE_NOT_FOUND);
}

static void adv_CryptAcquireContextA(CPU *c) {
    uint32_t ph_prov = GTA4_ARG(c, 0);
    if (ph_prov) wr32(ph_prov, 0x00450001u);
    GTA4_RET_STDCALL(c, 5, 1u);
}

/* ============================================================================
 * SHELL32.dll (4 imports + redirected save directory)
 * ============================================================================ */
static void mkdir_p(const char *path) {
    if (!path || !path[0]) return;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void resolve_csidl_folder(uint32_t csidl, char *out_dir, size_t cap) {
    char docs_dir[1024];
    gta4_win32_get_docs_dir(docs_dir, sizeof(docs_dir));
    uint32_t folder = csidl & 0xFFu;
    if (folder == 0x1Cu /* CSIDL_LOCAL_APPDATA */ || folder == 0x1Au /* CSIDL_APPDATA */) {
        char local_dir[1040];
        snprintf(local_dir, sizeof(local_dir), "%s/LocalAppData", docs_dir);
        mkdir_p(local_dir);
        snprintf(out_dir, cap, "C:\\Users\\Y700\\AppData\\Local");
    } else {
        snprintf(out_dir, cap, "C:\\Users\\Y700\\Documents");
    }
}

static void sh32_SHGetFolderPathA(CPU *c) {
    uint32_t csidl   = GTA4_ARG(c, 1);
    uint32_t path_va = GTA4_ARG(c, 4);
    char folder_dir[1024];
    resolve_csidl_folder(csidl, folder_dir, sizeof(folder_dir));
    const char *tr = getenv("GTA4_TRACE_FILES");
    if (tr && tr[0] == '1') fprintf(stderr, "[HLE] SHGetFolderPathA(csidl=0x%X) -> '%s'\n", csidl, folder_dir);
    if (path_va) snprintf((char *)GTA4_PTR(path_va), 260, "%s", folder_dir);
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void sh32_SHGetFolderPathW(CPU *c) {
    uint32_t csidl   = GTA4_ARG(c, 1);
    uint32_t path_va = GTA4_ARG(c, 4);
    char folder_dir[1024];
    resolve_csidl_folder(csidl, folder_dir, sizeof(folder_dir));
    const char *tr = getenv("GTA4_TRACE_FILES");
    if (tr && tr[0] == '1') fprintf(stderr, "[HLE] SHGetFolderPathW(csidl=0x%X) -> '%s'\n", csidl, folder_dir);
    if (path_va) (void)gta4_write_wstr_from_utf8(path_va, 260u, folder_dir);
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void sh32_SHCreateDirectoryExA(CPU *c) {
    char wp[1024], hp[1024];
    gta4_read_cstr(GTA4_ARG(c, 1), wp, sizeof(wp));
    gta4_win32_resolve_path(wp, hp, sizeof(hp), 1);
    mkdir_p(hp);
    GTA4_RET_STDCALL(c, 3, GTA4_ERROR_SUCCESS);
}

static void sh32_ShellExecuteA(CPU *c) {
    char op[64] = "", file[256] = "";
    if (GTA4_ARG(c, 1)) gta4_read_cstr(GTA4_ARG(c, 1), op, sizeof(op));
    if (GTA4_ARG(c, 2)) gta4_read_cstr(GTA4_ARG(c, 2), file, sizeof(file));
    fprintf(stderr, "[shell32] ShellExecuteA(op=\"%s\", file=\"%s\") -> offline no-op (42)\n", op, file);
    GTA4_RET_STDCALL(c, 6, 42u); /* > 32 indicates success */
}

/* ============================================================================
 * WINMM.dll (9 imports: fallback stubs overridden by gta4_register_winmm_audio_shims)
 * ============================================================================ */
static uint32_t g_next_waveout = 0x00440001u;

static void winmm_fb_timeGetTime(CPU *c)          { GTA4_RET_STDCALL(c, 0, (uint32_t)gta4_monotonic_ms()); }
static void winmm_fb_timeBeginPeriod(CPU *c)      { GTA4_RET_STDCALL(c, 1, 0u); }
static void winmm_fb_timeEndPeriod(CPU *c)        { GTA4_RET_STDCALL(c, 1, 0u); }
static void winmm_fb_waveOutOpen(CPU *c) {
    uint32_t phwo = GTA4_ARG(c, 0);
    if (phwo) wr32(phwo, g_next_waveout++);
    GTA4_RET_STDCALL(c, 6, 0u);
}
static void winmm_fb_waveOutPrepareHeader(CPU *c){ GTA4_RET_STDCALL(c, 3, 0u); }
static void winmm_fb_waveOutWrite(CPU *c) {
    uint32_t pwh = GTA4_ARG(c, 1);
    if (pwh) {
        uint32_t flags = rd32(pwh + 16u);
        wr32(pwh + 16u, flags | 0x00000001u); /* WHDR_DONE */
    }
    GTA4_RET_STDCALL(c, 3, 0u);
}
static void winmm_fb_waveOutReset(CPU *c)         { GTA4_RET_STDCALL(c, 1, 0u); }
static void winmm_fb_waveOutClose(CPU *c)         { GTA4_RET_STDCALL(c, 1, 0u); }
static void winmm_fb_waveOutSetVolume(CPU *c)     { GTA4_RET_STDCALL(c, 2, 0u); }

/* ============================================================================
 * OLEAUT32.dll (5 ordinals: #2 SysAllocString, #6 SysFreeString,
 *               #7 SysStringLen, #8 VariantInit, #9 VariantClear)
 * ============================================================================ */
static uint32_t bstr_alloc_from_utf8(const char *utf8) {
    if (!utf8) return 0u;
    size_t max_chars = strlen(utf8) + 1u;
    uint32_t blk = gta4_heap_alloc((uint32_t)(4u + max_chars * 2u), 1);
    if (!blk) return 0u;
    size_t nchars = gta4_write_wstr_from_utf8(blk + 4u, max_chars, utf8);
    wr32(blk, (uint32_t)(nchars * 2u));
    return blk + 4u;
}

static void oleaut_SysAllocString(CPU *c) {
    uint32_t psz_va = GTA4_ARG(c, 0);
    if (!psz_va) { GTA4_RET_STDCALL(c, 1, 0u); return; }
    size_t wlen = 0u;
    while (rd16(psz_va + (uint32_t)(wlen * 2u)) != 0u) wlen++;
    uint32_t blk = gta4_heap_alloc((uint32_t)(4u + (wlen + 1u) * 2u), 1);
    if (!blk) { GTA4_RET_STDCALL(c, 1, 0u); return; }
    wr32(blk, (uint32_t)(wlen * 2u));
    for (size_t i = 0u; i <= wlen; ++i) {
        wr16(blk + 4u + (uint32_t)(i * 2u), rd16(psz_va + (uint32_t)(i * 2u)));
    }
    GTA4_RET_STDCALL(c, 1, blk + 4u);
}

static void oleaut_SysFreeString(CPU *c) {
    uint32_t bstr = GTA4_ARG(c, 0);
    if (bstr >= 0x10004u) (void)gta4_heap_free(bstr - 4u);
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void oleaut_SysStringLen(CPU *c) {
    uint32_t bstr = GTA4_ARG(c, 0);
    uint32_t chars = (bstr >= 0x10004u) ? (rd32(bstr - 4u) / 2u) : 0u;
    GTA4_RET_STDCALL(c, 1, chars);
}

static void oleaut_VariantInit(CPU *c) {
    uint32_t pvarg = GTA4_ARG(c, 0);
    if (pvarg) memset(GTA4_PTR(pvarg), 0, 16);
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void oleaut_VariantClear(CPU *c) {
    uint32_t pvarg = GTA4_ARG(c, 0);
    if (pvarg) {
        uint16_t vt = rd16(pvarg);
        if (vt == 8u) { /* VT_BSTR */
            uint32_t bstr = rd32(pvarg + 8u);
            if (bstr >= 0x10004u) (void)gta4_heap_free(bstr - 4u);
        }
        memset(GTA4_PTR(pvarg), 0, 16);
    }
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}

/* ============================================================================
 * ole32.dll (6 imports) + COM Factory Delegation + WbemLocator ("Adreno (TM) 840")
 * ============================================================================ */
#define GTA4_MAX_COM_FACTORIES 16
typedef struct {
    int                 used;
    gta4_guid_t         clsid;
    gta4_com_factory_fn fn;
} com_factory_reg_t;

static pthread_mutex_t     g_com_reg_lock     = PTHREAD_MUTEX_INITIALIZER;
static com_factory_reg_t   g_com_factories[GTA4_MAX_COM_FACTORIES];
static gta4_com_factory_fn g_com_fallback_fn  = NULL;

int gta4_ole32_register_com_factory(const gta4_guid_t *clsid, gta4_com_factory_fn factory) {
    if (!clsid || !factory) return -1;
    pthread_mutex_lock(&g_com_reg_lock);
    for (int i = 0; i < GTA4_MAX_COM_FACTORIES; ++i) {
        if (g_com_factories[i].used && gta4_guid_eq(&g_com_factories[i].clsid, clsid)) {
            g_com_factories[i].fn = factory;
            pthread_mutex_unlock(&g_com_reg_lock);
            return 0;
        }
    }
    for (int i = 0; i < GTA4_MAX_COM_FACTORIES; ++i) {
        if (!g_com_factories[i].used) {
            g_com_factories[i].used  = 1;
            g_com_factories[i].clsid = *clsid;
            g_com_factories[i].fn    = factory;
            pthread_mutex_unlock(&g_com_reg_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_com_reg_lock);
    return -1;
}

void gta4_ole32_set_com_fallback_hook(gta4_com_factory_fn fallback) {
    pthread_mutex_lock(&g_com_reg_lock);
    g_com_fallback_fn = fallback;
    pthread_mutex_unlock(&g_com_reg_lock);
}

/* CLSID_WbemLocator: 4590f811-1d3a-11d0-891f-00aa004b2e24 */
static const gta4_guid_t kCLSID_WbemLocator = {
    0x4590f811u, 0x1d3au, 0x11d0u, {0x89, 0x1f, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24}
};
/* CLSID_DirectSound / CLSID_DirectSound8: 47d4d946-62e8-11cf-93bc-444553540000 / 3901cc3f-84b5-4fa4-ba35-aa8172b8a09b */
static const gta4_guid_t kCLSID_DirectSound = {
    0x47d4d946u, 0x62e8u, 0x11cfu, {0x93, 0xbc, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}
};
static const gta4_guid_t kCLSID_DirectSound8 = {
    0x3901cc3fu, 0x84b5u, 0x4fa4u, {0xba, 0x35, 0xaa, 0x81, 0x72, 0xb8, 0xa0, 0x9b}
};
/* CLSID_WMAsfReader: 187463a0-5bb7-11d3-acbe-0080c75e246e */
static const gta4_guid_t kCLSID_WMAsfReader = {
    0x187463a0u, 0x5bb7u, 0x11d3u, {0xac, 0xbe, 0x00, 0x80, 0xc7, 0x5e, 0x24, 0x6e}
};

/* ---- WbemLocator ("Adreno (TM) 840" / "Snapdragon 8 Elite Gen 5") COM objects ---- */
static uint32_t g_wbem_locator_vtbl = 0u;
static uint32_t g_wbem_services_vtbl = 0u;
static uint32_t g_wbem_enum_vtbl = 0u;
static uint32_t g_wbem_classobj_vtbl = 0u;

static void wbem_qi(CPU *c) {
    uint32_t this_va = GTA4_ARG(c, 0);
    uint32_t ppv_va  = GTA4_ARG(c, 2);
    if (ppv_va) wr32(ppv_va, this_va);
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void wbem_addref(CPU *c) {
    uint32_t this_va = GTA4_ARG(c, 0);
    uint32_t rc = rd32(this_va + 4u) + 1u;
    wr32(this_va + 4u, rc);
    GTA4_RET_STDCALL(c, 1, rc);
}
static void wbem_release(CPU *c) {
    uint32_t this_va = GTA4_ARG(c, 0);
    uint32_t rc = rd32(this_va + 4u);
    if (rc > 0u) rc--;
    wr32(this_va + 4u, rc);
    GTA4_RET_STDCALL(c, 1, rc);
}
static void wbem_stub_ok_4(CPU *c) { GTA4_RET_STDCALL(c, 4, GTA4_E_NOTIMPL); }
static void wbem_stub_ok_3(CPU *c) { GTA4_RET_STDCALL(c, 3, GTA4_E_NOTIMPL); }
static void wbem_stub_ok_2(CPU *c) { GTA4_RET_STDCALL(c, 2, GTA4_E_NOTIMPL); }
static void wbem_stub_ok_1(CPU *c) { GTA4_RET_STDCALL(c, 1, GTA4_S_OK); }

static uint32_t wbem_alloc_obj(uint32_t vtbl, uint32_t extra) {
    uint32_t obj = gta4_com_alloc(8u + extra);
    if (obj) {
        wr32(obj + 0u, vtbl);
        wr32(obj + 4u, 1u);
    }
    return obj;
}

static void wbem_classobj_get(CPU *c) {
    uint32_t this_va = GTA4_ARG(c, 0);
    uint32_t name_va = GTA4_ARG(c, 1);
    uint32_t pval_va = GTA4_ARG(c, 3);
    uint32_t ptype   = GTA4_ARG(c, 4);
    uint32_t is_cpu  = rd32(this_va + 8u);

    char prop[128] = "";
    if (name_va) gta4_read_wstr_utf8(name_va, prop, sizeof(prop));
    if (pval_va) memset(GTA4_PTR(pval_va), 0, 16);

    if (strcasecmp(prop, "Name") == 0 || strcasecmp(prop, "Caption") == 0 ||
        strcasecmp(prop, "Description") == 0 || strcasecmp(prop, "VideoProcessor") == 0) {
        const char *val = is_cpu ? "Snapdragon 8 Elite Gen 5" : "Adreno (TM) 840";
        uint32_t bstr = bstr_alloc_from_utf8(val);
        if (pval_va) { wr16(pval_va + 0u, 8u); wr32(pval_va + 8u, bstr); }
        if (ptype) wr32(ptype, 8u);
    } else if (strcasecmp(prop, "AdapterRAM") == 0) {
        if (pval_va) { wr16(pval_va + 0u, 19u); wr32(pval_va + 8u, 0x80000000u); } /* 2048 MiB */
        if (ptype) wr32(ptype, 19u);
    } else if (strcasecmp(prop, "NumberOfCores") == 0 || strcasecmp(prop, "NumberOfLogicalProcessors") == 0) {
        if (pval_va) { wr16(pval_va + 0u, 3u); wr32(pval_va + 8u, 8u); }
        if (ptype) wr32(ptype, 3u);
    } else if (strcasecmp(prop, "MaxClockSpeed") == 0 || strcasecmp(prop, "CurrentClockSpeed") == 0) {
        if (pval_va) { wr16(pval_va + 0u, 3u); wr32(pval_va + 8u, 4608u); }
        if (ptype) wr32(ptype, 3u);
    } else if (strcasecmp(prop, "DriverVersion") == 0) {
        uint32_t bstr = bstr_alloc_from_utf8("25.3.0");
        if (pval_va) { wr16(pval_va + 0u, 8u); wr32(pval_va + 8u, bstr); }
        if (ptype) wr32(ptype, 8u);
    } else {
        uint32_t bstr = bstr_alloc_from_utf8(is_cpu ? "Snapdragon 8 Elite Gen 5" : "Adreno (TM) 840");
        if (pval_va) { wr16(pval_va + 0u, 8u); wr32(pval_va + 8u, bstr); }
        if (ptype) wr32(ptype, 8u);
    }
    GTA4_RET_STDCALL(c, 6, GTA4_S_OK);
}

static void wbem_enum_reset(CPU *c) {
    uint32_t this_va = GTA4_ARG(c, 0);
    wr32(this_va + 8u, 0u);
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}

static void wbem_enum_next(CPU *c) {
    uint32_t this_va   = GTA4_ARG(c, 0);
    uint32_t ucount    = GTA4_ARG(c, 2);
    uint32_t ap_objs   = GTA4_ARG(c, 3);
    uint32_t pu_ret    = GTA4_ARG(c, 4);
    uint32_t returned  = rd32(this_va + 8u);
    uint32_t is_cpu    = rd32(this_va + 12u);

    if (returned > 0u || ucount == 0u || !ap_objs) {
        if (pu_ret) wr32(pu_ret, 0u);
        GTA4_RET_STDCALL(c, 5, GTA4_S_FALSE);
        return;
    }
    uint32_t cls_obj = wbem_alloc_obj(g_wbem_classobj_vtbl, 4u);
    if (cls_obj) wr32(cls_obj + 8u, is_cpu);
    wr32(ap_objs, cls_obj);
    wr32(this_va + 8u, 1u);
    if (pu_ret) wr32(pu_ret, 1u);
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void wbem_services_exec_query(CPU *c) {
    uint32_t query_va = GTA4_ARG(c, 2);
    uint32_t pp_enum  = GTA4_ARG(c, 5);
    char q[256] = "";
    if (query_va) gta4_read_wstr_utf8(query_va, q, sizeof(q));
    uint32_t is_cpu = (strstr(q, "Processor") != NULL || strstr(q, "PROCESSOR") != NULL) ? 1u : 0u;
    uint32_t eobj = wbem_alloc_obj(g_wbem_enum_vtbl, 8u);
    if (eobj) {
        wr32(eobj + 8u, 0u);
        wr32(eobj + 12u, is_cpu);
    }
    if (pp_enum) wr32(pp_enum, eobj);
    GTA4_RET_STDCALL(c, 6, GTA4_S_OK);
}

static void wbem_services_create_enum(CPU *c) {
    uint32_t filter_va = GTA4_ARG(c, 1);
    uint32_t pp_enum   = GTA4_ARG(c, 4);
    char q[256] = "";
    if (filter_va) gta4_read_wstr_utf8(filter_va, q, sizeof(q));
    uint32_t is_cpu = (strstr(q, "Processor") != NULL || strstr(q, "PROCESSOR") != NULL) ? 1u : 0u;
    uint32_t eobj = wbem_alloc_obj(g_wbem_enum_vtbl, 8u);
    if (eobj) {
        wr32(eobj + 8u, 0u);
        wr32(eobj + 12u, is_cpu);
    }
    if (pp_enum) wr32(pp_enum, eobj);
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void wbem_locator_connect(CPU *c) {
    uint32_t pp_ns = GTA4_ARG(c, 8);
    uint32_t svc = wbem_alloc_obj(g_wbem_services_vtbl, 0u);
    if (pp_ns) wr32(pp_ns, svc);
    GTA4_RET_STDCALL(c, 9, GTA4_S_OK);
}

static uint32_t create_wbem_locator(void) {
    if (!g_wbem_classobj_vtbl) {
        gta4_shim_fn co_fns[8];
        for (int i = 0; i < 8; ++i) co_fns[i] = wbem_stub_ok_2;
        co_fns[0] = wbem_qi; co_fns[1] = wbem_addref; co_fns[2] = wbem_release;
        co_fns[4] = wbem_classobj_get;
        g_wbem_classobj_vtbl = gta4_com_build_vtable("IWbemClassObject", NULL, co_fns, 8u);
    }
    if (!g_wbem_enum_vtbl) {
        gta4_shim_fn en_fns[8] = {
            wbem_qi, wbem_addref, wbem_release, wbem_enum_reset,
            wbem_enum_next, wbem_stub_ok_3, wbem_stub_ok_2, wbem_stub_ok_3
        };
        g_wbem_enum_vtbl = gta4_com_build_vtable("IEnumWbemClassObject", NULL, en_fns, 8u);
    }
    if (!g_wbem_services_vtbl) {
        gta4_shim_fn sv_fns[24];
        for (int i = 0; i < 24; ++i) sv_fns[i] = wbem_stub_ok_4;
        sv_fns[0]  = wbem_qi;
        sv_fns[1]  = wbem_addref;
        sv_fns[2]  = wbem_release;
        sv_fns[18] = wbem_services_create_enum;
        sv_fns[20] = wbem_services_exec_query;
        g_wbem_services_vtbl = gta4_com_build_vtable("IWbemServices", NULL, sv_fns, 24u);
    }
    if (!g_wbem_locator_vtbl) {
        gta4_shim_fn loc_fns[4] = { wbem_qi, wbem_addref, wbem_release, wbem_locator_connect };
        g_wbem_locator_vtbl = gta4_com_build_vtable("IWbemLocator", NULL, loc_fns, 4u);
    }
    (void)wbem_stub_ok_1;
    return wbem_alloc_obj(g_wbem_locator_vtbl, 0u);
}

static void ole_CoInitialize(CPU *c)      { GTA4_RET_STDCALL(c, 1, GTA4_S_OK); }
static void ole_CoInitializeEx(CPU *c)    { GTA4_RET_STDCALL(c, 2, GTA4_S_OK); }
static void ole_CoUninitialize(CPU *c)    { GTA4_RET_STDCALL_VOID(c, 0); }
static void ole_CoSetProxyBlanket(CPU *c) { GTA4_RET_STDCALL(c, 8, GTA4_S_OK); }

static int hex_nibble(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

static int parse_hex_bytes(const char *s, size_t nbytes, uint8_t *out) {
    for (size_t i = 0u; i < nbytes; ++i) {
        int hi = hex_nibble(s[i * 2u]);
        int lo = hex_nibble(s[i * 2u + 1u]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

static void ole_CLSIDFromString(CPU *c) {
    uint32_t lpsz_va   = GTA4_ARG(c, 0);
    uint32_t pclsid_va = GTA4_ARG(c, 1);
    if (!lpsz_va || !pclsid_va) { GTA4_RET_STDCALL(c, 2, GTA4_E_INVALIDARG); return; }

    char s[64] = "";
    gta4_read_wstr_utf8(lpsz_va, s, sizeof(s));
    const char *p = (s[0] == '{') ? (s + 1) : s;
    /* Format: XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX */
    if (strlen(p) < 36u || p[8] != '-' || p[13] != '-' || p[18] != '-' || p[23] != '-') {
        GTA4_RET_STDCALL(c, 2, GTA4_CO_E_CLASSSTRING);
        return;
    }
    uint8_t b1[4], b2[2], b3[2], b4[2], b5[6];
    if (parse_hex_bytes(p + 0,  4, b1) != 0 ||
        parse_hex_bytes(p + 9,  2, b2) != 0 ||
        parse_hex_bytes(p + 14, 2, b3) != 0 ||
        parse_hex_bytes(p + 19, 2, b4) != 0 ||
        parse_hex_bytes(p + 24, 6, b5) != 0) {
        GTA4_RET_STDCALL(c, 2, GTA4_CO_E_CLASSSTRING);
        return;
    }
    uint32_t d1 = ((uint32_t)b1[0] << 24) | ((uint32_t)b1[1] << 16) | ((uint32_t)b1[2] << 8) | b1[3];
    uint16_t d2 = (uint16_t)(((uint16_t)b2[0] << 8) | b2[1]);
    uint16_t d3 = (uint16_t)(((uint16_t)b3[0] << 8) | b3[1]);
    wr32(pclsid_va + 0u, d1);
    wr16(pclsid_va + 4u, d2);
    wr16(pclsid_va + 6u, d3);
    wr8(pclsid_va + 8u,  b4[0]);
    wr8(pclsid_va + 9u,  b4[1]);
    for (int i = 0; i < 6; ++i) wr8(pclsid_va + 10u + (uint32_t)i, b5[i]);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void ole_CoCreateInstance(CPU *c) {
    uint32_t clsid_va = GTA4_ARG(c, 0);
    uint32_t riid_va  = GTA4_ARG(c, 3);
    uint32_t ppv_va   = GTA4_ARG(c, 4);
    if (!clsid_va || !riid_va || !ppv_va) {
        GTA4_RET_STDCALL(c, 5, GTA4_E_POINTER);
        return;
    }

    gta4_guid_t clsid, riid;
    gta4_read_guid(clsid_va, &clsid);
    gta4_read_guid(riid_va, &riid);

    uint32_t obj = 0u;
    pthread_mutex_lock(&g_com_reg_lock);
    for (int i = 0; i < GTA4_MAX_COM_FACTORIES; ++i) {
        if (g_com_factories[i].used && gta4_guid_eq(&g_com_factories[i].clsid, &clsid)) {
            gta4_com_factory_fn fn = g_com_factories[i].fn;
            pthread_mutex_unlock(&g_com_reg_lock);
            obj = fn(&clsid, &riid);
            goto done_lookup;
        }
    }
    gta4_com_factory_fn fb = g_com_fallback_fn;
    pthread_mutex_unlock(&g_com_reg_lock);

    if (gta4_guid_eq(&clsid, &kCLSID_WbemLocator)) {
        obj = create_wbem_locator();
    } else if (gta4_guid_eq(&clsid, &kCLSID_DirectSound) || gta4_guid_eq(&clsid, &kCLSID_DirectSound8)) {
        if (gta4_dsound_create_com_instance) {
            obj = gta4_dsound_create_com_instance((const uint8_t *)GTA4_PTR(riid_va));
        }
    } else if (gta4_guid_eq(&clsid, &kCLSID_WMAsfReader)) {
        if (gta4_wmvcore_create_reader) obj = gta4_wmvcore_create_reader(0);
    }
    if (!obj && fb) obj = fb(&clsid, &riid);

done_lookup:
    if (obj) {
        wr32(ppv_va, obj);
        GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
        return;
    }
    wr32(ppv_va, 0u);
    GTA4_RET_STDCALL(c, 5, GTA4_CLASS_E_CLASSNOTAVAILABLE);
}

/* ============================================================================
 * VERSION.dll (5 imports -> 1.2.0.59)
 * ============================================================================ */
static void ver_GetFileVersionInfoSizeA(CPU *c) {
    uint32_t h_va = GTA4_ARG(c, 1);
    if (h_va) wr32(h_va, 0u);
    GTA4_RET_STDCALL(c, 2, 256u);
}

static void ver_GetFileVersionInfoSizeW(CPU *c) {
    uint32_t h_va = GTA4_ARG(c, 1);
    if (h_va) wr32(h_va, 0u);
    GTA4_RET_STDCALL(c, 2, 256u);
}

static void write_vs_version_block(uint32_t dst_va, uint32_t len) {
    if (!dst_va || len < 64u) return;
    memset(GTA4_PTR(dst_va), 0, len < 256u ? len : 256u);
    /* Embed VS_FIXEDFILEINFO at offset 40, plus "1.2.0.59" string at offset 128 */
    uint32_t ffi = dst_va + 40u;
    wr32(ffi + 0u,  0xFEEF04BDU); /* dwSignature */
    wr32(ffi + 4u,  0x00010000u); /* dwStrucVersion */
    wr32(ffi + 8u,  0x00010002u); /* dwFileVersionMS: 1.2 */
    wr32(ffi + 12u, 0x0000003Bu); /* dwFileVersionLS: 0.59 */
    wr32(ffi + 16u, 0x00010002u); /* dwProductVersionMS: 1.2 */
    wr32(ffi + 20u, 0x0000003Bu); /* dwProductVersionLS: 0.59 */
    wr32(ffi + 24u, 0x0000003Fu); /* dwFileFlagsMask */
    wr32(ffi + 28u, 0u);          /* dwFileFlags */
    wr32(ffi + 32u, 0x00040004u); /* VOS_NT_WINDOWS32 */
    wr32(ffi + 36u, 0x00000001u); /* VFT_APP */
    if (len >= 160u) {
        wr32(dst_va + 100u, 0x04B00409u); /* Lang=0409, CP=04B0 */
        snprintf((char *)GTA4_PTR(dst_va + 128u), 32, "1.2.0.59");
    }
}

static void ver_GetFileVersionInfoA(CPU *c) {
    write_vs_version_block(GTA4_ARG(c, 3), GTA4_ARG(c, 2));
    GTA4_RET_STDCALL(c, 4, 1u);
}

static void ver_GetFileVersionInfoW(CPU *c) {
    write_vs_version_block(GTA4_ARG(c, 3), GTA4_ARG(c, 2));
    GTA4_RET_STDCALL(c, 4, 1u);
}

static void ver_VerQueryValueA(CPU *c) {
    uint32_t block_va = GTA4_ARG(c, 0);
    uint32_t sub_va   = GTA4_ARG(c, 1);
    uint32_t buf_va   = GTA4_ARG(c, 2);
    uint32_t len_va   = GTA4_ARG(c, 3);
    if (!block_va || !buf_va) { GTA4_RET_STDCALL(c, 4, 0u); return; }

    char sub[128] = "";
    if (sub_va) gta4_read_cstr(sub_va, sub, sizeof(sub));

    if (strcmp(sub, "\\") == 0 || sub[0] == '\0') {
        wr32(buf_va, block_va + 40u);
        if (len_va) wr32(len_va, 52u);
        GTA4_RET_STDCALL(c, 4, 1u);
        return;
    }
    if (strcasecmp(sub, "\\VarFileInfo\\Translation") == 0) {
        wr32(buf_va, block_va + 100u);
        if (len_va) wr32(len_va, 4u);
        GTA4_RET_STDCALL(c, 4, 1u);
        return;
    }
    wr32(buf_va, block_va + 128u);
    if (len_va) wr32(len_va, 9u);
    GTA4_RET_STDCALL(c, 4, 1u);
}

/* ============================================================================
 * PSAPI.DLL (2), POWRPROF.dll (1), RPCRT4.dll (1), SHLWAPI.dll (4)
 * ============================================================================ */
static void psapi_EnumProcessModules(CPU *c) {
    uint32_t hmods_va  = GTA4_ARG(c, 1);
    uint32_t cb        = GTA4_ARG(c, 2);
    uint32_t needed_va = GTA4_ARG(c, 3);
    if (hmods_va && cb >= 4u) wr32(hmods_va, GTA4_IMAGE_BASE);
    if (needed_va) wr32(needed_va, 4u);
    GTA4_RET_STDCALL(c, 4, 1u);
}

static void psapi_GetModuleInformation(CPU *c) {
    uint32_t modinfo_va = GTA4_ARG(c, 2);
    uint32_t cb         = GTA4_ARG(c, 3);
    if (!modinfo_va || cb < 12u) { GTA4_RET_STDCALL(c, 4, 0u); return; }
    wr32(modinfo_va + 0u, GTA4_IMAGE_BASE);
    wr32(modinfo_va + 4u, GTA4_IMAGE_SIZE);
    wr32(modinfo_va + 8u, GTA4_ENTRY_POINT_VA);
    GTA4_RET_STDCALL(c, 4, 1u);
}

static void powr_CallNtPowerInformation(CPU *c) {
    uint32_t level   = GTA4_ARG(c, 0);
    uint32_t out_va  = GTA4_ARG(c, 3);
    uint32_t out_len = GTA4_ARG(c, 4);
    if (level == 11u && out_va && out_len >= 24u) { /* ProcessorInformation */
        uint32_t n = out_len / 24u;
        if (n > 8u) n = 8u;
        for (uint32_t i = 0u; i < n; ++i) {
            uint32_t p = out_va + i * 24u;
            wr32(p + 0u,  i);
            wr32(p + 4u,  4608u); /* MaxMhz (SM8850P Oryon Prime) */
            wr32(p + 8u,  4608u); /* CurrentMhz */
            wr32(p + 12u, 4608u); /* MhzLimit */
            wr32(p + 16u, 1u);
            wr32(p + 20u, 0u);
        }
    }
    GTA4_RET_STDCALL(c, 5, 0u); /* STATUS_SUCCESS */
}

static uint32_t g_uuid_seq = 1u;

static void rpc_UuidCreateSequential(CPU *c) {
    uint32_t uuid_va = GTA4_ARG(c, 0);
    if (!uuid_va) { GTA4_RET_STDCALL(c, 1, 87u); return; }
    uint32_t seq = __atomic_fetch_add(&g_uuid_seq, 1u, __ATOMIC_RELAXED);
    uint64_t t   = gta4_monotonic_ms() * 10000ULL + seq;
    wr32(uuid_va + 0u, (uint32_t)(t & 0xFFFFFFFFu));
    wr16(uuid_va + 4u, (uint16_t)((t >> 32) & 0xFFFFu));
    wr16(uuid_va + 6u, (uint16_t)(0x1000u | ((t >> 48) & 0x0FFFu))); /* UUIDv1 */
    wr8(uuid_va + 8u,  0x80u);
    wr8(uuid_va + 9u,  (uint8_t)(seq & 0xFFu));
    wr8(uuid_va + 10u, 0x52u); /* 'R' */
    wr8(uuid_va + 11u, 0x50u); /* 'P' */
    wr8(uuid_va + 12u, 0x36u); /* '6' */
    wr8(uuid_va + 13u, 0x00u);
    wr8(uuid_va + 14u, 0x08u);
    wr8(uuid_va + 15u, 0x55u);
    GTA4_RET_STDCALL(c, 1, 0u); /* RPC_S_OK */
}

static void shlw_PathFileExistsA(CPU *c) {
    char wp[1024], hp[1024];
    gta4_read_cstr(GTA4_ARG(c, 0), wp, sizeof(wp));
    gta4_win32_resolve_path(wp, hp, sizeof(hp), 0);
    struct stat st;
    int exists = (stat(hp, &st) == 0);
    GTA4_RET_STDCALL(c, 1, (uint32_t)exists);
}

static void shlw_PathAppendA(CPU *c) {
    uint32_t path_va = GTA4_ARG(c, 0);
    uint32_t more_va = GTA4_ARG(c, 1);
    if (!path_va || !more_va) { GTA4_RET_STDCALL(c, 2, 0u); return; }
    char p[260], m[260];
    gta4_read_cstr(path_va, p, sizeof(p));
    gta4_read_cstr(more_va, m, sizeof(m));
    const char *mp = m;
    while (*mp == '\\' || *mp == '/') mp++;
    size_t plen = strlen(p);
    if (plen > 0u && p[plen - 1u] != '\\' && p[plen - 1u] != '/' && plen + 1u < sizeof(p)) {
        p[plen++] = '\\';
        p[plen] = '\0';
    }
    snprintf(p + plen, sizeof(p) - plen, "%s", mp);
    memcpy(GTA4_PTR(path_va), p, strlen(p) + 1u);
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void shlw_PathAppendW(CPU *c) {
    uint32_t path_va = GTA4_ARG(c, 0);
    uint32_t more_va = GTA4_ARG(c, 1);
    if (!path_va || !more_va) { GTA4_RET_STDCALL(c, 2, 0u); return; }
    char p[260], m[260], combined[520];
    gta4_read_wstr_utf8(path_va, p, sizeof(p));
    gta4_read_wstr_utf8(more_va, m, sizeof(m));
    const char *mp = m;
    while (*mp == '\\' || *mp == '/') mp++;
    size_t plen = strlen(p);
    if (plen > 0u && p[plen - 1u] != '\\' && p[plen - 1u] != '/' && plen + 1u < sizeof(p)) {
        p[plen++] = '\\';
        p[plen] = '\0';
    }
    snprintf(combined, sizeof(combined), "%s%s", p, mp);
    (void)gta4_write_wstr_from_utf8(path_va, 260u, combined);
    GTA4_RET_STDCALL(c, 2, 1u);
}

static void shlw_PathRemoveFileSpecA(CPU *c) {
    uint32_t path_va = GTA4_ARG(c, 0);
    if (!path_va) { GTA4_RET_STDCALL(c, 1, 0u); return; }
    char p[512];
    gta4_read_cstr(path_va, p, sizeof(p));
    char *s1 = strrchr(p, '\\');
    char *s2 = strrchr(p, '/');
    char *sep = (s2 && (!s1 || s2 > s1)) ? s2 : s1;
    if (!sep) { GTA4_RET_STDCALL(c, 1, 0u); return; }
    if (sep == p || (sep == p + 2 && p[1] == ':')) sep[1] = '\0';
    else *sep = '\0';
    memcpy(GTA4_PTR(path_va), p, strlen(p) + 1u);
    GTA4_RET_STDCALL(c, 1, 1u);
}

void gta4_misc_win32_reset(void) {
    pthread_mutex_lock(&g_reg_lock);
    memset(g_reg_vals, 0, sizeof(g_reg_vals));
    g_next_hkey = 0x00400010u;
    g_reg_defaults_inited = 0;
    pthread_mutex_unlock(&g_reg_lock);
    g_next_waveout       = 0x00440001u;
    g_wbem_locator_vtbl  = 0u;
    g_wbem_services_vtbl = 0u;
    g_wbem_enum_vtbl     = 0u;
    g_wbem_classobj_vtbl = 0u;
}

/* ============================================================================
 * Public Registration Entry Points (dispatch.h contract)
 * ============================================================================ */
void gta4_register_advapi32_shell32_winmm_ole32_shims(void) {
    /* ADVAPI32.dll (6) */
    gta4_register_import("ADVAPI32.dll", "RegOpenKeyExA",        adv_RegOpenKeyExA);
    gta4_register_import("ADVAPI32.dll", "RegOpenKeyA",          adv_RegOpenKeyA);
    gta4_register_import("ADVAPI32.dll", "RegCloseKey",          adv_RegCloseKey);
    gta4_register_import("ADVAPI32.dll", "RegEnumKeyA",          adv_RegEnumKeyA);
    gta4_register_import("ADVAPI32.dll", "RegQueryValueExA",     adv_RegQueryValueExA);
    gta4_register_import("ADVAPI32.dll", "CryptAcquireContextA", adv_CryptAcquireContextA);

    /* SHELL32.dll (4) */
    gta4_register_import("SHELL32.dll", "SHGetFolderPathA",     sh32_SHGetFolderPathA);
    gta4_register_import("SHELL32.dll", "SHGetFolderPathW",     sh32_SHGetFolderPathW);
    gta4_register_import("SHELL32.dll", "SHCreateDirectoryExA", sh32_SHCreateDirectoryExA);
    gta4_register_import("SHELL32.dll", "ShellExecuteA",        sh32_ShellExecuteA);

    /* WINMM.dll (9) - fallback stubs, then delegate to media-input's winmm_audio_shim if linked */
    gta4_register_import("WINMM.dll", "timeGetTime",          winmm_fb_timeGetTime);
    gta4_register_import("WINMM.dll", "timeBeginPeriod",      winmm_fb_timeBeginPeriod);
    gta4_register_import("WINMM.dll", "timeEndPeriod",        winmm_fb_timeEndPeriod);
    gta4_register_import("WINMM.dll", "waveOutOpen",          winmm_fb_waveOutOpen);
    gta4_register_import("WINMM.dll", "waveOutPrepareHeader", winmm_fb_waveOutPrepareHeader);
    gta4_register_import("WINMM.dll", "waveOutWrite",         winmm_fb_waveOutWrite);
    gta4_register_import("WINMM.dll", "waveOutReset",         winmm_fb_waveOutReset);
    gta4_register_import("WINMM.dll", "waveOutClose",         winmm_fb_waveOutClose);
    gta4_register_import("WINMM.dll", "waveOutSetVolume",     winmm_fb_waveOutSetVolume);
    if (gta4_register_winmm_audio_shims) {
        gta4_register_winmm_audio_shims();
    }

    /* ole32.dll (6) */
    gta4_register_import("ole32.dll", "CoInitialize",     ole_CoInitialize);
    gta4_register_import("ole32.dll", "CoInitializeEx",   ole_CoInitializeEx);
    gta4_register_import("ole32.dll", "CoUninitialize",   ole_CoUninitialize);
    gta4_register_import("ole32.dll", "CLSIDFromString",  ole_CLSIDFromString);
    gta4_register_import("ole32.dll", "CoSetProxyBlanket",ole_CoSetProxyBlanket);
    gta4_register_import("ole32.dll", "CoCreateInstance", ole_CoCreateInstance);
}

void gta4_register_misc_win32_shims(void) {
    /* VERSION.dll (5) */
    gta4_register_import("VERSION.dll", "GetFileVersionInfoSizeA", ver_GetFileVersionInfoSizeA);
    gta4_register_import("VERSION.dll", "GetFileVersionInfoSizeW", ver_GetFileVersionInfoSizeW);
    gta4_register_import("VERSION.dll", "GetFileVersionInfoA",     ver_GetFileVersionInfoA);
    gta4_register_import("VERSION.dll", "GetFileVersionInfoW",     ver_GetFileVersionInfoW);
    gta4_register_import("VERSION.dll", "VerQueryValueA",          ver_VerQueryValueA);

    /* PSAPI.DLL (2) */
    gta4_register_import("PSAPI.DLL", "EnumProcessModules",   psapi_EnumProcessModules);
    gta4_register_import("PSAPI.DLL", "GetModuleInformation", psapi_GetModuleInformation);

    /* POWRPROF.dll (1) */
    gta4_register_import("POWRPROF.dll", "CallNtPowerInformation", powr_CallNtPowerInformation);

    /* RPCRT4.dll (1) */
    gta4_register_import("RPCRT4.dll", "UuidCreateSequential", rpc_UuidCreateSequential);

    /* SHLWAPI.dll (4) */
    gta4_register_import("SHLWAPI.dll", "PathFileExistsA",     shlw_PathFileExistsA);
    gta4_register_import("SHLWAPI.dll", "PathAppendA",         shlw_PathAppendA);
    gta4_register_import("SHLWAPI.dll", "PathAppendW",         shlw_PathAppendW);
    gta4_register_import("SHLWAPI.dll", "PathRemoveFileSpecA", shlw_PathRemoveFileSpecA);

    /* OLEAUT32.dll (5 ordinals #2,#6,#7,#8,#9 + named aliases) */
    gta4_register_import("OLEAUT32.dll", "Ordinal_2",      oleaut_SysAllocString);
    gta4_register_import("OLEAUT32.dll", "Ordinal_6",      oleaut_SysFreeString);
    gta4_register_import("OLEAUT32.dll", "Ordinal_7",      oleaut_SysStringLen);
    gta4_register_import("OLEAUT32.dll", "Ordinal_8",      oleaut_VariantInit);
    gta4_register_import("OLEAUT32.dll", "Ordinal_9",      oleaut_VariantClear);
    gta4_register_import("OLEAUT32.dll", "SysAllocString", oleaut_SysAllocString);
    gta4_register_import("OLEAUT32.dll", "SysFreeString",  oleaut_SysFreeString);
    gta4_register_import("OLEAUT32.dll", "SysStringLen",   oleaut_SysStringLen);
    gta4_register_import("OLEAUT32.dll", "VariantInit",    oleaut_VariantInit);
    gta4_register_import("OLEAUT32.dll", "VariantClear",   oleaut_VariantClear);
}

/* ============================================================================
 * OpenMP / Concurrency Runtime dynamic stubs
 * ============================================================================ */
static void vcomp_ret0(CPU *c) { GTA4_RET_CDECL(c, 0u); }
static void vcomp_ret1(CPU *c) { GTA4_RET_CDECL(c, 1u); }
static void vcomp_ret4(CPU *c) { GTA4_RET_CDECL(c, 4u); }

void gta4_register_vcomp_shims(void) {
    static const char *const kVcompDlls[] = { "vcomp110.dll", "vcomp100.dll", "vcomp.dll" };
    for (size_t i = 0u; i < 3u; ++i) {
        gta4_register_import(kVcompDlls[i], "_vcomp_fork",            vcomp_ret0);
        gta4_register_import(kVcompDlls[i], "_vcomp_barrier",         vcomp_ret0);
        gta4_register_import(kVcompDlls[i], "_vcomp_set_num_threads", vcomp_ret0);
        gta4_register_import(kVcompDlls[i], "omp_get_num_threads",    vcomp_ret4);
        gta4_register_import(kVcompDlls[i], "omp_get_max_threads",    vcomp_ret4);
        gta4_register_import(kVcompDlls[i], "omp_get_thread_num",     vcomp_ret0);
        gta4_register_import(kVcompDlls[i], "omp_in_parallel",        vcomp_ret1);
    }
}
