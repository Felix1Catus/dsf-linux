/* DSFRemaster - proxy backbuffer + upscaling (FSR1 EASU / Lanczos2 / bilinear) + RCAS sharpen + grade.
 *
 * The game renders into a low-res proxy render target (returned from GetBackBuffer and bound as RT0).
 * At Present we run:  [MSAA resolve] -> upscale pass -> final pass (RCAS + optional grade/grain) -> real backbuffer.
 *
 * EASU/RCAS are ports of AMD FidelityFX Super Resolution 1.0 (MIT license, (c) 2021 Advanced Micro Devices)
 * to ps_3_0 (no gather: explicit point fetches at texel centres). */
#include "common.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "hlsl.h"

/* ---------------- resources ---------------- */
static IDirect3DVertexShader9 *s_vs;
static IDirect3DVertexDeclaration9 *s_decl;
static IDirect3DPixelShader9 *s_psUp, *s_psFinal, *s_psFxaa, *s_psCR;
static IDirect3DTexture9 *s_aaTex; static IDirect3DSurface9 *s_aaSurf;
static int s_upFilter = -1;            /* filter actually available */
static int s_shadersTried;

static IDirect3DTexture9 *s_lowTex, *s_midTex;
static IDirect3DSurface9 *s_lowSurf, *s_midSurf, *s_msRT, *s_proxy, *s_depth;
static IDirect3DStateBlock9 *s_sb;
static unsigned s_frame;
static int s_errLogged;

IDirect3DSurface9 *post_proxy(void) { return s_proxy; }
static void canvas_release(void);
int post_filter_now(void) {
    if (s_upFilter == UPF_AUTO) return gpu_want_easu() && s_psUp ? UPF_EASU : s_psCR ? UPF_CATMULL : UPF_BILINEAR;
    return s_upFilter;
}

#define SAFE_RELEASE(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)

static void *compile(const char *src, const char *target, const char *defines, size_t *len) {
    char err[1024] = "";
    size_t n = strlen(src) + (defines ? strlen(defines) : 0) + 1;
    char *full = (char *)malloc(n);
    if (!full) return NULL;
    full[0] = 0; if (defines) strcat(full, defines); strcat(full, src);
    /* on-disk cache: FSR1 EASU takes several seconds to compile with d3dcompiler_47 */
    char cdir[MAX_PATH], cpath[MAX_PATH];
    snprintf(cdir, sizeof cdir, "%sshadercache", g_dir);
    uint64_t key = fnv1a64(full, strlen(full)) ^ (fnv1a64(target, strlen(target)) * 31);
    snprintf(cpath, sizeof cpath, "%s\\%016llx.cso", cdir, (unsigned long long)key);
    HANDLE f = CreateFileA(cpath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD sz = GetFileSize(f, NULL), rd = 0; void *buf = sz && sz < (1u << 20) ? malloc(sz) : NULL;
        int ok = buf && ReadFile(f, buf, sz, &rd, NULL) && rd == sz && ((DWORD *)buf)[0] >> 16 >= 0xFFFE;
        CloseHandle(f);
        if (ok) { free(full); *len = sz; return buf; }
        free(buf);
    }
    void *code = dx_compile(full, strlen(full), "DSFRemaster", "main", target, len, err, sizeof err);
    free(full);
    if (!code) { LOGE("Shader compile (%s) failed: %s", target, err); return NULL; }
    CreateDirectoryA(cdir, NULL);
    f = CreateFileA(cpath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(f, code, (DWORD)*len, &w, NULL); CloseHandle(f); }
    return code;
}

static IDirect3DPixelShader9 *make_ps(IDirect3DDevice9 *dev, const char *src, const char *defines, const char *name) {
    size_t len; void *code = compile(src, "ps_3_0", defines, &len);
    if (!code) return NULL;
    IDirect3DPixelShader9 *ps = NULL;
    HRESULT hr = d3d_create_ps(dev, (const DWORD *)code, &ps);
    dx_free(code);
    if (FAILED(hr)) { LOGE("CreatePixelShader(%s) failed 0x%08lx", name, hr); return NULL; }
    LOGI("Compiled %s (%u bytes)", name, (unsigned)len);
    return ps;
}

int post_init_shaders(IDirect3DDevice9 *dev) {
    if (s_shadersTried) return s_vs != NULL;
    s_shadersTried = 1;
    if (!g_cfg.upscale && !g_cfg.sharpen && !g_cfg.grade) return 0;
    if (!dx_load()) { LOGE("d3dcompiler_47.dll not available: upscaling falls back to bilinear, no sharpening"); s_upFilter = UPF_BILINEAR; return 0; }

    size_t len; void *code = compile(kVS, "vs_3_0", NULL, &len);
    if (code) { d3d_create_vs(dev, (const DWORD *)code, &s_vs); dx_free(code); }
    D3DVERTEXELEMENT9 el[] = { { 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
    IDirect3DDevice9_CreateVertexDeclaration(dev, el, &s_decl);
    if (!s_vs || !s_decl) { LOGE("Post vertex shader setup failed"); s_upFilter = UPF_BILINEAR; return 0; }

    s_upFilter = g_cfg.upFilter;
    if (s_upFilter == UPF_AUTO && !(s_psUp = make_ps(dev, kEASU, NULL, "FSR1 EASU"))) s_upFilter = UPF_BILINEAR;
    if (s_upFilter == UPF_EASU && !(s_psUp = make_ps(dev, kEASU, NULL, "FSR1 EASU"))) s_upFilter = UPF_LANCZOS;
    if (s_upFilter == UPF_LANCZOS && !(s_psUp = make_ps(dev, kLanczos, NULL, "Lanczos2"))) s_upFilter = UPF_BILINEAR;
    if (g_cfg.sharpen || g_cfg.grade) {
        char defs[64];
        snprintf(defs, sizeof defs, "#define SHARPEN %d\n#define GRADE %d\n", g_cfg.sharpen ? 1 : 0, g_cfg.grade ? 1 : 0);
        s_psFinal = make_ps(dev, kFinal, defs, g_cfg.sharpen ? (g_cfg.grade ? "RCAS+grade" : "RCAS") : "grade");
    }
    if (g_cfg.aa) s_psFxaa = make_ps(dev, kFXAA, NULL, "FXAA");
    if (s_upFilter == UPF_AUTO || s_upFilter == UPF_CATMULL) {
        s_psCR = make_ps(dev, kCatmull, NULL, "Catmull-Rom");
        if (!s_psCR && s_upFilter == UPF_CATMULL) s_upFilter = UPF_BILINEAR;
    }
    const char *names[] = { "FSR1 EASU", "Lanczos2", "bilinear", "auto (EASU / Catmull-Rom by GPU headroom)", "Catmull-Rom" };
    LOGI("Upscale filter: %s; final pass: %s; anti-aliasing: %s", names[s_upFilter], s_psFinal ? "yes" : "no", s_psFxaa ? "FXAA" : "off");
    return 1;
}

static int dest_w(void) { return g_post.dest.right - g_post.dest.left; }
static int dest_h(void) { return g_post.dest.bottom - g_post.dest.top; }
static int scaling(void) { return dest_w() != (int)g_post.gameW || dest_h() != (int)g_post.gameH; }

int post_create(IDirect3DDevice9 *dev) {
    HRESULT hr;
    D3DFORMAT fmt = g_post.fmt;
    hr = IDirect3DDevice9_CreateTexture(dev, g_post.gameW, g_post.gameH, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &s_lowTex, NULL);
    if (FAILED(hr)) { LOGE("Create low-res RT %ux%u fmt %u failed 0x%08lx", g_post.gameW, g_post.gameH, fmt, hr); return 0; }
    IDirect3DTexture9_GetSurfaceLevel(s_lowTex, 0, &s_lowSurf);
    if (g_post.ms != D3DMULTISAMPLE_NONE) {
        hr = IDirect3DDevice9_CreateRenderTarget(dev, g_post.gameW, g_post.gameH, fmt, g_post.ms, g_post.msq, FALSE, &s_msRT, NULL);
        if (FAILED(hr)) { LOGE("Create MSAA RT failed 0x%08lx", hr); return 0; }
        s_proxy = s_msRT;
    } else {
        s_proxy = s_lowSurf;
    }
    if (g_post.wantDepth) {
        hr = IDirect3DDevice9_CreateDepthStencilSurface(dev, g_post.gameW, g_post.gameH, g_post.depthFmt, g_post.ms, g_post.msq, FALSE, &s_depth, NULL);
        if (FAILED(hr)) { LOGE("Create depth %u failed 0x%08lx", g_post.depthFmt, hr); return 0; }
    }
    if (s_psFxaa) {
        hr = IDirect3DDevice9_CreateTexture(dev, g_post.gameW, g_post.gameH, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &s_aaTex, NULL);
        if (FAILED(hr)) { LOGE("Create FXAA RT failed 0x%08lx - FXAA off", hr); s_aaTex = NULL; }
        else IDirect3DTexture9_GetSurfaceLevel(s_aaTex, 0, &s_aaSurf);
    }
    if (scaling() && s_psFinal) {
        hr = IDirect3DDevice9_CreateTexture(dev, dest_w(), dest_h(), 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &s_midTex, NULL);
        if (FAILED(hr)) { LOGE("Create intermediate RT failed 0x%08lx", hr); return 0; }
        IDirect3DTexture9_GetSurfaceLevel(s_midTex, 0, &s_midSurf);
    }

    /* The game starts out rendering into the proxy */
    IDirect3DDevice9_SetRenderTarget(dev, 0, s_proxy);
    if (s_depth) IDirect3DDevice9_SetDepthStencilSurface(dev, s_depth);
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET | (s_depth ? D3DCLEAR_ZBUFFER : 0), 0, 1.0f, 0);
    s_errLogged = 0;
    return 1;
}

void post_release(IDirect3DDevice9 *dev) {
    if (dev && s_proxy) {
        IDirect3DSurface9 *bb = NULL;
        if (SUCCEEDED(d3d_real_backbuffer(dev, &bb)) && bb) {
            IDirect3DDevice9_SetRenderTarget(dev, 0, bb);
            IDirect3DSurface9_Release(bb);
        }
        if (s_depth) IDirect3DDevice9_SetDepthStencilSurface(dev, NULL);
        IDirect3DDevice9_SetTexture(dev, 0, NULL);
    }
    SAFE_RELEASE(s_sb);
    s_proxy = NULL;
    SAFE_RELEASE(s_msRT);
    SAFE_RELEASE(s_midSurf); SAFE_RELEASE(s_midTex);
    SAFE_RELEASE(s_aaSurf); SAFE_RELEASE(s_aaTex);
    if (s_lowSurf) {
        ULONG left = IDirect3DSurface9_Release(s_lowSurf); s_lowSurf = NULL;
        if (left > 1) LOGI("Note: game still holds %lu reference(s) to the proxy backbuffer", left - 1);
    }
    SAFE_RELEASE(s_lowTex);
    SAFE_RELEASE(s_depth);
    canvas_release();
}

void post_shutdown(void) {
    SAFE_RELEASE(s_psUp); SAFE_RELEASE(s_psFinal); SAFE_RELEASE(s_psFxaa); SAFE_RELEASE(s_psCR); SAFE_RELEASE(s_vs); SAFE_RELEASE(s_decl);
}

/* Explicit save/restore of everything the passes touch (the device is not PURE, so Get* works).
   We do not rely on state blocks: the engine filters redundant state changes, so any leaked state
   (e.g. Z disabled) would silently break the next frame. */
static const D3DSAMPLERSTATETYPE kSamp[] = { D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER, D3DSAMP_ADDRESSU,
    D3DSAMP_ADDRESSV, D3DSAMP_SRGBTEXTURE, D3DSAMP_MAXMIPLEVEL, D3DSAMP_MIPMAPLODBIAS };
static const D3DRENDERSTATETYPE kRS[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE,
    D3DRS_CULLMODE, D3DRS_SCISSORTESTENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE,
    D3DRS_FILLMODE, D3DRS_FOGENABLE, D3DRS_CLIPPLANEENABLE, D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_TWOSIDEDSTENCILMODE,
    D3DRS_MULTISAMPLEANTIALIAS };
#define NSAMP (sizeof kSamp / sizeof *kSamp)
#define NRS (sizeof kRS / sizeof *kRS)

typedef struct Saved {
    IDirect3DSurface9 *rt[4], *ds;
    IDirect3DVertexShader9 *vs; IDirect3DPixelShader9 *ps;
    IDirect3DVertexDeclaration9 *decl; DWORD fvf;
    IDirect3DVertexBuffer9 *vb; UINT vbOff, vbStride;
    IDirect3DBaseTexture9 *tex;
    DWORD samp[NSAMP], rs[NRS];
    D3DVIEWPORT9 vp;
    float psc[4 * 5];
} Saved;

static void state_save(IDirect3DDevice9 *dev, Saved *v) {
    memset(v, 0, sizeof *v);
    for (DWORD i = 0; i < 4; i++) if (FAILED(IDirect3DDevice9_GetRenderTarget(dev, i, &v->rt[i]))) v->rt[i] = NULL;
    IDirect3DDevice9_GetDepthStencilSurface(dev, &v->ds);
    IDirect3DDevice9_GetVertexShader(dev, &v->vs);
    IDirect3DDevice9_GetPixelShader(dev, &v->ps);
    IDirect3DDevice9_GetVertexDeclaration(dev, &v->decl);
    IDirect3DDevice9_GetFVF(dev, &v->fvf);
    IDirect3DDevice9_GetStreamSource(dev, 0, &v->vb, &v->vbOff, &v->vbStride);
    IDirect3DDevice9_GetTexture(dev, 0, &v->tex);
    for (unsigned i = 0; i < NSAMP; i++) IDirect3DDevice9_GetSamplerState(dev, 0, kSamp[i], &v->samp[i]);
    for (unsigned i = 0; i < NRS; i++) IDirect3DDevice9_GetRenderState(dev, kRS[i], &v->rs[i]);
    IDirect3DDevice9_GetViewport(dev, &v->vp);
    IDirect3DDevice9_GetPixelShaderConstantF(dev, 0, v->psc, 5);
}

#define REL(p) do { if (p) IUnknown_Release((IUnknown *)(p)); } while (0)
static void state_restore(IDirect3DDevice9 *dev, Saved *v) {
    /* render targets first: SetRenderTarget resets the viewport */
    IDirect3DDevice9_SetRenderTarget(dev, 0, v->rt[0] ? v->rt[0] : s_proxy);
    for (DWORD i = 1; i < 4; i++) if (v->rt[i]) IDirect3DDevice9_SetRenderTarget(dev, i, v->rt[i]);
    IDirect3DDevice9_SetDepthStencilSurface(dev, v->ds);
    IDirect3DDevice9_SetVertexShader(dev, v->vs);
    IDirect3DDevice9_SetPixelShader(dev, v->ps);
    if (v->fvf) IDirect3DDevice9_SetFVF(dev, v->fvf); else IDirect3DDevice9_SetVertexDeclaration(dev, v->decl);
    IDirect3DDevice9_SetStreamSource(dev, 0, v->vb, v->vbOff, v->vbStride);
    IDirect3DDevice9_SetTexture(dev, 0, v->tex);
    for (unsigned i = 0; i < NSAMP; i++) d3d_set_sampler(dev, 0, kSamp[i], v->samp[i]);
    for (unsigned i = 0; i < NRS; i++) IDirect3DDevice9_SetRenderState(dev, kRS[i], v->rs[i]);
    IDirect3DDevice9_SetViewport(dev, &v->vp);
    IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, v->psc, 5);
    for (int i = 0; i < 4; i++) REL(v->rt[i]);
    REL(v->ds); REL(v->vs); REL(v->ps); REL(v->decl); REL(v->vb); REL(v->tex);
}

static void state_verify(IDirect3DDevice9 *dev, const Saved *before) {
    static int done; if (done) return; done = 1;
    int bad = 0;
    for (unsigned i = 0; i < NRS; i++) {
        DWORD v = 0; IDirect3DDevice9_GetRenderState(dev, kRS[i], &v);
        if (v != before->rs[i]) { LOGE("state leak: render state %d = %lu, expected %lu", kRS[i], v, before->rs[i]); bad++; }
    }
    D3DVIEWPORT9 vp; IDirect3DDevice9_GetViewport(dev, &vp);
    if (memcmp(&vp, &before->vp, sizeof vp)) { LOGE("state leak: viewport"); bad++; }
    LOGI("Post pass state restore verified (%d mismatches)", bad);
}

static void draw(IDirect3DDevice9 *dev, IDirect3DPixelShader9 *ps, IDirect3DTexture9 *src, UINT srcW, UINT srcH,
                 IDirect3DSurface9 *rt, const RECT *r, int offsetIsRect, const float *c0, const float *c2) {
    IDirect3DDevice9_SetRenderTarget(dev, 0, rt);
    D3DVIEWPORT9 vp = { (DWORD)r->left, (DWORD)r->top, (DWORD)(r->right - r->left), (DWORD)(r->bottom - r->top), 0.0f, 1.0f };
    IDirect3DDevice9_SetViewport(dev, &vp);
    IDirect3DDevice9_SetPixelShader(dev, ps);
    IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)src);
    float c[4 * 5] = { 0 };
    if (c0) memcpy(c, c0, 16);
    c[4] = 1.0f / srcW; c[5] = 1.0f / srcH; c[6] = (float)srcW; c[7] = (float)srcH;
    if (c2) memcpy(c + 8, c2, 16);
    c[12] = (float)(s_frame % 1024);
    c[16] = offsetIsRect ? (float)r->left : 0.0f; c[17] = offsetIsRect ? (float)r->top : 0.0f;
    IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, c, 5);
    static const float tri[6] = { -1.0f, -1.0f, -1.0f, 3.0f, 3.0f, -1.0f };
    IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1, tri, 8);
}

/* ---------------- native-resolution HUD canvas ----------------
   hud.c redirects the game's UI render target to this dest-size canvas; the scene is upscaled into it
   mid-frame and the HUD then rasterises at output resolution on top. */
static IDirect3DTexture9 *s_canvasTex;
static IDirect3DSurface9 *s_canvasSurf, *s_canvasDS;
static D3DFORMAT s_canvasDSFmt;
static int s_canvasFailed, s_canvasIsBB;
volatile int g_canvasFrame;          /* set by hud.c at Present when this frame's image is in the canvas */

int post_canvas(IDirect3DDevice9 *dev, D3DFORMAT dsFmt, IDirect3DSurface9 **rt, IDirect3DSurface9 **ds) {
    if (s_canvasFailed || !s_proxy) return 0;
    if (s_canvasIsBB) {   /* current backbuffer (they rotate with more than one) */
        SAFE_RELEASE(s_canvasSurf);
        if (FAILED(d3d_real_backbuffer(dev, &s_canvasSurf)) || !s_canvasSurf) { s_canvasIsBB = 0; s_canvasSurf = NULL; }
    }
    if (s_canvasDS && dsFmt != D3DFMT_UNKNOWN && dsFmt != s_canvasDSFmt) SAFE_RELEASE(s_canvasDS);
    if (!s_canvasSurf) {
        /* image fills the screen: draw straight into the real backbuffer (saves a full-screen copy) */
        RECT full = { 0, 0, (LONG)g_post.outW, (LONG)g_post.outH };
        if (EqualRect(&full, &g_post.dest) && !ini_int("Debug", "CanvasTexture", 0) &&
            SUCCEEDED(d3d_real_backbuffer(dev, &s_canvasSurf)) && s_canvasSurf) {
            s_canvasIsBB = 1;
            LOGI("HUD canvas = backbuffer (%dx%d)", dest_w(), dest_h());
        }
    }
    if (!s_canvasSurf) {
        s_canvasIsBB = 0;
        HRESULT hr = IDirect3DDevice9_CreateTexture(dev, dest_w(), dest_h(), 1, D3DUSAGE_RENDERTARGET, g_post.fmt, D3DPOOL_DEFAULT, &s_canvasTex, NULL);
        if (FAILED(hr)) { LOGE("HUD canvas %dx%d failed 0x%08lx - native HUD off", dest_w(), dest_h(), hr); s_canvasFailed = 1; return 0; }
        IDirect3DTexture9_GetSurfaceLevel(s_canvasTex, 0, &s_canvasSurf);
        LOGI("HUD canvas %dx%d created", dest_w(), dest_h());
    }
    if (!s_canvasDS && dsFmt != D3DFMT_UNKNOWN) {
        HRESULT hr = IDirect3DDevice9_CreateDepthStencilSurface(dev, dest_w(), dest_h(), dsFmt, D3DMULTISAMPLE_NONE, 0, FALSE, &s_canvasDS, NULL);
        if (FAILED(hr)) { LOGE("HUD canvas depth (fmt %u) failed 0x%08lx - native HUD off", dsFmt, hr); s_canvasFailed = 1; return 0; }
        s_canvasDSFmt = dsFmt;
    }
    *rt = s_canvasSurf; *ds = s_canvasDS;
    return 1;
}

static void canvas_release(void) { SAFE_RELEASE(s_canvasSurf); SAFE_RELEASE(s_canvasTex); SAFE_RELEASE(s_canvasDS); s_canvasIsBB = 0; }
int post_canvas_is_backbuffer(void) { return s_canvasIsBB; }

/* fixed-function-free state for our full-screen passes */
static void pass_setup(IDirect3DDevice9 *dev) {
    IDirect3DDevice9_SetDepthStencilSurface(dev, NULL);
    IDirect3DDevice9_SetVertexShader(dev, s_vs);
    IDirect3DDevice9_SetVertexDeclaration(dev, s_decl);
    d3d_set_sampler(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d3d_set_sampler(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d3d_set_sampler(dev, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    d3d_set_sampler(dev, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d3d_set_sampler(dev, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    d3d_set_sampler(dev, 0, D3DSAMP_SRGBTEXTURE, FALSE);
    d3d_set_sampler(dev, 0, D3DSAMP_MAXMIPLEVEL, 0);
    d3d_set_sampler(dev, 0, D3DSAMP_MIPMAPLODBIAS, 0);
    for (unsigned i = 0; i < NRS; i++) {
        DWORD v = 0;
        switch (kRS[i]) {
        case D3DRS_CULLMODE: v = D3DCULL_NONE; break;
        case D3DRS_COLORWRITEENABLE: v = 0xF; break;
        case D3DRS_FILLMODE: v = D3DFILL_SOLID; break;
        default: v = 0;
        }
        IDirect3DDevice9_SetRenderState(dev, kRS[i], v);
    }
}

/* upscale (if needed) + final pass: src (game resolution) -> dst rectangle */
static void run_passes(IDirect3DDevice9 *dev, IDirect3DTexture9 *srcTex, IDirect3DSurface9 *srcSurf,
                       IDirect3DSurface9 *dst, const RECT *dstRect) {
    float rc[4] = { exp2f(-(g_cfg.sharpness < 0 ? 0 : g_cfg.sharpness)), g_cfg.denoise ? 1.0f : 0.0f, 0, 0 };
    float gr[4] = { g_cfg.warmth, g_cfg.contrast, g_cfg.saturation, g_cfg.grain };
    RECT midRect = { 0, 0, dest_w(), dest_h() };
    if (s_psFxaa && s_aaSurf) {   /* anti-alias the scene at game resolution, before upscaling */
        d3d_set_sampler(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        d3d_set_sampler(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        float ca[4] = { g_cfg.aaSubpix, 0.166f, 0.0833f, 0.0f };
        RECT ar = { 0, 0, (LONG)g_post.gameW, (LONG)g_post.gameH };
        draw(dev, s_psFxaa, srcTex, g_post.gameW, g_post.gameH, s_aaSurf, &ar, 0, ca, NULL);
        d3d_set_sampler(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        d3d_set_sampler(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        srcTex = s_aaTex; srcSurf = s_aaSurf;
    }
    gpu_mark_up(dev, 0);
    if (scaling()) {
        IDirect3DSurface9 *upTarget = s_psFinal && s_midSurf ? s_midSurf : dst;
        const RECT *upRect = upTarget == dst ? dstRect : &midRect;
        int flt = post_filter_now();
        if (flt == UPF_CATMULL && s_psCR) {
            float sx = (float)g_post.gameW / dest_w(), sy = (float)g_post.gameH / dest_h();
            float c0[4] = { sx, sy, 0.5f * sx - 0.5f, 0.5f * sy - 0.5f };
            d3d_set_sampler(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            d3d_set_sampler(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            draw(dev, s_psCR, srcTex, g_post.gameW, g_post.gameH, upTarget, upRect, 1, c0, NULL);
            d3d_set_sampler(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            d3d_set_sampler(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        } else if (flt == UPF_BILINEAR || !s_psUp) {
            IDirect3DDevice9_StretchRect(dev, srcSurf, NULL, upTarget, upRect, D3DTEXF_LINEAR);
        } else {
            float sx = (float)g_post.gameW / dest_w(), sy = (float)g_post.gameH / dest_h();
            float c0[4] = { sx, sy, 0.5f * sx - 0.5f, 0.5f * sy - 0.5f };
            float c2[4] = { g_cfg.flatThreshold, 0, 0, 0 };
            draw(dev, s_psUp, srcTex, g_post.gameW, g_post.gameH, upTarget, upRect, 1, c0, c2);
        }
        gpu_mark_up(dev, 1);
        if (upTarget == s_midSurf)
            draw(dev, s_psFinal, s_midTex, dest_w(), dest_h(), dst, dstRect, 1, rc, gr);
    } else if (s_psFinal) {
        gpu_mark_up(dev, 1);
        draw(dev, s_psFinal, srcTex, g_post.gameW, g_post.gameH, dst, dstRect, 1, rc, gr);
    } else {
        IDirect3DDevice9_StretchRect(dev, srcSurf, NULL, dst, dstRect, D3DTEXF_NONE);
    }
}

/* Mid-frame (inside the game's BeginScene): upscale + sharpen the game's UI target (holding just the
   composited 3D scene) into the canvas. All state is restored afterwards. */
int post_scene_to_canvas(IDirect3DDevice9 *dev, IDirect3DSurface9 *src) {
    if (!s_canvasSurf || !src) return 0;
    IDirect3DTexture9 *tex = NULL;
    if (FAILED(IDirect3DSurface9_GetContainer(src, &kIID_Tex9, (void **)&tex)) || !tex) return 0;
    g_inPost = 1;
    Saved sv; state_save(dev, &sv);
    for (DWORD i = 1; i < 4; i++) if (sv.rt[i]) IDirect3DDevice9_SetRenderTarget(dev, i, NULL);
    pass_setup(dev);
    RECT r = { 0, 0, dest_w(), dest_h() };
    run_passes(dev, tex, src, s_canvasSurf, &r);
    state_restore(dev, &sv);
    g_inPost = 0;
    IDirect3DTexture9_Release(tex);
    return 1;
}

void post_run(IDirect3DDevice9 *dev) {
    if (!s_proxy) return;
    s_frame++;
    if (g_canvasFrame && s_canvasIsBB && s_canvasSurf) return;   /* frame already complete in the backbuffer */
    g_inPost = 1;
    IDirect3DSurface9 *bb = NULL;
    if (FAILED(d3d_real_backbuffer(dev, &bb)) || !bb) { g_inPost = 0; return; }
    Saved sv, check;
    state_save(dev, &sv);
    memcpy(check.rs, sv.rs, sizeof sv.rs); check.vp = sv.vp;
    for (DWORD i = 1; i < 4; i++) if (sv.rt[i]) IDirect3DDevice9_SetRenderTarget(dev, i, NULL);

    int canvas = g_canvasFrame && s_canvasSurf;
    if (s_msRT && !canvas) IDirect3DDevice9_StretchRect(dev, s_msRT, NULL, s_lowSurf, NULL, D3DTEXF_NONE);

    HRESULT hr = IDirect3DDevice9_BeginScene(dev);
    if (SUCCEEDED(hr)) {
        pass_setup(dev);
        RECT full = { 0, 0, (LONG)g_post.outW, (LONG)g_post.outH };
        if (!EqualRect(&full, &g_post.dest)) {
            IDirect3DDevice9_SetRenderTarget(dev, 0, bb);
            IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0, 1.0f, 0);
        }
        if (canvas)   /* scene already upscaled + HUD drawn natively: plain copy */
            IDirect3DDevice9_StretchRect(dev, s_canvasSurf, NULL, bb, &g_post.dest, D3DTEXF_NONE);
        else
            run_passes(dev, s_lowTex, s_lowSurf, bb, &g_post.dest);
        IDirect3DDevice9_EndScene(dev);
    } else if (!s_errLogged) {
        s_errLogged = 1; LOGE("BeginScene in Present failed 0x%08lx", hr);
    }

    state_restore(dev, &sv);
    state_verify(dev, &check);
    IDirect3DSurface9_Release(bb);
    g_inPost = 0;
}
