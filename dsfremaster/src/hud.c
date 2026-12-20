/* DSFRemaster - draw-level hooks: one-frame tracer (diagnostics) and, later, the native-resolution HUD split.
 *
 * [Debug] TraceAt=22,85   -> at those seconds after the first frame, log every call of the next frame to
 *                            scripts\DSFRemaster_trace_<t>.txt (render target, viewport, shaders + source names,
 *                            pre-transformed vertices, prim counts). */
#include "common.h"
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

static HRESULT (WINAPI *o_DrawPrimitive)(IDirect3DDevice9 *, D3DPRIMITIVETYPE, UINT, UINT);
static HRESULT (WINAPI *o_DrawIndexedPrimitive)(IDirect3DDevice9 *, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
static HRESULT (WINAPI *o_DrawPrimitiveUP)(IDirect3DDevice9 *, D3DPRIMITIVETYPE, UINT, const void *, UINT);
static HRESULT (WINAPI *o_DrawIndexedPrimitiveUP)(IDirect3DDevice9 *, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void *, D3DFORMAT, const void *, UINT);
static HRESULT (WINAPI *o_Clear)(IDirect3DDevice9 *, DWORD, const D3DRECT *, DWORD, D3DCOLOR, float, DWORD);
static HRESULT (WINAPI *o_StretchRect)(IDirect3DDevice9 *, IDirect3DSurface9 *, const RECT *, IDirect3DSurface9 *, const RECT *, D3DTEXTUREFILTERTYPE);
static HRESULT (WINAPI *o_SetRenderTarget)(IDirect3DDevice9 *, DWORD, IDirect3DSurface9 *);

volatile int g_inPost;               /* our own post pass is drawing: hooks pass through */

/* ---------------- tracer ---------------- */
static int s_traceTimes[8], s_ntrace, s_traceNext;
static volatile int s_tracing;
static HANDLE s_tf = INVALID_HANDLE_VALUE;
static unsigned s_tcount;
/* per-pass GPU profile of the traced frame */
#define PMAX 256
static IDirect3DQuery9 *s_pq[PMAX], *s_pdis, *s_pfreq;
static char s_plabel[PMAX][40];
static unsigned s_pdraws[PMAX];
static int s_pn;

static void tw(const char *fmt, ...) {
    if (s_tf == INVALID_HANDLE_VALUE) return;
    char b[1024]; va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b - 2, fmt, ap); va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof b - 3) n = sizeof b - 3;
    b[n++] = '\r'; b[n++] = '\n';
    DWORD w; WriteFile(s_tf, b, n, &w, NULL);
}

static void surf_desc(IDirect3DSurface9 *s, char *o, size_t n) {
    if (!s) { snprintf(o, n, "-"); return; }
    if (s == post_proxy()) { snprintf(o, n, "PROXY"); return; }
    D3DSURFACE_DESC d;
    if (FAILED(IDirect3DSurface9_GetDesc(s, &d))) { snprintf(o, n, "?"); return; }
    snprintf(o, n, "%ux%u/f%u%s%s", d.Width, d.Height, d.Format, d.MultiSampleType ? "/ms" : "",
             (d.Usage & D3DUSAGE_DEPTHSTENCIL) ? "/ds" : "");
}

static void shader_desc(IUnknown *sh, char *o, size_t n) {
    uint64_t h = 0; const char *nm = NULL;
    if (!sh) { snprintf(o, n, "ff"); return; }
    if (shaders_lookup(sh, &h, &nm)) snprintf(o, n, "%s(%016llx)", nm && nm[0] ? nm : "?", (unsigned long long)h);
    else snprintf(o, n, "unknown(%p)", (void *)sh);
}

static int pretransformed(IDirect3DDevice9 *dev, DWORD *fvfOut) {
    DWORD fvf = 0; IDirect3DDevice9_GetFVF(dev, &fvf); *fvfOut = fvf;
    if (fvf) return (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW;
    IDirect3DVertexDeclaration9 *d = NULL; int pt = 0;
    if (SUCCEEDED(IDirect3DDevice9_GetVertexDeclaration(dev, &d)) && d) {
        D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1]; UINT ne = MAXD3DDECLLENGTH + 1;
        if (SUCCEEDED(IDirect3DVertexDeclaration9_GetDeclaration(d, el, &ne)))
            for (UINT i = 0; i < ne && el[i].Stream != 0xFF; i++) if (el[i].Usage == D3DDECLUSAGE_POSITIONT) pt = 1;
        IDirect3DVertexDeclaration9_Release(d);
    }
    return pt;
}

static void prof_mark(IDirect3DDevice9 *dev, const char *label) {
    if (s_pn >= PMAX || !s_pdis) return;
    if (FAILED(IDirect3DDevice9_CreateQuery(dev, D3DQUERYTYPE_TIMESTAMP, &s_pq[s_pn]))) return;
    IDirect3DQuery9_Issue(s_pq[s_pn], D3DISSUE_END);
    snprintf(s_plabel[s_pn], sizeof s_plabel[0], "%s", label);
    s_pdraws[s_pn] = 0; s_pn++;
}

static void prof_begin(IDirect3DDevice9 *dev) {
    s_pn = 0;
    if (FAILED(IDirect3DDevice9_CreateQuery(dev, D3DQUERYTYPE_TIMESTAMPDISJOINT, &s_pdis)) ||
        FAILED(IDirect3DDevice9_CreateQuery(dev, D3DQUERYTYPE_TIMESTAMPFREQ, &s_pfreq))) {
        if (s_pdis) IDirect3DQuery9_Release(s_pdis);
        s_pdis = NULL; s_pfreq = NULL; return;
    }
    IDirect3DQuery9_Issue(s_pdis, D3DISSUE_BEGIN);
    prof_mark(dev, "frame start (+our previous post pass)");
}

static int cmp_seg(const void *a, const void *b) {
    double x = ((const double *)a)[0], y = ((const double *)b)[0];
    return x < y ? 1 : x > y ? -1 : 0;
}

static void prof_end(IDirect3DDevice9 *dev) {
    if (!s_pdis) return;
    prof_mark(dev, "Present");
    IDirect3DQuery9_Issue(s_pdis, D3DISSUE_END);
    IDirect3DQuery9_Issue(s_pfreq, D3DISSUE_END);
    BOOL dis = TRUE; UINT64 f = 0; static UINT64 t[PMAX];
    DWORD t0 = GetTickCount(); int ok = 1;
    while (IDirect3DQuery9_GetData(s_pdis, &dis, sizeof dis, D3DGETDATA_FLUSH) == S_FALSE && GetTickCount() - t0 < 1000) Sleep(0);
    while (IDirect3DQuery9_GetData(s_pfreq, &f, sizeof f, D3DGETDATA_FLUSH) == S_FALSE && GetTickCount() - t0 < 1000) Sleep(0);
    for (int i = 0; i < s_pn && ok; i++)
        while (IDirect3DQuery9_GetData(s_pq[i], &t[i], sizeof t[i], D3DGETDATA_FLUSH) != S_OK)
            if (GetTickCount() - t0 > 1000) { ok = 0; break; }
    if (ok && !dis && f && s_pn > 1) {
        static double seg[PMAX][2]; double total = 0;
        tw("---- GPU profile (ms per render-target segment)");
        for (int i = 0; i + 1 < s_pn; i++) {
            double ms = (double)(t[i + 1] - t[i]) * 1000.0 / (double)f;
            seg[i][0] = ms; seg[i][1] = i; total += ms;
            tw("  %6.2f ms  %4u draws  %s", ms, s_pdraws[i], s_plabel[i]);
        }
        tw("  total %.2f ms", total);
        qsort(seg, s_pn - 1, sizeof seg[0], cmp_seg);
        LOGI("GPU profile of traced frame: %.2f ms total; most expensive render-target segments:", total);
        for (int k = 0; k < 8 && k < s_pn - 1; k++) {
            int i = (int)seg[k][1];
            LOGI("  %6.2f ms  %4u draws  %s", seg[k][0], s_pdraws[i], s_plabel[i]);
        }
    } else {
        LOGI("GPU profile unavailable (disjoint or timeout)");
    }
    for (int i = 0; i < s_pn; i++) if (s_pq[i]) { IDirect3DQuery9_Release(s_pq[i]); s_pq[i] = NULL; }
    IDirect3DQuery9_Release(s_pdis); IDirect3DQuery9_Release(s_pfreq); s_pdis = s_pfreq = NULL; s_pn = 0;
}

static void trace_draw(IDirect3DDevice9 *dev, const char *kind, D3DPRIMITIVETYPE pt, UINT prims) {
    if (s_pn > 0) s_pdraws[s_pn - 1]++;
    IDirect3DSurface9 *rt = NULL, *ds = NULL; IDirect3DPixelShader9 *ps = NULL; IDirect3DVertexShader9 *vs = NULL;
    IDirect3DDevice9_GetRenderTarget(dev, 0, &rt);
    IDirect3DDevice9_GetDepthStencilSurface(dev, &ds);
    IDirect3DDevice9_GetPixelShader(dev, &ps);
    IDirect3DDevice9_GetVertexShader(dev, &vs);
    D3DVIEWPORT9 vp; IDirect3DDevice9_GetViewport(dev, &vp);
    DWORD sc = 0; IDirect3DDevice9_GetRenderState(dev, D3DRS_SCISSORTESTENABLE, &sc);
    DWORD ab = 0; IDirect3DDevice9_GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &ab);
    DWORD z = 0; IDirect3DDevice9_GetRenderState(dev, D3DRS_ZENABLE, &z);
    DWORD fvf; int ptv = pretransformed(dev, &fvf);
    char r[48], d[48], p[96], v[96];
    surf_desc(rt, r, sizeof r); surf_desc(ds, d, sizeof d);
    shader_desc((IUnknown *)ps, p, sizeof p); shader_desc((IUnknown *)vs, v, sizeof v);
    tw("%5u %-4s pt%u n%-5u RT=%-16s DS=%-16s VP=%lu,%lu %lux%lu z%lu ab%lu sc%lu %s fvf=%lx | PS=%s | VS=%s",
       s_tcount++, kind, pt, prims, r, d, vp.X, vp.Y, vp.Width, vp.Height, z, ab, sc, ptv ? "POST-T" : "", fvf, p, v);
    if (rt) IDirect3DSurface9_Release(rt);
    if (ds) IDirect3DSurface9_Release(ds);
    if (ps) IDirect3DPixelShader9_Release(ps);
    if (vs) IDirect3DVertexShader9_Release(vs);
}

/* ======================= native-resolution HUD =======================
 * Driver: SF composes every frame into its own game-resolution "UI target" (a render-target texture):
 *   Clear(UI) -> [scene composite: PostProcessCombinerPixel] -> HUD/menu draws -> SetRenderTarget(PROXY)
 *   -> StretchRect(UI -> PROXY).
 * We learn the UI target from that final StretchRect. On later frames, at the first draw into the UI target:
 *   - composite draw: let it run at game resolution, upscale+sharpen the result into the canvas, then
 *   - (or directly, for menu frames without a composite) bind the canvas instead of the UI target, with a
 *     native depth buffer and scaled viewport/scissor/clear rects, so every HUD draw rasterises at output
 *     resolution. The game keeps seeing its own RT/DS/viewport through the Get* hooks.
 * At Present the canvas is copied to the backbuffer as-is. */
static HRESULT (WINAPI *o_SetDepthStencilSurface)(IDirect3DDevice9 *, IDirect3DSurface9 *);
static HRESULT (WINAPI *o_GetDepthStencilSurface)(IDirect3DDevice9 *, IDirect3DSurface9 **);
static HRESULT (WINAPI *o_GetRenderTarget)(IDirect3DDevice9 *, DWORD, IDirect3DSurface9 **);
static HRESULT (WINAPI *o_SetViewport)(IDirect3DDevice9 *, const D3DVIEWPORT9 *);
static HRESULT (WINAPI *o_GetViewport)(IDirect3DDevice9 *, D3DVIEWPORT9 *);
static HRESULT (WINAPI *o_SetScissorRect)(IDirect3DDevice9 *, const RECT *);
static HRESULT (WINAPI *o_SetTexture)(IDirect3DDevice9 *, DWORD, IDirect3DBaseTexture9 *);

static IDirect3DSurface9 *s_uiRT;          /* the game's UI target (non-owning; pointer identity) */
static IDirect3DBaseTexture9 *s_uiTex;     /* its container texture (non-owning) */
static IDirect3DSurface9 *s_gameRT0;       /* what the game believes is bound (non-owning) */
static IDirect3DSurface9 *s_gameDS;
static D3DVIEWPORT9 s_gameVP;
static RECT s_gameScissor;
static int s_mode;                         /* 0 idle, 1 armed (UI target cleared), 2 canvas active this frame */
static int s_bound;                        /* canvas currently bound as RT0 */
static IDirect3DSurface9 *s_cvRT, *s_cvDS;
static DWORD s_clrFlags, s_clrStencil; static D3DCOLOR s_clrColor; static float s_clrZ;
static int s_warnSync, s_hudFrames;

#define ACTIVE(dev) (!g_inPost && (dev) == g_dev)

static int hud_ok(void) { return g_cfg.hudNative && g_post.active && post_proxy() && g_post.gameW; }
static float sx(void) { return (float)(g_post.dest.right - g_post.dest.left) / g_post.gameW; }
static float sy(void) { return (float)(g_post.dest.bottom - g_post.dest.top) / g_post.gameH; }

static void apply_viewport(IDirect3DDevice9 *dev) {
    D3DVIEWPORT9 v = s_gameVP;
    float a = sx(), b = sy();
    DWORD x0 = (DWORD)(v.X * a + 0.5f), y0 = (DWORD)(v.Y * b + 0.5f);
    DWORD x1 = (DWORD)((v.X + v.Width) * a + 0.5f), y1 = (DWORD)((v.Y + v.Height) * b + 0.5f);
    v.X = x0; v.Y = y0; v.Width = x1 - x0; v.Height = y1 - y0;
    o_SetViewport(dev, &v);
}
static void apply_scissor(IDirect3DDevice9 *dev) {
    RECT r = { (LONG)(s_gameScissor.left * sx() + 0.5f), (LONG)(s_gameScissor.top * sy() + 0.5f),
               (LONG)(s_gameScissor.right * sx() + 0.5f), (LONG)(s_gameScissor.bottom * sy() + 0.5f) };
    o_SetScissorRect(dev, &r);
}

static void full_vp_of(IDirect3DSurface9 *s, D3DVIEWPORT9 *v) {
    D3DSURFACE_DESC d; memset(v, 0, sizeof *v); v->MaxZ = 1.0f;
    if (s && SUCCEEDED(IDirect3DSurface9_GetDesc(s, &d))) { v->Width = d.Width; v->Height = d.Height; }
}

static void bind_canvas(IDirect3DDevice9 *dev) {
    o_SetRenderTarget(dev, 0, s_cvRT);
    if (s_gameDS && s_cvDS) o_SetDepthStencilSurface(dev, s_cvDS);
    s_bound = 1;
    apply_viewport(dev);
    apply_scissor(dev);
}
/* restoreView: put back the game's viewport/scissor (when the game itself did not just change RT0,
   whose SetRenderTarget resets both to the full target anyway) */
static void unbind_canvas(IDirect3DDevice9 *dev, IDirect3DSurface9 *rt, int restoreView) {
    s_bound = 0;
    o_SetRenderTarget(dev, 0, rt);
    o_SetDepthStencilSurface(dev, s_gameDS);
    if (restoreView) { o_SetViewport(dev, &s_gameVP); o_SetScissorRect(dev, &s_gameScissor); }
}

static int ps_is_composite(IDirect3DDevice9 *dev) {
    IDirect3DPixelShader9 *ps = NULL; const char *nm = NULL; int r = 0;
    if (SUCCEEDED(IDirect3DDevice9_GetPixelShader(dev, &ps)) && ps) {
        if (shaders_lookup(ps, NULL, &nm) && nm && strstr(nm, "PostProcessCombiner")) r = 1;
        IDirect3DPixelShader9_Release(ps);
    }
    return r;
}

/* first draw into the UI target this frame */
static void activate(IDirect3DDevice9 *dev, int afterComposite) {
    D3DFORMAT dsf = D3DFMT_UNKNOWN; D3DSURFACE_DESC d;
    if (s_gameDS && SUCCEEDED(IDirect3DSurface9_GetDesc(s_gameDS, &d))) dsf = d.Format;
    if (!post_canvas(dev, dsf, &s_cvRT, &s_cvDS)) { s_mode = 0; return; }
    if (afterComposite) post_scene_to_canvas(dev, s_uiRT);
    bind_canvas(dev);
    /* the canvas starts like the cleared UI target: composite frames keep the upscaled scene colour */
    D3DVIEWPORT9 full = { 0, 0, (DWORD)(g_post.dest.right - g_post.dest.left), (DWORD)(g_post.dest.bottom - g_post.dest.top), 0.0f, 1.0f };
    o_SetViewport(dev, &full);
    DWORD f = s_clrFlags & (afterComposite ? (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL) : 0xFFFFFFFF);
    if (!s_cvDS || !s_gameDS) f &= ~(D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL);
    if (f) o_Clear(dev, 0, NULL, f, s_clrColor, s_clrZ, s_clrStencil);
    apply_viewport(dev);
    s_mode = 2;
}

static void after_draw(IDirect3DDevice9 *dev, int wasComposite) {
    if (s_mode == 1 && wasComposite && s_gameRT0 == s_uiRT) activate(dev, 1);
}
#define DRAW_PRE(dev) int comp_ = 0; \
    if (ACTIVE(dev) && s_mode == 1 && s_gameRT0 == s_uiRT) { comp_ = ps_is_composite(dev); if (!comp_) activate(dev, 0); }
#define DRAW_POST(dev) if (comp_ && ACTIVE(dev)) after_draw(dev, 1);

/* the game samples or copies its UI target while its content lives in the canvas: copy it back */
static void sync_back(IDirect3DDevice9 *dev) {
    if (!s_cvRT || !s_uiRT) return;
    int was = g_inPost; g_inPost = 1;
    o_StretchRect(dev, s_cvRT, NULL, s_uiRT, NULL, D3DTEXF_LINEAR);
    g_inPost = was;
    if (!s_warnSync++) LOGI("Native HUD: game read its UI target mid-frame; synced canvas back (once-per-event fallback)");
}

/* called at Present (before our post pass) */
void hud_present(IDirect3DDevice9 *dev, double secondsSinceFirst) {
    if (s_tracing) {
        tw("---- Present (%u calls)", s_tcount);
        prof_end(dev);
        CloseHandle(s_tf); s_tf = INVALID_HANDLE_VALUE; s_tracing = 0;
        LOGI("Frame trace written (%u calls)", s_tcount);
    }
    if (s_traceNext < s_ntrace && secondsSinceFirst >= s_traceTimes[s_traceNext]) {
        char p[MAX_PATH]; snprintf(p, sizeof p, "%sDSFRemaster_trace_%03d.txt", g_dir, s_traceTimes[s_traceNext]);
        s_tf = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
        s_traceNext++; s_tcount = 0;
        if (s_tf != INVALID_HANDLE_VALUE) { s_tracing = 1; tw("trace at %.1f s; proxy %p ui %p", secondsSinceFirst, (void *)post_proxy(), (void *)s_uiRT); prof_begin(dev); }
    }
    if (s_bound) unbind_canvas(dev, s_gameRT0 ? s_gameRT0 : post_proxy(), 1);
    g_canvasFrame = (s_mode == 2);
    if (g_canvasFrame && s_hudFrames++ == 0) LOGI("Native HUD active: UI drawn at %ldx%ld", g_post.dest.right - g_post.dest.left, g_post.dest.bottom - g_post.dest.top);
    s_mode = 0;
}

void hud_reset(void) {
    s_uiRT = NULL; s_uiTex = NULL; s_gameRT0 = NULL; s_gameDS = NULL;
    s_mode = 0; s_bound = 0; s_cvRT = s_cvDS = NULL; g_canvasFrame = 0;
}

/* ---------------- hooks ---------------- */
#define TRACE_ON(dev) (s_tracing && !g_inPost)

static HRESULT WINAPI hk_DrawPrimitive(IDirect3DDevice9 *dev, D3DPRIMITIVETYPE t, UINT start, UINT n) {
    if (TRACE_ON(dev)) trace_draw(dev, "DP", t, n);
    DRAW_PRE(dev)
    HRESULT hr = o_DrawPrimitive(dev, t, start, n);
    DRAW_POST(dev)
    return hr;
}
static HRESULT WINAPI hk_DrawIndexedPrimitive(IDirect3DDevice9 *dev, D3DPRIMITIVETYPE t, INT bv, UINT mi, UINT nv, UINT si, UINT n) {
    if (TRACE_ON(dev)) trace_draw(dev, "DIP", t, n);
    DRAW_PRE(dev)
    HRESULT hr = o_DrawIndexedPrimitive(dev, t, bv, mi, nv, si, n);
    DRAW_POST(dev)
    return hr;
}
static HRESULT WINAPI hk_DrawPrimitiveUP(IDirect3DDevice9 *dev, D3DPRIMITIVETYPE t, UINT n, const void *data, UINT stride) {
    if (TRACE_ON(dev)) {
        trace_draw(dev, "DPUP", t, n);
        DWORD fvf; if (pretransformed(dev, &fvf) && data && stride >= 16) {
            const float *f = (const float *)data;
            tw("        first vertex xyzw = %.1f %.1f %.3f %.3f", f[0], f[1], f[2], f[3]);
        }
    }
    DRAW_PRE(dev)
    HRESULT hr = o_DrawPrimitiveUP(dev, t, n, data, stride);
    DRAW_POST(dev)
    return hr;
}
static HRESULT WINAPI hk_DrawIndexedPrimitiveUP(IDirect3DDevice9 *dev, D3DPRIMITIVETYPE t, UINT mi, UINT nv, UINT n, const void *idx, D3DFORMAT f, const void *data, UINT stride) {
    if (TRACE_ON(dev)) trace_draw(dev, "DIUP", t, n);
    DRAW_PRE(dev)
    HRESULT hr = o_DrawIndexedPrimitiveUP(dev, t, mi, nv, n, idx, f, data, stride);
    DRAW_POST(dev)
    return hr;
}
static HRESULT WINAPI hk_Clear(IDirect3DDevice9 *dev, DWORD cnt, const D3DRECT *r, DWORD flags, D3DCOLOR c, float z, DWORD s) {
    if (TRACE_ON(dev)) {
        IDirect3DSurface9 *rt = NULL; IDirect3DDevice9_GetRenderTarget(dev, 0, &rt);
        char d[48]; surf_desc(rt, d, sizeof d); if (rt) IDirect3DSurface9_Release(rt);
        tw("%5u CLR  flags=%lx rects=%lu RT=%s color=%08lx", s_tcount++, flags, cnt, d, c);
    }
    if (ACTIVE(dev)) {
        if (s_mode == 0 && s_uiRT && s_gameRT0 == s_uiRT && (flags & D3DCLEAR_TARGET) && hud_ok()) {
            s_mode = 1; s_clrFlags = flags; s_clrColor = c; s_clrZ = z; s_clrStencil = s;
        } else if (s_bound && cnt && r) {
            D3DRECT tmp[16]; DWORD n = cnt > 16 ? 16 : cnt;
            for (DWORD i = 0; i < n; i++) {
                tmp[i].x1 = (LONG)(r[i].x1 * sx() + 0.5f); tmp[i].y1 = (LONG)(r[i].y1 * sy() + 0.5f);
                tmp[i].x2 = (LONG)(r[i].x2 * sx() + 0.5f); tmp[i].y2 = (LONG)(r[i].y2 * sy() + 0.5f);
            }
            return o_Clear(dev, n, tmp, flags, c, z, s);
        }
    }
    return o_Clear(dev, cnt, r, flags, c, z, s);
}
static HRESULT WINAPI hk_StretchRect(IDirect3DDevice9 *dev, IDirect3DSurface9 *src, const RECT *sr, IDirect3DSurface9 *dst, const RECT *dr, D3DTEXTUREFILTERTYPE f) {
    if (TRACE_ON(dev)) {
        char a[48], b[48]; surf_desc(src, a, sizeof a); surf_desc(dst, b, sizeof b);
        tw("%5u SR   %s -> %s filter %u", s_tcount++, a, b, f);
    }
    if (ACTIVE(dev) && src && dst) {
        if (dst == post_proxy() && src != s_uiRT && g_cfg.hudNative) {
            D3DSURFACE_DESC d; IDirect3DBaseTexture9 *t = NULL;
            if (SUCCEEDED(IDirect3DSurface9_GetDesc(src, &d)) && d.Width == g_post.gameW && d.Height == g_post.gameH &&
                d.MultiSampleType == D3DMULTISAMPLE_NONE &&
                SUCCEEDED(IDirect3DSurface9_GetContainer(src, &kIID_Tex9, (void **)&t)) && t) {
                s_uiRT = src; s_uiTex = t; IDirect3DBaseTexture9_Release(t);
                LOGI("Native HUD: UI target identified (%ux%u fmt %u)", d.Width, d.Height, d.Format);
            }
        } else if (s_mode == 2 && src == s_uiRT && dst != post_proxy()) {
            sync_back(dev);
        } else if (s_mode == 2 && src == s_uiRT && dst == post_proxy()) {
            return D3D_OK;   /* end-of-frame copy is redundant: the frame lives in the canvas */
        }
    }
    return o_StretchRect(dev, src, sr, dst, dr, f);
}
static HRESULT WINAPI hk_SetRenderTarget(IDirect3DDevice9 *dev, DWORD i, IDirect3DSurface9 *s) {
    if (TRACE_ON(dev)) {
        char a[48]; surf_desc(s, a, sizeof a); tw("%5u SRT  [%lu] = %s", s_tcount++, i, a);
        if (i == 0) prof_mark(dev, a);
    }
    if (ACTIVE(dev) && i == 0) {
        s_gameRT0 = s;
        full_vp_of(s, &s_gameVP);   /* D3D9 resets viewport and scissor to the new target */
        s_gameScissor.left = s_gameScissor.top = 0;
        s_gameScissor.right = (LONG)s_gameVP.Width; s_gameScissor.bottom = (LONG)s_gameVP.Height;
        if (s && s_mode == 2 && s == s_uiRT) { bind_canvas(dev); return D3D_OK; }
        if (s_bound) { unbind_canvas(dev, s, 0); return D3D_OK; }
    }
    return o_SetRenderTarget(dev, i, s);
}
static HRESULT WINAPI hk_GetRenderTarget(IDirect3DDevice9 *dev, DWORD i, IDirect3DSurface9 **out) {
    if (ACTIVE(dev) && s_bound && i == 0 && out && s_gameRT0) { IDirect3DSurface9_AddRef(s_gameRT0); *out = s_gameRT0; return D3D_OK; }
    return o_GetRenderTarget(dev, i, out);
}
static HRESULT WINAPI hk_SetDepthStencilSurface(IDirect3DDevice9 *dev, IDirect3DSurface9 *ds) {
    if (ACTIVE(dev)) {
        s_gameDS = ds;
        if (s_bound && ds && s_cvDS) return o_SetDepthStencilSurface(dev, s_cvDS);
    }
    return o_SetDepthStencilSurface(dev, ds);
}
static HRESULT WINAPI hk_GetDepthStencilSurface(IDirect3DDevice9 *dev, IDirect3DSurface9 **out) {
    if (ACTIVE(dev) && s_bound && out) {
        if (!s_gameDS) { *out = NULL; return D3DERR_NOTFOUND; }
        IDirect3DSurface9_AddRef(s_gameDS); *out = s_gameDS; return D3D_OK;
    }
    return o_GetDepthStencilSurface(dev, out);
}
static HRESULT WINAPI hk_SetViewport(IDirect3DDevice9 *dev, const D3DVIEWPORT9 *vp) {
    if (ACTIVE(dev) && vp) {
        s_gameVP = *vp;
        if (s_bound) { apply_viewport(dev); return D3D_OK; }
    }
    return o_SetViewport(dev, vp);
}
static HRESULT WINAPI hk_GetViewport(IDirect3DDevice9 *dev, D3DVIEWPORT9 *vp) {
    if (ACTIVE(dev) && s_bound && vp) { *vp = s_gameVP; return D3D_OK; }
    return o_GetViewport(dev, vp);
}
static HRESULT WINAPI hk_SetScissorRect(IDirect3DDevice9 *dev, const RECT *r) {
    if (ACTIVE(dev) && r) {
        s_gameScissor = *r;
        if (s_bound) { apply_scissor(dev); return D3D_OK; }
    }
    return o_SetScissorRect(dev, r);
}
static HRESULT WINAPI hk_SetTexture(IDirect3DDevice9 *dev, DWORD st, IDirect3DBaseTexture9 *t) {
    if (ACTIVE(dev) && t && s_mode == 2 && t == s_uiTex) sync_back(dev);
    return o_SetTexture(dev, st, t);
}

static void hk(void **slot, void *hook, void **orig, const char *name) {
    if (*orig) return;
    if (detour_install(*slot, hook, orig)) LOGV("hooked %s", name);
    else LOGE("could not hook %s", name);
}

void hud_install(IDirect3DDevice9 *dev) {
    char s[64]; ini_str("Debug", "TraceAt", "", s, sizeof s);
    for (char *p = s; *p && s_ntrace < 8; ) {
        int v = atoi(p); if (v > 0) s_traceTimes[s_ntrace++] = v;
        while (*p && *p != ',') p++;
        if (*p == ',') p++;
    }
    if (!s_ntrace && !g_cfg.hudNative) return;
    IDirect3DDevice9Vtbl *vt = dev->lpVtbl;
    hk((void **)&vt->DrawPrimitive, (void *)hk_DrawPrimitive, (void **)&o_DrawPrimitive, "DrawPrimitive");
    hk((void **)&vt->DrawIndexedPrimitive, (void *)hk_DrawIndexedPrimitive, (void **)&o_DrawIndexedPrimitive, "DrawIndexedPrimitive");
    hk((void **)&vt->DrawPrimitiveUP, (void *)hk_DrawPrimitiveUP, (void **)&o_DrawPrimitiveUP, "DrawPrimitiveUP");
    hk((void **)&vt->DrawIndexedPrimitiveUP, (void *)hk_DrawIndexedPrimitiveUP, (void **)&o_DrawIndexedPrimitiveUP, "DrawIndexedPrimitiveUP");
    hk((void **)&vt->Clear, (void *)hk_Clear, (void **)&o_Clear, "Clear");
    hk((void **)&vt->StretchRect, (void *)hk_StretchRect, (void **)&o_StretchRect, "StretchRect");
    hk((void **)&vt->SetRenderTarget, (void *)hk_SetRenderTarget, (void **)&o_SetRenderTarget, "SetRenderTarget");
    hk((void **)&vt->GetRenderTarget, (void *)hk_GetRenderTarget, (void **)&o_GetRenderTarget, "GetRenderTarget");
    hk((void **)&vt->SetDepthStencilSurface, (void *)hk_SetDepthStencilSurface, (void **)&o_SetDepthStencilSurface, "SetDepthStencilSurface");
    hk((void **)&vt->GetDepthStencilSurface, (void *)hk_GetDepthStencilSurface, (void **)&o_GetDepthStencilSurface, "GetDepthStencilSurface");
    hk((void **)&vt->SetViewport, (void *)hk_SetViewport, (void **)&o_SetViewport, "SetViewport");
    hk((void **)&vt->GetViewport, (void *)hk_GetViewport, (void **)&o_GetViewport, "GetViewport");
    hk((void **)&vt->SetScissorRect, (void *)hk_SetScissorRect, (void **)&o_SetScissorRect, "SetScissorRect");
    hk((void **)&vt->SetTexture, (void *)hk_SetTexture, (void **)&o_SetTexture, "SetTexture");
    int all = o_DrawPrimitive && o_DrawIndexedPrimitive && o_DrawPrimitiveUP && o_DrawIndexedPrimitiveUP && o_Clear &&
              o_StretchRect && o_SetRenderTarget && o_GetRenderTarget && o_SetDepthStencilSurface &&
              o_GetDepthStencilSurface && o_SetViewport && o_GetViewport && o_SetScissorRect && o_SetTexture;
    if (!all && g_cfg.hudNative) { g_cfg.hudNative = 0; LOGE("Native HUD disabled: not all draw-state functions could be hooked"); }
    LOGI("Draw hooks installed (trace times: %d, native HUD: %d)", s_ntrace, g_cfg.hudNative);
}
