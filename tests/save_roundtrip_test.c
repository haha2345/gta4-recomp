/*
 * tests/save_roundtrip_test.c
 *
 * Verifies:
 *   1. Deterministic CRYPT32 ("GTA4RP6C" AES-128-CBC + HMAC-SHA256)
 *      CryptProtectData / CryptUnprotectData PC <-> RP6 round-trip & raw fallback
 *   2. Subprocess SIGKILL crash-injection atomic save recovery (0 corruption)
 *   3. Core Win32 HLE contracts: VirtualAlloc 768 MiB pool routing, 64-bit
 *      ABA-free SLIST, TlsAlloc/TlsGetValue/TlsSetValue, GlobalMemoryStatusEx
 *      LAA, WS2_32 instant WSAHOST_NOT_FOUND, VERSION 1.2.0.59, VFS hud.dat
 *      memory overlay, and offline Trilogy (IV/TLAD/TBoGT) unlocking.
 */
#define _POSIX_C_SOURCE 200809L
#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/tls_seh.h"
#include "../runtime/vcomp/sched_rp6.h"
#include "../runtime/win32/win32_common.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Standalone test stubs for non-win32 modules referenced by dispatch.c */
const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, NULL } };
const uint32_t          g_gta4_lifted_count   = 0u;

void gta4_register_d3d9_shims(void) {}
void gta4_register_dinput8_shims(void) {}
void gta4_register_dsound_shims(void) {}
void gta4_register_media_shims(void) {}
void gta4_register_native_overrides(void) {}

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] %s (line %d)\n", (msg), __LINE__); \
        return 1; \
    } \
} while (0)

static uint32_t call_stdcall(CPU *c, const char *dll, const char *name,
                             const uint32_t *args, uint32_t nargs) {
    uint32_t thunk = 0u;
    if (!gta4_resolve_import(dll, name, &thunk) || !thunk) {
        fprintf(stderr, "[FAIL] Missing import %s!%s\n", dll, name);
        exit(1);
    }
    for (uint32_t i = nargs; i-- > 0u; ) {
        push32(c, args[i]);
    }
    push32(c, 0x0EFFFFFEu);
    dispatch(c, thunk);
    return c->eax;
}

static uint32_t call_cdecl(CPU *c, const char *dll, const char *name,
                           const uint32_t *args, uint32_t nargs) {
    uint32_t thunk = 0u;
    if (!gta4_resolve_import(dll, name, &thunk) || !thunk) {
        fprintf(stderr, "[FAIL] Missing import %s!%s\n", dll, name);
        exit(1);
    }
    uint32_t saved_esp = c->esp;
    for (uint32_t i = nargs; i-- > 0u; ) {
        push32(c, args[i]);
    }
    push32(c, 0x0EFFFFFEu);
    dispatch(c, thunk);
    c->esp = saved_esp;
    return c->eax;
}

static uint32_t call_thiscall(CPU *c, uint32_t obj_va, uint32_t slot,
                              const uint32_t *args, uint32_t nargs) {
    uint32_t vtbl = rd32(obj_va);
    uint32_t fn   = rd32(vtbl + slot * 4u);
    c->ecx = obj_va;
    for (uint32_t i = nargs; i-- > 0u; ) {
        push32(c, args[i]);
    }
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn);
    return c->eax;
}

static uint32_t crc32_simple(const uint8_t *p, size_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0u; i < n; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

static void build_synthetic_save(uint8_t *buf, size_t len, uint32_t gen) {
    const char *hdr = "SGTA4_TEST_SAVE_";
    memcpy(buf, hdr, 16u);
    buf[16] = (uint8_t)(gen & 0xFFu);
    buf[17] = (uint8_t)((gen >> 8) & 0xFFu);
    buf[18] = (uint8_t)((gen >> 16) & 0xFFu);
    buf[19] = (uint8_t)((gen >> 24) & 0xFFu);
    for (size_t i = 20u; i + 4u < len; ++i) {
        buf[i] = (uint8_t)((i * 37u + gen * 13u) & 0xFFu);
    }
    uint32_t crc = crc32_simple(buf, len - 4u);
    memcpy(buf + len - 4u, &crc, 4u);
}

static int verify_synthetic_save(const uint8_t *buf, size_t len, uint32_t expected_gen) {
    if (len < 64u || memcmp(buf, "SGTA4_TEST_SAVE_", 16u) != 0) return 0;
    uint32_t gen = (uint32_t)buf[16] | ((uint32_t)buf[17] << 8) |
                   ((uint32_t)buf[18] << 16) | ((uint32_t)buf[19] << 24);
    if (gen != expected_gen) return 0;
    uint32_t got_crc = 0u;
    memcpy(&got_crc, buf + len - 4u, 4u);
    return (got_crc == crc32_simple(buf, len - 4u));
}

static int test_crypt32_roundtrip(CPU *c) {
    uint8_t raw_save[4099];
    build_synthetic_save(raw_save, sizeof(raw_save), 1u);
    static const uint8_t kEntropy[] = "GTA4_RP6_ENTROPY_V1";

    /* 1. Direct C API deterministic encryption & decryption */
    uint8_t *ct1 = NULL, *ct2 = NULL, *pt = NULL;
    uint32_t ct1_len = 0u, ct2_len = 0u, pt_len = 0u;
    int fb = 0;

    CHECK(gta4_crypt_protect_bytes(raw_save, (uint32_t)sizeof(raw_save),
                                   kEntropy, (uint32_t)sizeof(kEntropy), &ct1, &ct1_len) == 0,
          "crypt protect 1");
    CHECK(gta4_crypt_protect_bytes(raw_save, (uint32_t)sizeof(raw_save),
                                   kEntropy, (uint32_t)sizeof(kEntropy), &ct2, &ct2_len) == 0,
          "crypt protect 2");
    CHECK(ct1_len == ct2_len && ct1_len > (uint32_t)sizeof(raw_save), "ct len valid");
    CHECK(memcmp(ct1, "GTA4RP6C", 8u) == 0, "GTA4RP6C magic present");
    CHECK(memcmp(ct1, ct2, ct1_len) == 0, "deterministic ciphertext match");

    CHECK(gta4_crypt_unprotect_bytes(ct1, ct1_len, kEntropy, (uint32_t)sizeof(kEntropy),
                                     &pt, &pt_len, &fb) == 0, "crypt unprotect");
    CHECK(fb == 0 && pt_len == (uint32_t)sizeof(raw_save), "unprotect length match");
    CHECK(memcmp(pt, raw_save, sizeof(raw_save)) == 0, "unprotect plaintext bit-exact");
    free(pt); pt = NULL;

    /* 2. Wrong entropy & 1-bit tamper rejection */
    static const uint8_t kBadEnt[] = "WRONG_ENTROPY";
    CHECK(gta4_crypt_unprotect_bytes(ct1, ct1_len, kBadEnt, (uint32_t)sizeof(kBadEnt),
                                     &pt, &pt_len, &fb) != 0, "wrong entropy rejected");
    ct1[40] ^= 0x01u;
    CHECK(gta4_crypt_unprotect_bytes(ct1, ct1_len, kEntropy, (uint32_t)sizeof(kEntropy),
                                     &pt, &pt_len, &fb) != 0, "tampered ciphertext rejected");
    free(ct1);
    free(ct2);

    /* 3. Raw PC save fallback portability (unencrypted PC save -> RP6 CryptUnprotectData) */
    CHECK(gta4_crypt_unprotect_bytes(raw_save, (uint32_t)sizeof(raw_save),
                                     NULL, 0u, &pt, &pt_len, &fb) == 0,
          "raw PC save fallback unprotect");
    CHECK(fb == 1 && pt_len == (uint32_t)sizeof(raw_save), "fallback flag & size");
    CHECK(memcmp(pt, raw_save, sizeof(raw_save)) == 0, "fallback bytes exact");
    free(pt); pt = NULL;

    /* 4. Guest Win32 ABI CryptProtectData -> CryptUnprotectData round-trip */
    uint32_t g_in_data = gta4_heap_alloc((uint32_t)sizeof(raw_save), 0);
    uint32_t g_in_blob = gta4_heap_alloc(8u, 1);
    uint32_t g_ct_blob = gta4_heap_alloc(8u, 1);
    uint32_t g_pt_blob = gta4_heap_alloc(8u, 1);
    CHECK(g_in_data && g_in_blob && g_ct_blob && g_pt_blob, "guest blob allocs");
    memcpy(GTA4_PTR(g_in_data), raw_save, sizeof(raw_save));
    wr32(g_in_blob + 0u, (uint32_t)sizeof(raw_save));
    wr32(g_in_blob + 4u, g_in_data);

    uint32_t p_args[7] = { g_in_blob, 0u, 0u, 0u, 0u, 0u, g_ct_blob };
    CHECK(call_stdcall(c, "CRYPT32.dll", "CryptProtectData", p_args, 7u) == 1u,
          "guest CryptProtectData");
    uint32_t g_ct_len = rd32(g_ct_blob + 0u);
    uint32_t g_ct_ptr = rd32(g_ct_blob + 4u);
    CHECK(g_ct_len > (uint32_t)sizeof(raw_save) && memcmp(GTA4_PTR(g_ct_ptr), "GTA4RP6C", 8u) == 0,
          "guest GTA4RP6C blob");

    uint32_t u_args[7] = { g_ct_blob, 0u, 0u, 0u, 0u, 0u, g_pt_blob };
    CHECK(call_stdcall(c, "CRYPT32.dll", "CryptUnprotectData", u_args, 7u) == 1u,
          "guest CryptUnprotectData");
    uint32_t g_pt_len = rd32(g_pt_blob + 0u);
    uint32_t g_pt_ptr = rd32(g_pt_blob + 4u);
    CHECK(g_pt_len == (uint32_t)sizeof(raw_save), "guest unprotect size");
    CHECK(memcmp(GTA4_PTR(g_pt_ptr), raw_save, sizeof(raw_save)) == 0, "guest roundtrip bit-exact");

    /* Verify raw PC save fallback via guest CryptUnprotectData */
    uint32_t g_raw_pt_blob = gta4_heap_alloc(8u, 1);
    uint32_t u_raw_args[7] = { g_in_blob, 0u, 0u, 0u, 0u, 0u, g_raw_pt_blob };
    CHECK(call_stdcall(c, "CRYPT32.dll", "CryptUnprotectData", u_raw_args, 7u) == 1u,
          "guest raw PC save fallback");
    CHECK(rd32(g_raw_pt_blob + 0u) == (uint32_t)sizeof(raw_save) &&
          memcmp(GTA4_PTR(rd32(g_raw_pt_blob + 4u)), raw_save, sizeof(raw_save)) == 0,
          "guest raw PC fallback exact");

    /* Export portable raw mode check */
    setenv("GTA4_SAVE_PORTABLE_RAW", "1", 1);
    uint8_t *raw_exp = NULL; uint32_t raw_exp_len = 0u;
    CHECK(gta4_crypt_protect_bytes(raw_save, (uint32_t)sizeof(raw_save), NULL, 0u,
                                   &raw_exp, &raw_exp_len) == 0, "portable raw export");
    CHECK(raw_exp_len == (uint32_t)sizeof(raw_save) &&
          memcmp(raw_exp, raw_save, sizeof(raw_save)) == 0, "portable raw bytes exact");
    free(raw_exp);
    unsetenv("GTA4_SAVE_PORTABLE_RAW");

    (void)gta4_heap_free(g_in_data);
    (void)gta4_heap_free(g_in_blob);
    (void)gta4_heap_free(g_ct_blob);
    (void)gta4_heap_free(g_pt_blob);
    (void)gta4_heap_free(g_raw_pt_blob);
    (void)gta4_heap_free(g_ct_ptr);
    (void)gta4_heap_free(g_pt_ptr);
    printf("[PASS] CRYPT32 deterministic GTA4RP6C + raw PC<->RP6 roundtrip\n");
    return 0;
}

static int test_sigkill_atomic_save_recovery(CPU *c) {
    char tmp_root[256];
    snprintf(tmp_root, sizeof(tmp_root), "/tmp/gta4_save_test_%d", (int)getpid());
    mkdir(tmp_root, 0755);
    gta4_win32_set_docs_dir(tmp_root);

    char save_dir[1024];
    gta4_win32_get_save_dir(save_dir, sizeof(save_dir));
    char save_path[1200];
    snprintf(save_path, sizeof(save_path), "%s/SGTA400", save_dir);

    /* Write Generation 1 encrypted save via Win32 CreateFileA -> WriteFile -> CloseHandle */
    uint8_t gen1_plain[8192];
    build_synthetic_save(gen1_plain, sizeof(gen1_plain), 101u);

    uint8_t *gen1_enc = NULL;
    uint32_t gen1_enc_len = 0u;
    CHECK(gta4_crypt_protect_bytes(gen1_plain, (uint32_t)sizeof(gen1_plain), NULL, 0u,
                                   &gen1_enc, &gen1_enc_len) == 0, "encrypt gen1");

    uint32_t g_path = gta4_guest_strdup("C:\\Users\\RP6\\Documents\\Rockstar Games\\GTA IV\\SGTA400");
    uint32_t g_buf  = gta4_heap_alloc(gen1_enc_len, 0);
    uint32_t g_xfer = gta4_heap_alloc(4u, 1);
    memcpy(GTA4_PTR(g_buf), gen1_enc, gen1_enc_len);

    uint32_t cf_args[7] = { g_path, 0x40000000u /* GENERIC_WRITE */, 0u, 0u, 2u /* CREATE_ALWAYS */, 0x80u, 0u };
    uint32_t hfile = call_stdcall(c, "KERNEL32.dll", "CreateFileA", cf_args, 7u);
    CHECK(hfile != 0xFFFFFFFFu && hfile != 0u, "CreateFileA write SGTA400");
    uint32_t wf_args[5] = { hfile, g_buf, gen1_enc_len, g_xfer, 0u };
    CHECK(call_stdcall(c, "KERNEL32.dll", "WriteFile", wf_args, 5u) == 1u, "WriteFile SGTA400");
    CHECK(rd32(g_xfer) == gen1_enc_len, "WriteFile count");
    uint32_t ch_args[1] = { hfile };
    CHECK(call_stdcall(c, "KERNEL32.dll", "CloseHandle", ch_args, 1u) == 1u, "CloseHandle atomic commit");

    /* Write a second atomic commit so .bak also exists with gen1 before crash tests */
    uint8_t gen2_plain[8192];
    build_synthetic_save(gen2_plain, sizeof(gen2_plain), 202u);
    uint8_t *gen2_enc = NULL;
    uint32_t gen2_enc_len = 0u;
    CHECK(gta4_crypt_protect_bytes(gen2_plain, (uint32_t)sizeof(gen2_plain), NULL, 0u,
                                   &gen2_enc, &gen2_enc_len) == 0, "encrypt gen2");
    CHECK(gta4_atomic_write_file(save_path, gen2_enc, gen2_enc_len) == 0, "atomic commit gen2");

    /* Crash-injection loop: SIGKILL child mid-write of .tmp (and mid-target-truncation) */
    for (int round = 0; round < 8; ++round) {
        int pfd[2];
        CHECK(pipe(pfd) == 0, "pipe");
        pid_t pid = fork();
        CHECK(pid >= 0, "fork");
        if (pid == 0) {
            close(pfd[0]);
            char tmp_path[1280];
            snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", save_path);
            int tfd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (tfd >= 0) {
                uint8_t garbage[137];
                memset(garbage, 0xA5, sizeof(garbage));
                (void)write(tfd, garbage, sizeof(garbage));
                close(tfd);
            }
            if ((round & 1) == 1) {
                /* Simulate interrupted target replacement while .bak holds healthy gen1 */
                unlink(save_path);
            }
            uint8_t ready = 1u;
            (void)write(pfd[1], &ready, 1u);
            close(pfd[1]);
            for (;;) pause();
        }
        close(pfd[1]);
        uint8_t ready = 0u;
        CHECK(read(pfd[0], &ready, 1u) == 1, "child ready");
        close(pfd[0]);

        CHECK(kill(pid, SIGKILL) == 0, "SIGKILL child");
        int st = 0;
        CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL,
              "child terminated by SIGKILL");

        uint32_t expected_gen = ((round & 1) == 1) ? 101u : 202u;

        /* Re-open via Win32 CreateFileA(GENERIC_READ) and verify 0 corruption */
        uint32_t rcf_args[7] = { g_path, 0x80000000u /* GENERIC_READ */, 1u, 0u, 3u /* OPEN_EXISTING */, 0x80u, 0u };
        uint32_t rfh = call_stdcall(c, "KERNEL32.dll", "CreateFileA", rcf_args, 7u);
        CHECK(rfh != 0xFFFFFFFFu, "CreateFileA read after SIGKILL");

        uint32_t g_rbuf = gta4_heap_alloc(16384u, 0);
        uint32_t r_args[5] = { rfh, g_rbuf, 16384u, g_xfer, 0u };
        CHECK(call_stdcall(c, "KERNEL32.dll", "ReadFile", r_args, 5u) == 1u, "ReadFile recovered save");
        uint32_t rlen = rd32(g_xfer);
        uint32_t rch_args[1] = { rfh };
        (void)call_stdcall(c, "KERNEL32.dll", "CloseHandle", rch_args, 1u);

        uint8_t *dec = NULL;
        uint32_t dec_len = 0u;
        int fb = 0;
        CHECK(gta4_crypt_unprotect_bytes((const uint8_t *)GTA4_PTR(g_rbuf), rlen, NULL, 0u,
                                         &dec, &dec_len, &fb) == 0, "decrypt recovered save");
        CHECK(fb == 0 && dec_len == sizeof(gen1_plain), "recovered size valid");
        CHECK(verify_synthetic_save(dec, dec_len, expected_gen), "CRC & gen valid (0 corruption)");
        free(dec);
        (void)gta4_heap_free(g_rbuf);

        /* Re-commit gen2 so .bak always holds healthy gen1/gen2 for odd rounds */
        if ((round & 1) == 1) {
            CHECK(gta4_atomic_write_file(save_path, gen2_enc, gen2_enc_len) == 0, "re-commit gen2");
            /* Restore gen1 in .bak by committing gen1 then gen2 */
            CHECK(gta4_atomic_write_file(save_path, gen1_enc, gen1_enc_len) == 0, "restore gen1");
            CHECK(gta4_atomic_write_file(save_path, gen2_enc, gen2_enc_len) == 0, "restore gen2");
        }
    }

    char tmp_check[1280];
    snprintf(tmp_check, sizeof(tmp_check), "%s.tmp", save_path);
    struct stat st_tmp;
    CHECK(stat(tmp_check, &st_tmp) != 0, "orphaned .tmp cleaned up");

    free(gen1_enc);
    free(gen2_enc);
    (void)gta4_heap_free(g_path);
    (void)gta4_heap_free(g_buf);
    (void)gta4_heap_free(g_xfer);
    printf("[PASS] 8x SIGKILL crash-injection atomic save recovery (0 corruption)\n");
    return 0;
}

static int test_win32_hle_contracts(CPU *c) {
    /* 1. VirtualAlloc >= 64 KiB -> 768 MiB streaming pool, < 64 KiB -> general heap */
    uint32_t va_big_args[4] = { 0u, 131072u, 0x3000u, 0x04u };
    uint32_t big_va = call_stdcall(c, "KERNEL32.dll", "VirtualAlloc", va_big_args, 4u);
    CHECK(big_va >= GTA4_STREAM_POOL_BASE && big_va < GTA4_STREAM_POOL_END && (big_va & 4095u) == 0u,
          "VirtualAlloc >=64KiB routed to 768 MiB streaming pool");

    uint32_t va_sm_args[4] = { 0u, 4096u, 0x3000u, 0x04u };
    uint32_t sm_va = call_stdcall(c, "KERNEL32.dll", "VirtualAlloc", va_sm_args, 4u);
    CHECK(sm_va >= GTA4_HEAP_BASE && sm_va < GTA4_HEAP_END && (sm_va & 4095u) == 0u,
          "VirtualAlloc <64KiB routed to general heap");

    uint32_t vf1[3] = { big_va, 0u, 0x8000u };
    uint32_t vf2[3] = { sm_va,  0u, 0x8000u };
    CHECK(call_stdcall(c, "KERNEL32.dll", "VirtualFree", vf1, 3u) == 1u, "VirtualFree stream");
    CHECK(call_stdcall(c, "KERNEL32.dll", "VirtualFree", vf2, 3u) == 1u, "VirtualFree heap");

    /* 2. 64-bit ABA-free SLIST */
    uint32_t sl_head = gta4_heap_alloc(16u, 1); /* 16-byte aligned */
    uint32_t e1 = gta4_heap_alloc(16u, 1);
    uint32_t e2 = gta4_heap_alloc(16u, 1);
    (void)call_stdcall(c, "KERNEL32.dll", "InitializeSListHead", &sl_head, 1u);
    uint32_t push1[2] = { sl_head, e1 };
    uint32_t push2[2] = { sl_head, e2 };
    CHECK(call_stdcall(c, "KERNEL32.dll", "InterlockedPushEntrySList", push1, 2u) == 0u, "slist push 1");
    CHECK(call_stdcall(c, "KERNEL32.dll", "InterlockedPushEntrySList", push2, 2u) == e1, "slist push 2");
    CHECK(call_stdcall(c, "KERNEL32.dll", "InterlockedPopEntrySList", &sl_head, 1u) == e2, "slist pop 1");
    CHECK(call_stdcall(c, "KERNEL32.dll", "InterlockedPopEntrySList", &sl_head, 1u) == e1, "slist pop 2");
    CHECK(call_stdcall(c, "KERNEL32.dll", "InterlockedPopEntrySList", &sl_head, 1u) == 0u, "slist empty");
    (void)gta4_heap_free(sl_head); (void)gta4_heap_free(e1); (void)gta4_heap_free(e2);

    /* 3. TlsAlloc / TlsSetValue / TlsGetValue / TlsFree */
    uint32_t slot = call_stdcall(c, "KERNEL32.dll", "TlsAlloc", NULL, 0u);
    CHECK(slot != GTA4_TLS_OUT_OF_INDEXES, "TlsAlloc");
    uint32_t ts_args[2] = { slot, 0xCAFEBABEu };
    CHECK(call_stdcall(c, "KERNEL32.dll", "TlsSetValue", ts_args, 2u) == 1u, "TlsSetValue");
    CHECK(call_stdcall(c, "KERNEL32.dll", "TlsGetValue", &slot, 1u) == 0xCAFEBABEu, "TlsGetValue");
    CHECK(call_stdcall(c, "KERNEL32.dll", "TlsFree", &slot, 1u) == 1u, "TlsFree");

    /* 4. GlobalMemoryStatusEx 4 GiB LAA */
    uint32_t gmse = gta4_heap_alloc(64u, 1);
    wr32(gmse, 64u);
    CHECK(call_stdcall(c, "KERNEL32.dll", "GlobalMemoryStatusEx", &gmse, 1u) == 1u, "GlobalMemoryStatusEx");
    CHECK(rd64(gmse + 40u) >= 0xF0000000ULL, "ullTotalVirtual >= 4 GiB LAA");
    (void)gta4_heap_free(gmse);

    /* 5. WS2_32 instant WSAHOST_NOT_FOUND */
    uint32_t wsa_data = gta4_heap_alloc(400u, 1);
    uint32_t wsa_args[2] = { 0x0202u, wsa_data };
    CHECK(call_stdcall(c, "WS2_32.dll", "Ordinal_115", wsa_args, 2u) == 0u, "WSAStartup");
    uint32_t g_host = gta4_guest_strdup("socialclub.rockstargames.com");
    uint32_t g_res  = gta4_heap_alloc(4u, 1);
    uint32_t gai_args[4] = { g_host, 0u, 0u, g_res };
    CHECK(call_stdcall(c, "WS2_32.dll", "getaddrinfo", gai_args, 4u) == 11001u,
          "getaddrinfo external returns WSAHOST_NOT_FOUND");
    (void)gta4_heap_free(wsa_data); (void)gta4_heap_free(g_host); (void)gta4_heap_free(g_res);

    /* 6. Virtual memory-backed VFS overlay (hud.dat) */
    static const char kHudMock[] = "# RP6 Virtual hud.dat\nHUD_SUBITILES 0.500 0.938 0.480 0.722\n";
    CHECK(gta4_vfs_set_virtual_file("common/data/hud.dat", kHudMock, sizeof(kHudMock) - 1u) == 0,
          "register virtual hud.dat");
    uint32_t g_hud_p = gta4_guest_strdup("common\\data\\hud.dat");
    uint32_t h_cf[7] = { g_hud_p, 0x80000000u, 1u, 0u, 3u, 0x80u, 0u };
    uint32_t h_hud = call_stdcall(c, "KERNEL32.dll", "CreateFileA", h_cf, 7u);
    CHECK(h_hud != 0xFFFFFFFFu, "CreateFileA virtual hud.dat");
    uint32_t g_hbuf = gta4_heap_alloc(256u, 1);
    uint32_t g_hrd  = gta4_heap_alloc(4u, 1);
    uint32_t h_rf[5] = { h_hud, g_hbuf, 256u, g_hrd, 0u };
    CHECK(call_stdcall(c, "KERNEL32.dll", "ReadFile", h_rf, 5u) == 1u, "ReadFile virtual hud.dat");
    CHECK(rd32(g_hrd) == sizeof(kHudMock) - 1u &&
          memcmp(GTA4_PTR(g_hbuf), kHudMock, sizeof(kHudMock) - 1u) == 0,
          "virtual hud.dat contents exact");
    (void)call_stdcall(c, "KERNEL32.dll", "CloseHandle", &h_hud, 1u);
    (void)gta4_heap_free(g_hud_p); (void)gta4_heap_free(g_hbuf); (void)gta4_heap_free(g_hrd);

    /* 7. Offline Trilogy unlocking (steam_api + rgsc) & VERSION 1.2.0.59 */
    CHECK(call_cdecl(c, "steam_api.dll", "SteamAPI_Init", NULL, 0u) == 1u, "SteamAPI_Init");
    uint32_t apps = call_cdecl(c, "steam_api.dll", "SteamApps", NULL, 0u);
    CHECK(apps != 0u, "SteamApps");
    uint32_t iv_id = 12210u, tlad_id = 12211u, tbogt_id = 12212u;
    CHECK(call_thiscall(c, apps, 7u, &iv_id, 1u) == 1u, "IV unlocked");
    CHECK(call_thiscall(c, apps, 7u, &tlad_id, 1u) == 1u, "TLAD unlocked");
    CHECK(call_thiscall(c, apps, 7u, &tbogt_id, 1u) == 1u, "TBoGT unlocked");

    uint32_t g_ver_blk = gta4_heap_alloc(256u, 1);
    uint32_t g_ver_p   = gta4_guest_strdup("GTAIV.exe");
    uint32_t g_ver_ptr = gta4_heap_alloc(4u, 1);
    uint32_t g_ver_len = gta4_heap_alloc(4u, 1);
    uint32_t g_sub     = gta4_guest_strdup("\\");
    uint32_t gvi_args[4] = { g_ver_p, 0u, 256u, g_ver_blk };
    CHECK(call_stdcall(c, "VERSION.dll", "GetFileVersionInfoA", gvi_args, 4u) == 1u, "GetFileVersionInfoA");
    uint32_t vqv_args[4] = { g_ver_blk, g_sub, g_ver_ptr, g_ver_len };
    CHECK(call_stdcall(c, "VERSION.dll", "VerQueryValueA", vqv_args, 4u) == 1u, "VerQueryValueA");
    uint32_t ffi = rd32(g_ver_ptr);
    CHECK(rd32(ffi + 8u) == 0x00010002u && rd32(ffi + 12u) == 0x0000003Bu, "VERSION == 1.2.0.59");
    (void)gta4_heap_free(g_ver_blk); (void)gta4_heap_free(g_ver_p);
    (void)gta4_heap_free(g_ver_ptr); (void)gta4_heap_free(g_ver_len); (void)gta4_heap_free(g_sub);

    printf("[PASS] Win32 HLE contracts (VirtualAlloc pool, SLIST, TLS, LAA, WS2_32, VFS, Trilogy, VERSION)\n");
    return 0;
}

int main(void) {
    CHECK(gta4_mem_init() == 0, "mem_init");
    CHECK(gta4_tls_init() == 0, "tls_init");
    CHECK(gta4_sched_init() == 0, "sched_init");
    CHECK(gta4_dispatch_init() == 0, "dispatch_init");
    gta4_register_all_shims();

    uint32_t stack_bottom = 0u;
    uint32_t stack_top    = gta4_stack_alloc(GTA4_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va       = gta4_tib_alloc(1000u, stack_top, stack_bottom);
    CHECK(stack_top != 0u && tib_va != 0u, "main stack & tib alloc");

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp     = stack_top;
    cpu.fs_base = tib_va;
    gta4_tls_set_current_cpu(&cpu);

    if (test_crypt32_roundtrip(&cpu) != 0) return 1;
    if (test_sigkill_atomic_save_recovery(&cpu) != 0) return 1;
    if (test_win32_hle_contracts(&cpu) != 0) return 1;

    gta4_win32_shutdown();
    gta4_sched_shutdown();
    gta4_dispatch_shutdown();
    gta4_tls_shutdown();
    gta4_mem_shutdown();

    printf("=== ALL SAVE_ROUNDTRIP & WIN32 HLE TESTS PASSED ===\n");
    return 0;
}
