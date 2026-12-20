/* DSFRemaster - engine tweaks through the game's own "performance" functions (Driver.exe v1.04.1114 only).
 *
 * Everything here is verified against hashes of the original function bytes first; on any mismatch the module stays off.
 * Engine singleton: [0xFE7228] (we only read it; the lazy getter 0x40A690 is never called).
 *  - Shader LOD:      byte [0x123EE98]            (SetEnableShaderLOD; 0 = always full-quality shaders)
 *  - LOD thresholds:  lodObj = [[singleton+0x334]+0x10], LodGet/LodSet thiscall (plain float load/store)
 *  - Imposter dist.:  sys = [singleton+0x18]; ImpEnabled(sys,0) ? ImpApply(ImpGet(sys,0), -1.0f, dist)
 *  - High-FPS mode:   ActivateHighFPS(L=NULL); flag byte [0x1239D68]  (a low-quality performance preset)
 * Called from the Present thread every 30 frames; the LOD/shader-LOD writes are single aligned stores. */
#include "common.h"
#include <string.h>
#include "engine_sigs.h"

#define ENGINE_SINGLETON  (*(void *volatile *)0xFE7228)
#define SHADER_LOD_BYTE   (*(volatile BYTE *)0x123EE98)
#define HIGHFPS_FLAG      (*(volatile BYTE *)0x1239D68)

typedef float (__thiscall *LodGet_t)(void *self, int level, int mask);
typedef void  (__thiscall *LodSet_t)(void *self, int level, int mask, float v);
typedef char  (__thiscall *ImpEnabled_t)(void *self, int idx);
typedef void *(__thiscall *ImpGet_t)(void *self, int idx);
typedef void  (__thiscall *ImpApply_t)(void *self, float a, float dist);
typedef int   (__cdecl *HighFps_t)(void *L);

static const LodGet_t     LodGet     = (LodGet_t)0x6A4F70;
static const LodSet_t     LodSet     = (LodSet_t)0x6A4F40;
static const ImpEnabled_t ImpEnabled = (ImpEnabled_t)0x6B2500;
static const ImpGet_t     ImpGet     = (ImpGet_t)0x6B24F0;
static const ImpApply_t   ImpApply   = (ImpApply_t)0x6B3560;
static const HighFps_t    HighFps    = (HighFps_t)0x6449F0;

/* type masks accepted by LodGet/LodSet (mapped to table slots 0..4 by 0x6A4E10) */
static const int   kMask[5]  = { 0x4, 0x8, 0x10, 0x1, 0x2 };
static const char *kName[5]  = { "Static", "Vehicle", "Ped", "Driver", "Other" };
enum { LEVELS = 5 };

static int s_ok;
static void *s_lodObj;
static float s_written[5][LEVELS];
static unsigned char s_have[5][LEVELS];
static unsigned s_ticks;
static void *s_impObj;
static int s_highFpsDone;

void engine_init(void) {
    if (!g_cfg.engine) { LOGI("Engine tweaks disabled in ini"); return; }
    for (unsigned i = 0; i < sizeof kEngineSigs / sizeof *kEngineSigs; i++) {
        const EngineSig *s = &kEngineSigs[i];
        if (!mem_readable((void *)(uintptr_t)s->va, s->len) || fnv1a64((const void *)(uintptr_t)s->va, s->len) != s->fnv) {
            LOGE("Engine guard: %s @0x%X does not match v1.04.1114 - engine tweaks disabled", s->name, s->va);
            return;
        }
    }
    s_ok = 1;
    LOGI("Engine guard OK (%u signatures). ShaderLOD=%d LODDistanceScale=%.2f ImposterDistance=%.0f HighFPSMode=%d",
         (unsigned)(sizeof kEngineSigs / sizeof *kEngineSigs), g_cfg.shaderLOD, g_cfg.lodScale, g_cfg.imposterDist, g_cfg.highFps);
}

static void lod_tick(void *single) {
    void **p334 = (void **)((BYTE *)single + 0x334);
    if (!mem_readable(p334, 4) || !*p334) return;
    void **pObj = (void **)((BYTE *)*p334 + 0x10);
    if (!mem_readable(pObj, 4) || !*pObj) return;
    void *obj = *pObj;
    if (!mem_readable(obj, 25 * 5 * 4)) return;

    if (obj != s_lodObj) {
        s_lodObj = obj;
        memset(s_have, 0, sizeof s_have);
        char line[256];
        LOGI("LOD table at %p (thresholds per level 0..4):", obj);
        for (int t = 0; t < 5; t++) {
            int n = snprintf(line, sizeof line, "  %-8s", kName[t]);
            for (int lv = 0; lv < LEVELS; lv++) n += snprintf(line + n, sizeof line - n, " %10.2f", LodGet(obj, lv, kMask[t]));
            LOGI("%s", line);
        }
    }
    if (g_cfg.lodScale == 1.0f || g_cfg.lodScale <= 0.0f) return;
    int changed = 0;
    for (int t = 0; t < 4; t++) {            /* Static, Vehicle, Ped, Driver */
        for (int lv = 0; lv < LEVELS; lv++) {
            float cur = LodGet(obj, lv, kMask[t]);
            if (s_have[t][lv] && cur == s_written[t][lv]) continue;   /* still ours */
            if (!(cur > 0.0f && cur < 1.0e6f)) { s_have[t][lv] = 0; continue; }
            float nv = cur * g_cfg.lodScale;
            LodSet(obj, lv, kMask[t], nv);
            s_written[t][lv] = nv; s_have[t][lv] = 1; changed++;
        }
    }
    if (changed) LOGI("Applied LODDistanceScale %.2f to %d LOD thresholds", g_cfg.lodScale, changed);
}

void engine_tick(void) {
    if (!s_ok) return;
    void *single = ENGINE_SINGLETON;
    if (!single || !mem_readable(single, 0x720)) return;
    if (s_ticks++ == 0) LOGI("Engine singleton %p (tick thread %lu, main %lu)", single, GetCurrentThreadId(), g_mainThread);

    if (g_cfg.shaderLOD >= 0) {
        BYTE want = g_cfg.shaderLOD ? 1 : 0;
        if (SHADER_LOD_BYTE != want) { LOGI("Shader LOD %u -> %u", SHADER_LOD_BYTE, want); SHADER_LOD_BYTE = want; }
    }

    lod_tick(single);

    if (g_cfg.imposterDist > 0.0f && (s_ticks % 10) == 1) {       /* experimental */
        void *sys = *(void **)((BYTE *)single + 0x18);
        if (sys && mem_readable(sys, 0x43F0 * 2) && ImpEnabled(sys, 0)) {
            void *obj = ImpGet(sys, 0);
            if (obj != s_impObj) LOGI("Imposter distance -> %.1f (obj %p)", g_cfg.imposterDist, obj);
            s_impObj = obj;
            ImpApply(obj, -1.0f, g_cfg.imposterDist);
        }
    }

    if (g_cfg.highFps && !s_highFpsDone && !HIGHFPS_FLAG) {         /* experimental */
        BYTE *s = (BYTE *)single;
        if (*(void **)(s + 0x718) && *(void **)(s + 0x708) && *(void **)(s + 0x6D8) && *(void **)(s + 0x700)) {
            LOGI("Activating engine high-FPS (low quality) mode");
            HighFps(NULL);
            s_highFpsDone = 1;
        }
    }
}
