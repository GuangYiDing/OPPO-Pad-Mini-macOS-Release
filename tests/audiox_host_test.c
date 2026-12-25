// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.
//
// Gate C real-source host unit test (ASan + UBSan) compiling the production
// OPDAudioX sources directly (audiox_elf_loader.c, audiox_bionic_shim.c,
// audiox_engine.c) with zero proprietary binaries required.

#include "audiox_bionic_shim.h"
#include "audiox_elf_loader.h"
#include "audiox_engine.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void test_vol_index_and_scenes(void) {
    // Stock libOplusAudioxAidl.so @0x9a4fc exact mapping for vol_idx 0..16
    const int expected[17] = {1,1,1,1, 2,2,2,2, 3,3,3,3, 4,4,4, 5,5};
    for (int i = 0; i <= 16; i++) {
        assert(audiox_vol_index_to_level(i) == expected[i]);
    }
    // Out-of-bounds clamping
    assert(audiox_vol_index_to_level(-10) == 1);
    assert(audiox_vol_index_to_level(99) == 5);

    // Scene parser (case-insensitive + fail-closed invalid)
    assert(audiox_parse_scene("common") == AUDIOX_SCENE_COMMON);
    assert(audiox_parse_scene("MOVIE")  == AUDIOX_SCENE_MOVIE);
    assert(audiox_parse_scene("Music")  == AUDIOX_SCENE_MUSIC);
    assert(audiox_parse_scene("game1")  == AUDIOX_SCENE_GAME1);
    assert(audiox_parse_scene("GAME2")  == AUDIOX_SCENE_GAME2);
    assert(audiox_parse_scene("voice")  == AUDIOX_SCENE_VOICE);
    assert(audiox_parse_scene("dolby")  == -1);
    assert(audiox_parse_scene("")       == -1);
    assert(audiox_parse_scene(NULL)     == -1);
    assert(strcmp(audiox_scene_name(AUDIOX_SCENE_MUSIC), "music") == 0);
    assert(strcmp(audiox_scene_name((AudioxScene)99), "unknown") == 0);
}

static int g_once_calls = 0;
static void on_once(void) { g_once_calls++; }

static void test_bionic_shim_contract(void) {
    // Every critical symbol imported by libMNN.so and liboplus_audiox.so must resolve
    const char *required[] = {
        "__errno", "__sF", "__android_log_print", "__system_property_get",
        "__assert2", "android_set_abort_message", "__stack_chk_fail",
        "__cxa_atexit", "__cxa_finalize", "dl_iterate_phdr",
        "getauxval", "sysconf", "sincos", "sincosf", "open",
        "_Znwm", "_ZdlPv",
        "_ZNSt6__ndk119__shared_weak_count14__release_weakEv",
        "_ZNSt6__ndk119__shared_weak_countD2Ev",
        "_ZTINSt6__ndk119__shared_weak_countE",
        "_ZTVN10__cxxabiv120__si_class_type_infoE",
        "pthread_mutexattr_init", "pthread_mutexattr_settype", "pthread_mutex_init",
        "pthread_mutex_lock", "pthread_mutex_unlock", "pthread_mutex_destroy",
        "pthread_cond_init", "pthread_cond_signal", "pthread_cond_broadcast",
        "pthread_cond_destroy", "pthread_once", "pthread_key_create",
        "pthread_getspecific", "pthread_setspecific", "pthread_create",
        "printf", "snprintf", "sprintf", "sscanf", "fscanf", "vfprintf", "vasprintf",
        "malloc", "calloc", "realloc", "free", "posix_memalign",
        "sinf", "cosf", "tanf", "atan2f", "expf", "exp2f", "logf", "log2f", "log10f",
        "pow", "powf", "tanhf", "erff", "erfcf",
    };
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
        assert(audiox_bionic_resolve(required[i], NULL) != NULL);
    }
    assert(audiox_bionic_resolve("__nonexistent_symbol_xyz", NULL) == NULL);
    assert(audiox_bionic_resolve(NULL, NULL) == NULL);

    // getauxval(AT_HWCAP=16) must advertise FP + ASIMD + FPHP + ASIMDHP + ASIMDDP
    unsigned long (*fn_getauxval)(unsigned long) =
        (unsigned long (*)(unsigned long))audiox_bionic_resolve("getauxval", NULL);
    assert((fn_getauxval(16ul) & 0x100603ul) == 0x100603ul);
    assert(fn_getauxval(9999ul) == 0ul);

    // sysconf(BIONIC _SC_NPROCESSORS_ONLN = 97, _SC_PAGESIZE = 39)
    long (*fn_sysconf)(int) = (long (*)(int))audiox_bionic_resolve("sysconf", NULL);
    assert(fn_sysconf(97) >= 1);
    assert(fn_sysconf(39) >= 4096);

    // sincosf golden check: sin(pi/6)=0.5, cos(pi/6)=sqrt(3)/2
    void (*fn_sincosf)(float, float *, float *) =
        (void (*)(float, float *, float *))audiox_bionic_resolve("sincosf", NULL);
    float s = 0.0f, c = 0.0f;
    fn_sincosf((float)(M_PI / 6.0), &s, &c);
    assert(fabsf(s - 0.5f) < 1e-5f);
    assert(fabsf(c - 0.8660254f) < 1e-5f);

    // AAPCS64 register-varargs snprintf bridge
    int (*fn_snprintf)(char *, size_t, const char *,
                       uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                       double, double, double, double, double, double, double, double) =
        (int (*)(char *, size_t, const char *,
                 uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                 double, double, double, double, double, double, double, double))
            audiox_bionic_resolve("snprintf", NULL);
    char buf[128] = {0};
    int n = fn_snprintf(buf, sizeof(buf), "v=%d s=%s f=%.2f %%",
                        42, (uint64_t)(uintptr_t)"ok", 0, 0, 0,
                        3.5, 0, 0, 0, 0, 0, 0, 0);
    assert(n > 0);
    assert(strcmp(buf, "v=42 s=ok f=3.50 %") == 0);

    // Bionic recursive pthread_mutex & pthread_once bridge (using Bionic-sized 40B/4B buffers)
    int (*fn_attr_init)(int *) = (int (*)(int *))audiox_bionic_resolve("pthread_mutexattr_init", NULL);
    int (*fn_attr_type)(int *, int) = (int (*)(int *, int))audiox_bionic_resolve("pthread_mutexattr_settype", NULL);
    int (*fn_m_init)(void *, const int *) = (int (*)(void *, const int *))audiox_bionic_resolve("pthread_mutex_init", NULL);
    int (*fn_m_lock)(void *) = (int (*)(void *))audiox_bionic_resolve("pthread_mutex_lock", NULL);
    int (*fn_m_unlock)(void *) = (int (*)(void *))audiox_bionic_resolve("pthread_mutex_unlock", NULL);
    int (*fn_m_destroy)(void *) = (int (*)(void *))audiox_bionic_resolve("pthread_mutex_destroy", NULL);
    int (*fn_once)(int *, void (*)(void)) = (int (*)(int *, void (*)(void)))audiox_bionic_resolve("pthread_once", NULL);

    uint8_t bionic_mutex[40] = {0};
    int attr = 0;
    assert(fn_attr_init(&attr) == 0);
    assert(fn_attr_type(&attr, 1 /* BIONIC PTHREAD_MUTEX_RECURSIVE */) == 0);
    assert(fn_m_init(bionic_mutex, &attr) == 0);
    assert(fn_m_lock(bionic_mutex) == 0);
    assert(fn_m_lock(bionic_mutex) == 0); // recursive re-entry must succeed
    assert(fn_m_unlock(bionic_mutex) == 0);
    assert(fn_m_unlock(bionic_mutex) == 0);
    assert(fn_m_destroy(bionic_mutex) == 0);

    int once_ctrl = 0;
    g_once_calls = 0;
    assert(fn_once(&once_ctrl, on_once) == 0);
    assert(fn_once(&once_ctrl, on_once) == 0);
    assert(g_once_calls == 1);
}

static void write_tmp(const char *path, const void *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    assert(fwrite(data, 1, len, fp) == len);
    fclose(fp);
}

static void test_elf_loader_fail_closed(void) {
    // 1. Missing file -> NULL
    assert(audiox_elf_load("/tmp/nonexistent-opd-audiox-elf.so", NULL, 0, NULL, NULL, 0) == NULL);

    // 2. Bad magic -> NULL
    const char *p_bad = "/tmp/test_audiox_bad_magic.so";
    uint8_t junk[128];
    memset(junk, 0xAA, sizeof(junk));
    write_tmp(p_bad, junk, sizeof(junk));
    assert(audiox_elf_load(p_bad, NULL, 0, NULL, NULL, 0) == NULL);
    unlink(p_bad);

    // 3. Valid ELF64 header but wrong machine (x86_64 = 62 instead of EM_AARCH64 = 183) -> NULL
    const char *p_x86 = "/tmp/test_audiox_x86.so";
    uint8_t eh[64];
    memset(eh, 0, sizeof(eh));
    eh[0] = 0x7f; eh[1] = 'E'; eh[2] = 'L'; eh[3] = 'F';
    eh[4] = 2; eh[5] = 1; eh[6] = 1;
    eh[16] = 3; // ET_DYN
    eh[18] = 62; // EM_X86_64
    write_tmp(p_x86, eh, sizeof(eh));
    assert(audiox_elf_load(p_x86, NULL, 0, NULL, NULL, 0) == NULL);
    unlink(p_x86);

    // 4. Valid AArch64 ELF64 header with out-of-bounds program header table -> fail-closed NULL
    const char *p_trunc = "/tmp/test_audiox_trunc_phdr.so";
    uint8_t eh_trunc[64];
    memset(eh_trunc, 0, sizeof(eh_trunc));
    eh_trunc[0] = 0x7f; eh_trunc[1] = 'E'; eh_trunc[2] = 'L'; eh_trunc[3] = 'F';
    eh_trunc[4] = 2; eh_trunc[5] = 1; eh_trunc[6] = 1;
    eh_trunc[16] = 3;   // ET_DYN
    eh_trunc[18] = 183; // EM_AARCH64
    eh_trunc[32] = 64;  // e_phoff = 64 (at EOF)
    eh_trunc[54] = 56;  // e_phentsize = sizeof(Elf64_Phdr)
    eh_trunc[56] = 4;   // e_phnum = 4 (truncated)
    write_tmp(p_trunc, eh_trunc, sizeof(eh_trunc));
    assert(audiox_elf_load(p_trunc, NULL, 0, NULL, NULL, 0) == NULL);
    unlink(p_trunc);

    // 5. Missing firmware dir in audiox_engine_create -> fail-closed NULL
    assert(audiox_engine_create("/tmp/nonexistent-opd-audiox-fwdir", AUDIOX_SCENE_MUSIC, 12, 0) == NULL);
}

int main(void) {
    test_vol_index_and_scenes();
    test_bionic_shim_contract();
    test_elf_loader_fail_closed();
    printf("PASS: audiox_host_test (3/3 suites: vol_lvl/scene, Bionic->Darwin ABI shim, ELF fail-closed + ASan/UBSan OK)\n");
    return 0;
}
