/* DSFRemaster - GPU timing (D3D9 timestamp queries) and the adaptive upscale filter.
 *
 * Every frame: timestamps at frame start (after Present), around the upscale step, and at frame end.
 * Results are read back NS frames later without stalling. From them:
 *   scene  = start -> upscale  (the game's own GPU work, incl. our FXAA)
 *   up     = the upscale step (bilinear copy or FSR1 EASU)
 * [Upscale] Filter=auto uses EASU while  scene + easuCost + tail  fits the refresh budget, bilinear otherwise
 * (with hysteresis), so heavy scenes keep the frame rate and light ones get the better filter. */
#include "common.h"
#include <string.h>

enum { T_START, T_UP0, T_UP1, T_END, T_N };
#define NS 5
typedef struct Slot { IDirect3DQuery9 *dis, *freq, *t[T_N]; unsigned mask; int pending; } Slot;
static Slot s_slot[NS];
static int s_cur, s_ok = -1, s_begun;
static double s_sumScene, s_sumUp; static int s_n, s_nUp;
static DWORD s_winStart;
float g_gpuScene, g_gpuUp;            /* last ~1 s averages, ms */
static int s_easu;                    /* auto filter state */
static float s_easuCost = 3.0f;       /* ms, refined while EASU runs */
static int s_good, s_switches;
static unsigned s_cOk, s_cDis, s_cWait;   /* diagnostics: samples used / flagged disjoint / not ready */
void gpu_stats(unsigned *ok, unsigned *dis, unsigned *wait) { *ok = s_cOk; *dis = s_cDis; *wait = s_cWait; s_cOk = s_cDis = s_cWait = 0; }

int gpu_want_easu(void) { return s_easu; }

void gpu_release(void) {
    for (int i = 0; i < NS; i++) {
        Slot *s = &s_slot[i];
        if (s->dis) IDirect3DQuery9_Release(s->dis);
        if (s->freq) IDirect3DQuery9_Release(s->freq);
        for (int k = 0; k < T_N; k++) if (s->t[k]) IDirect3DQuery9_Release(s->t[k]);
        memset(s, 0, sizeof *s);
    }
    s_begun = 0; s_cur = 0;
    if (s_ok == 1) s_ok = -1;          /* recreate after Reset */
}

static int ensure(IDirect3DDevice9 *dev) {
    if (s_ok >= 0) return s_ok;
    for (int i = 0; i < NS; i++) {
        Slot *s = &s_slot[i];
        if (FAILED(IDirect3DDevice9_CreateQuery(dev, D3DQUERYTYPE_TIMESTAMPDISJOINT, &s->dis)) ||
            FAILED(IDirect3DDevice9_CreateQuery(dev, D3DQUERYTYPE_TIMESTAMPFREQ, &s->freq))) goto fail;
        for (int k = 0; k < T_N; k++)
            if (FAILED(IDirect3DDevice9_CreateQuery(dev, D3DQUERYTYPE_TIMESTAMP, &s->t[k]))) goto fail;
    }
    s_ok = 1;
    LOGI("GPU timing: timestamp queries available");
    return 1;
fail:
    gpu_release();
    s_ok = 0;
    LOGI("GPU timing unavailable (timestamp queries not supported) - Filter=auto stays on bilinear");
    return 0;
}

static unsigned s_presented;
static float s_fps;

static void decide(void) {
    if (g_cfg.upFilter != UPF_AUTO) return;
    float hz = g_post.refreshHz ? (float)g_post.refreshHz : 60.0f;
    float budget = 1000.0f / hz - g_cfg.autoMarginMs;
    if (!s_easu) {
        /* upgrade only with clear headroom, sustained for 3 s, while the game holds the refresh rate */
        float est = g_gpuScene + s_easuCost + g_cfg.autoTailMs;
        if (est + 1.0f < budget && s_fps >= 0.97f * hz) { if (++s_good >= 3) { s_easu = 1; s_good = 0; s_switches++;
            if (s_switches <= 20) LOGI("Auto filter -> FSR1 EASU (GPU scene %.1f ms + EASU %.1f + tail %.1f < %.1f)", g_gpuScene, s_easuCost, g_cfg.autoTailMs, budget); } }
        else s_good = 0;
    } else {
        /* remember the expensive case: jump up at once, decay slowly */
        if (g_gpuUp > 0.05f) s_easuCost = g_gpuUp > s_easuCost ? g_gpuUp : 0.9f * s_easuCost + 0.1f * g_gpuUp;
        float est = g_gpuScene + g_gpuUp + g_cfg.autoTailMs;
        if (est > budget + 0.5f * g_cfg.autoMarginMs) {
            s_easu = 0; s_good = -15; s_switches++;  /* 15 s cooldown before trying EASU again */
            if (s_switches <= 20) LOGI("Auto filter -> Catmull-Rom (GPU scene %.1f ms + EASU %.1f + tail %.1f > %.1f)", g_gpuScene, g_gpuUp, g_cfg.autoTailMs, budget);
        }
    }
}

static void collect(Slot *s) {
    s->pending = 0;
    BOOL dis = TRUE; UINT64 f = 0, t[T_N] = { 0 };
    /* Intel flags most frames "disjoint" (GPU clock changes) although its timestamp frequency is fixed:
       keep those samples, just count them. */
    if (IDirect3DQuery9_GetData(s->dis, &dis, sizeof dis, 0) != S_OK) { s_cWait++; return; }
    if (dis) s_cDis++;
    if (IDirect3DQuery9_GetData(s->freq, &f, sizeof f, 0) != S_OK || !f) { s_cWait++; return; }
    for (int k = 0; k < T_N; k++)
        if ((s->mask & (1u << k)) && IDirect3DQuery9_GetData(s->t[k], &t[k], sizeof t[k], 0) != S_OK) { s_cWait++; return; }
    s_cOk++;
    double ms = 1000.0 / (double)f;
    if ((s->mask & (1u << T_UP0)) && (s->mask & (1u << T_UP1))) {
        s_sumScene += (double)(t[T_UP0] - t[T_START]) * ms;
        s_sumUp += (double)(t[T_UP1] - t[T_UP0]) * ms;
        s_n++; s_nUp++;
    }
    DWORD now = GetTickCount();
    if (now - s_winStart >= 1000 && s_n) {
        s_fps = s_presented * 1000.0f / (float)(now - s_winStart); s_presented = 0;
        g_gpuScene = (float)(s_sumScene / s_n);
        g_gpuUp = s_nUp ? (float)(s_sumUp / s_nUp) : 0.0f;
        s_sumScene = s_sumUp = 0; s_n = s_nUp = 0; s_winStart = now;
        decide();
    }
}

void gpu_frame_begin(IDirect3DDevice9 *dev) {
    if (!g_post.active || !ensure(dev)) return;
    Slot *s = &s_slot[s_cur];
    if (s->pending) collect(s);
    IDirect3DQuery9_Issue(s->dis, D3DISSUE_BEGIN);
    IDirect3DQuery9_Issue(s->t[T_START], D3DISSUE_END);
    s->mask = 1u << T_START;
    s_begun = 1;
}

void gpu_mark_up(IDirect3DDevice9 *dev, int after) {
    if (!s_begun) return;
    Slot *s = &s_slot[s_cur];
    int k = after ? T_UP1 : T_UP0;
    if (s->mask & (1u << k)) return;
    IDirect3DQuery9_Issue(s->t[k], D3DISSUE_END);
    s->mask |= 1u << k;
}

void gpu_frame_end(IDirect3DDevice9 *dev) {
    if (!s_begun) return;
    Slot *s = &s_slot[s_cur];
    IDirect3DQuery9_Issue(s->t[T_END], D3DISSUE_END);
    s->mask |= 1u << T_END;
    IDirect3DQuery9_Issue(s->dis, D3DISSUE_END);
    IDirect3DQuery9_Issue(s->freq, D3DISSUE_END);
    s->pending = 1; s_begun = 0; s_presented++;
    s_cur = (s_cur + 1) % NS;
    (void)dev;
}
