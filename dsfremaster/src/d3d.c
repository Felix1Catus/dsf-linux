/* DSFRemaster - Direct3D 9 interception: device creation, Present/Reset, proxy backbuffer, AF, shader hooks */
#include "common.h"
#include <string.h>

IDirect3DDevice9 *g_dev;
PostState g_post;

typedef IDirect3D9 *(WINAPI *Direct3DCreate9_t)(UINT);
static Direct3DCreate9_t o_Direct3DCreate9;

static HRESULT (WINAPI *o_CreateDevice)(IDirect3D9 *, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS *, IDirect3DDevice9 **);
static HRESULT (WINAPI *o_Reset)(IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *);
static HRESULT (WINAPI *o_Present)(IDirect3DDevice9 *, const RECT *, const RECT *, HWND, const RGNDATA *);
static HRESULT (WINAPI *o_GetBackBuffer)(IDirect3DDevice9 *, UINT, UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface9 **);
static HRESULT (WINAPI *o_SetSamplerState)(IDirect3DDevice9 *, DWORD, D3DSAMPLERSTATETYPE, DWORD);
static HRESULT (WINAPI *o_CreateVertexShader)(IDirect3DDevice9 *, const DWORD *, IDirect3DVertexShader9 **);
static HRESULT (WINAPI *o_CreatePixelShader)(IDirect3DDevice9 *, const DWORD *, IDirect3DPixelShader9 **);
static HRESULT (WINAPI *o_SC_Present)(IDirect3DSwapChain9 *, const RECT *, const RECT *, HWND, const RGNDATA *, DWORD);
static HRESULT (WINAPI *o_SC_GetBackBuffer)(IDirect3DSwapChain9 *, UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface9 **);
static HRESULT (WINAPI *o_SC_GetPresentParameters)(IDirect3DSwapChain9 *, D3DPRESENT_PARAMETERS *);
static HRESULT (WINAPI *o_GetDisplayMode)(IDirect3DDevice9 *, UINT, D3DDISPLAYMODE *);
static HRESULT (WINAPI *o_SC_GetDisplayMode)(IDirect3DSwapChain9 *, D3DDISPLAYMODE *);
static HRESULT (WINAPI *o_GetAdapterDisplayMode)(IDirect3D9 *, UINT, D3DDISPLAYMODE *);
static HRESULT (WINAPI *o_CreateTexture)(IDirect3DDevice9 *, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9 **, HANDLE *);
static HRESULT (WINAPI *o_CreateRenderTarget)(IDirect3DDevice9 *, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9 **, HANDLE *);
static HRESULT (WINAPI *o_CreateDepthStencilSurface)(IDirect3DDevice9 *, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9 **, HANDLE *);

static D3DPRESENT_PARAMETERS s_gamePP;     /* what the game asked for (as it should see it) */
static void *s_implicitSC;                 /* pointer identity only */
static HWND s_hwnd;
static UINT s_adapter;
static int s_display;                      /* we changed window/fullscreen config */
static volatile LONG s_inPresent;

/* ---------------- originals for other modules ---------------- */
HRESULT d3d_real_backbuffer(IDirect3DDevice9 *dev, IDirect3DSurface9 **out) {
    IDirect3DSwapChain9 *sc = NULL;
    HRESULT hr = IDirect3DDevice9_GetSwapChain(dev, 0, &sc);
    if (FAILED(hr)) return hr;
    hr = o_SC_GetBackBuffer ? o_SC_GetBackBuffer(sc, 0, D3DBACKBUFFER_TYPE_MONO, out)
                            : IDirect3DSwapChain9_GetBackBuffer(sc, 0, D3DBACKBUFFER_TYPE_MONO, out);
    IDirect3DSwapChain9_Release(sc);
    return hr;
}
HRESULT d3d_set_sampler(IDirect3DDevice9 *dev, DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) {
    return o_SetSamplerState ? o_SetSamplerState(dev, s, t, v) : IDirect3DDevice9_SetSamplerState(dev, s, t, v);
}
HRESULT d3d_create_vs(IDirect3DDevice9 *dev, const DWORD *code, IDirect3DVertexShader9 **out) {
    return o_CreateVertexShader ? o_CreateVertexShader(dev, code, out) : IDirect3DDevice9_CreateVertexShader(dev, code, out);
}
HRESULT d3d_create_ps(IDirect3DDevice9 *dev, const DWORD *code, IDirect3DPixelShader9 **out) {
    return o_CreatePixelShader ? o_CreatePixelShader(dev, code, out) : IDirect3DDevice9_CreatePixelShader(dev, code, out);
}

/* ---------------- caller filter ---------------- */
/* The backbuffer lies are only for the game: d3d9 calling into its own (hooked) functions gets the truth. */
static BYTE *s_rtLo, *s_rtHi;
static void note_runtime(void *fn) {
    HMODULE m = NULL;
    if (s_rtLo || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)fn, &m) || !m) return;
    IMAGE_NT_HEADERS32 *nt = (IMAGE_NT_HEADERS32 *)((BYTE *)m + ((IMAGE_DOS_HEADER *)m)->e_lfanew);
    s_rtLo = (BYTE *)m; s_rtHi = (BYTE *)m + nt->OptionalHeader.SizeOfImage;
}
#define FROM_GAME() (!((BYTE *)__builtin_return_address(0) >= s_rtLo && (BYTE *)__builtin_return_address(0) < s_rtHi))

volatile int g_recording;

/* ---------------- anisotropic filtering ---------------- */
static DWORD s_aniso;
static DWORD s_min[16], s_mip[16];
static void aniso_reset(void) { for (int i = 0; i < 16; i++) { s_min[i] = D3DTEXF_POINT; s_mip[i] = D3DTEXF_NONE; } }

static HRESULT apply_min(IDirect3DDevice9 *dev, DWORD s) {
    DWORD v = s_min[s];
    /* only mip-mapped linear sampling (world textures); leaves post-process / shadow samplers alone */
    if ((v == D3DTEXF_LINEAR || v == D3DTEXF_ANISOTROPIC) && s_mip[s] != D3DTEXF_NONE) {
        o_SetSamplerState(dev, s, D3DSAMP_MAXANISOTROPY, s_aniso);
        v = D3DTEXF_ANISOTROPIC;
    }
    return o_SetSamplerState(dev, s, D3DSAMP_MINFILTER, v);
}

static HRESULT WINAPI hk_SetSamplerState(IDirect3DDevice9 *dev, DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) {
    if (s_aniso > 1 && s < 16 && !g_recording) {
        if (t == D3DSAMP_MINFILTER) { s_min[s] = v; return apply_min(dev, s); }
        if (t == D3DSAMP_MIPFILTER) { s_mip[s] = v; HRESULT hr = o_SetSamplerState(dev, s, t, v); apply_min(dev, s); return hr; }
        if (t == D3DSAMP_MAXANISOTROPY) v = s_aniso;
    }
    return o_SetSamplerState(dev, s, t, v);
}

/* ---------------- shaders ---------------- */
static HRESULT WINAPI hk_CreateVertexShader(IDirect3DDevice9 *dev, const DWORD *code, IDirect3DVertexShader9 **out) {
    return shaders_create(dev, 0, code, (void **)out, (HRESULT (WINAPI *)(IDirect3DDevice9 *, const DWORD *, void **))o_CreateVertexShader);
}
static HRESULT WINAPI hk_CreatePixelShader(IDirect3DDevice9 *dev, const DWORD *code, IDirect3DPixelShader9 **out) {
    static int once; if (!once++) LOGV("first CreatePixelShader");
    return shaders_create(dev, 1, code, (void **)out, (HRESULT (WINAPI *)(IDirect3DDevice9 *, const DWORD *, void **))o_CreatePixelShader);
}

/* ---------------- frame stats / periodic work ---------------- */
static LARGE_INTEGER s_qpf, s_last, s_winStart, s_first;
static double since_first(void) {
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    return s_qpf.QuadPart ? (double)(n.QuadPart - s_first.QuadPart) / (double)s_qpf.QuadPart : 0.0;
}
static unsigned s_frames, s_winFrames, s_win25, s_win40;
static double s_winMax, s_winSum;

static void on_frame(void) {
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!s_qpf.QuadPart) { QueryPerformanceFrequency(&s_qpf); s_last = s_winStart = s_first = now; }
    double dt = (double)(now.QuadPart - s_last.QuadPart) * 1000.0 / (double)s_qpf.QuadPart;
    s_last = now;
    s_frames++;
    InterlockedIncrement(&g_frameCount);
    if (s_frames > 1) { s_winFrames++; s_winSum += dt; if (dt > s_winMax) s_winMax = dt; if (dt > 25.0) s_win25++; if (dt > 40.0) s_win40++; }
    double win = (double)(now.QuadPart - s_winStart.QuadPart) / (double)s_qpf.QuadPart;
    if (win >= 10.0 && s_winFrames) {
        unsigned gok, gdis, gwait; gpu_stats(&gok, &gdis, &gwait);
        if (g_cfg.logFps) LOGV("GPU timing samples: %u used (%u flagged disjoint), %u not ready", gok, gdis, gwait);
        if (g_cfg.logFps)
            LOGI("Perf: %.1f fps avg, %.2f ms avg frame, %.2f ms worst, %u frames >25ms, %u >40ms | GPU scene %.1f ms, upscale %.2f ms (%s) (%u frames, render %ux%u -> %ux%u)",
                 s_winFrames / win, s_winSum / s_winFrames, s_winMax, s_win25, s_win40, g_gpuScene, g_gpuUp,
                 post_filter_now() == UPF_EASU ? "EASU" : post_filter_now() == UPF_LANCZOS ? "Lanczos" :
                 post_filter_now() == UPF_CATMULL ? "Catmull-Rom" : "bilinear", s_winFrames,
                 g_post.active ? g_post.gameW : s_gamePP.BackBufferWidth, g_post.active ? g_post.gameH : s_gamePP.BackBufferHeight,
                 g_post.active ? g_post.outW : s_gamePP.BackBufferWidth, g_post.active ? g_post.outH : s_gamePP.BackBufferHeight);
        s_winStart = now; s_winFrames = 0; s_winSum = 0; s_winMax = 0; s_win25 = s_win40 = 0;
    }
    if (s_frames == 1) LOGI("First Present on thread %lu (main thread %lu)", GetCurrentThreadId(), g_mainThread);
    if ((s_frames % 30) == 0) engine_tick();
}

static HRESULT WINAPI hk_Present(IDirect3DDevice9 *dev, const RECT *src, const RECT *dst, HWND wnd, const RGNDATA *dirty) {
    static int once; if (!once++) LOGV("first device Present: dev %p (g_dev %p) thread %lu", (void *)dev, (void *)g_dev, GetCurrentThreadId());
    if (dev == g_dev) {
        on_frame();
        hud_present(dev, since_first());
        if (g_post.active) { post_run(dev); src = dst = NULL; dirty = NULL; }
        gpu_frame_end(dev);
    }
    InterlockedIncrement(&s_inPresent);
    HRESULT hr = o_Present(dev, src, dst, wnd, dirty);
    InterlockedDecrement(&s_inPresent);
    if (dev == g_dev) gpu_frame_begin(dev);
    return hr;
}

static HRESULT WINAPI hk_SC_Present(IDirect3DSwapChain9 *sc, const RECT *src, const RECT *dst, HWND wnd, const RGNDATA *dirty, DWORD flags) {
    static int once; if (once < 3 && !s_inPresent) { once++; LOGV("swapchain Present: sc %p implicit %p inPresent %ld", (void *)sc, s_implicitSC, s_inPresent); }
    if (!s_inPresent && (void *)sc == s_implicitSC && g_dev) {
        on_frame();
        hud_present(g_dev, since_first());
        if (g_post.active) { post_run(g_dev); src = dst = NULL; dirty = NULL; }
        gpu_frame_end(g_dev);
        HRESULT hr = o_SC_Present(sc, src, dst, wnd, dirty, flags);
        gpu_frame_begin(g_dev);
        return hr;
    }
    return o_SC_Present(sc, src, dst, wnd, dirty, flags);
}

static HRESULT WINAPI hk_GetBackBuffer(IDirect3DDevice9 *dev, UINT isc, UINT ibb, D3DBACKBUFFER_TYPE t, IDirect3DSurface9 **out) {
    IDirect3DSurface9 *p;
    static int once; if (once < 3) { once++; LOGV("GetBackBuffer(%u,%u) dev %p", isc, ibb, (void *)dev); }
    if (dev == g_dev && g_post.active && isc == 0 && ibb == 0 && out && FROM_GAME() && (p = post_proxy())) {
        IDirect3DSurface9_AddRef(p); *out = p; return D3D_OK;
    }
    return o_GetBackBuffer(dev, isc, ibb, t, out);
}

static HRESULT WINAPI hk_SC_GetBackBuffer(IDirect3DSwapChain9 *sc, UINT ibb, D3DBACKBUFFER_TYPE t, IDirect3DSurface9 **out) {
    IDirect3DSurface9 *p;
    static int once; if (once < 3) { once++; LOGV("swapchain GetBackBuffer(%u) sc %p implicit %p", ibb, (void *)sc, s_implicitSC); }
    if ((void *)sc == s_implicitSC && g_post.active && ibb == 0 && out && FROM_GAME() && (p = post_proxy())) {
        IDirect3DSurface9_AddRef(p); *out = p; return D3D_OK;
    }
    return o_SC_GetBackBuffer(sc, ibb, t, out);
}

static HRESULT WINAPI hk_SC_GetPresentParameters(IDirect3DSwapChain9 *sc, D3DPRESENT_PARAMETERS *pp) {
    HRESULT hr = o_SC_GetPresentParameters(sc, pp);
    if (SUCCEEDED(hr) && (void *)sc == s_implicitSC && g_post.active && pp && FROM_GAME()) *pp = s_gamePP;
    return hr;
}

/* ---------------- display mode lies ----------------
   With a native-resolution swap chain the *display mode* becomes the native one. The game sizes some of its
   own render targets from it, which would then not match its (proxy) depth buffer. Report the game's mode. */
static void game_mode(D3DDISPLAYMODE *m) {
    m->Width = g_post.gameW; m->Height = g_post.gameH;
    if (s_gamePP.FullScreen_RefreshRateInHz) m->RefreshRate = s_gamePP.FullScreen_RefreshRateInHz;
}
static HRESULT WINAPI hk_GetDisplayMode(IDirect3DDevice9 *dev, UINT isc, D3DDISPLAYMODE *m) {
    HRESULT hr = o_GetDisplayMode(dev, isc, m);
    static int n; if (n < 4) { n++; LOGV("GetDisplayMode -> %ux%u (lie %d)", m ? m->Width : 0, m ? m->Height : 0, g_post.active); }
    if (SUCCEEDED(hr) && m && isc == 0 && dev == g_dev && (g_post.active || s_display) && g_post.gameW && FROM_GAME()) game_mode(m);
    return hr;
}
static HRESULT WINAPI hk_SC_GetDisplayMode(IDirect3DSwapChain9 *sc, D3DDISPLAYMODE *m) {
    HRESULT hr = o_SC_GetDisplayMode(sc, m);
    if (SUCCEEDED(hr) && m && (void *)sc == s_implicitSC && (g_post.active || s_display) && g_post.gameW && FROM_GAME()) game_mode(m);
    return hr;
}
static HRESULT WINAPI hk_GetAdapterDisplayMode(IDirect3D9 *d3d, UINT ad, D3DDISPLAYMODE *m) {
    HRESULT hr = o_GetAdapterDisplayMode(d3d, ad, m);
    static int n; if (n < 4) { n++; LOGV("GetAdapterDisplayMode -> %ux%u", m ? m->Width : 0, m ? m->Height : 0); }
    if (SUCCEEDED(hr) && m && g_dev && (g_post.active || s_display) && g_post.gameW && FROM_GAME()) game_mode(m);
    return hr;
}

/* resource-creation trace (verbose log; render targets and depth buffers only) */
static HRESULT WINAPI hk_CreateTexture(IDirect3DDevice9 *dev, UINT w, UINT h, UINT lv, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DTexture9 **t, HANDLE *sh) {
    HRESULT hr = o_CreateTexture(dev, w, h, lv, usage, f, pool, t, sh);
    if ((usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) && FROM_GAME())
        LOGV("game CreateTexture %ux%u fmt %u usage 0x%lx -> 0x%08lx", w, h, f, usage, hr);
    return hr;
}
static HRESULT WINAPI hk_CreateRenderTarget(IDirect3DDevice9 *dev, UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q, BOOL lock, IDirect3DSurface9 **s, HANDLE *sh) {
    HRESULT hr = o_CreateRenderTarget(dev, w, h, f, ms, q, lock, s, sh);
    if (FROM_GAME()) LOGV("game CreateRenderTarget %ux%u fmt %u ms %u -> 0x%08lx", w, h, f, ms, hr);
    return hr;
}
static HRESULT WINAPI hk_CreateDepthStencilSurface(IDirect3DDevice9 *dev, UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q, BOOL disc, IDirect3DSurface9 **s, HANDLE *sh) {
    HRESULT hr = o_CreateDepthStencilSurface(dev, w, h, f, ms, q, disc, s, sh);
    if (FROM_GAME()) LOGV("game CreateDepthStencilSurface %ux%u fmt %u ms %u -> 0x%08lx", w, h, f, ms, hr);
    return hr;
}

/* ---------------- deciding how to present ---------------- */
static UINT pick_refresh(IDirect3D9 *d3d, UINT adapter, UINT w, UINT h, D3DFORMAT fmt, UINT fallback) {
    if (fmt == D3DFMT_A8R8G8B8 || fmt == D3DFMT_UNKNOWN) fmt = D3DFMT_X8R8G8B8;
    UINT n = IDirect3D9_GetAdapterModeCount(d3d, adapter, fmt), best = 0, exact = 0;
    char list[256] = ""; int ln = 0;
    for (UINT i = 0; i < n; i++) {
        D3DDISPLAYMODE m;
        if (FAILED(IDirect3D9_EnumAdapterModes(d3d, adapter, fmt, i, &m))) continue;
        if (m.Width != w || m.Height != h) continue;
        if (ln < (int)sizeof list - 8) ln += snprintf(list + ln, sizeof list - ln, " %u", m.RefreshRate);
        if (g_cfg.refreshRate > 0 && m.RefreshRate == (UINT)g_cfg.refreshRate) exact = m.RefreshRate;
        if (m.RefreshRate > best) best = m.RefreshRate;
    }
    UINT r = exact ? exact : best ? best : fallback;
    LOGI("Refresh rates for %ux%u:%s -> using %u Hz", w, h, list[0] ? list : " (none listed)", r);
    return r;
}

/* Fills g_post (not .active) and the real present parameters. Returns 1 if a proxy backbuffer is needed. */
static int decide(IDirect3D9 *d3d, UINT adapter, HWND hwnd, const D3DPRESENT_PARAMETERS *game,
                  D3DPRESENT_PARAMETERS *real, int *display, int *borderless, Monitor *mon) {
    *real = *game; *display = 0; *borderless = 0;
    memset(&g_post, 0, sizeof g_post);
    if (g_cfg.dispMode == DISP_OFF && !g_cfg.sharpen && !g_cfg.grade) return 0;
    if (game->Flags & D3DPRESENTFLAG_LOCKABLE_BACKBUFFER) { LOGI("Game wants a lockable backbuffer; post-processing disabled"); return 0; }

    UINT gw = game->BackBufferWidth, gh = game->BackBufferHeight;
    if (game->Windowed && (!gw || !gh)) {
        RECT rc; GetClientRect(hwnd, &rc);
        gw = rc.right - rc.left; gh = rc.bottom - rc.top;
    }
    if (!gw || !gh) return 0;

    HMONITOR hm = IDirect3D9_GetAdapterMonitor(d3d, adapter);
    if (!monitor_native(hm, mon)) { LOGE("Could not query monitor"); return 0; }

    int mode = g_cfg.dispMode;
    if (mode == DISP_AUTO) mode = game->Windowed ? DISP_OFF : DISP_FULLSCREEN;
    if (mode == DISP_BORDERLESS) *display = 1;
    else if (mode == DISP_FULLSCREEN && g_cfg.upscale && (gw != (UINT)mon->w || gh != (UINT)mon->h)) *display = 1;

    UINT ow = gw, oh = gh;
    if (*display) {
        ow = mon->w; oh = mon->h;
        real->BackBufferWidth = ow; real->BackBufferHeight = oh;
        if (real->BackBufferFormat == D3DFMT_UNKNOWN) real->BackBufferFormat = D3DFMT_X8R8G8B8;
        if (mode == DISP_BORDERLESS) {
            *borderless = 1;
            real->Windowed = TRUE;
            real->FullScreen_RefreshRateInHz = 0;
        } else {
            real->Windowed = FALSE;
            real->FullScreen_RefreshRateInHz = pick_refresh(d3d, adapter, ow, oh, real->BackBufferFormat, mon->hz);
        }
    } else {
        real->BackBufferWidth = gw; real->BackBufferHeight = gh;
    }
    g_post.refreshHz = !real->Windowed && real->FullScreen_RefreshRateInHz ? real->FullScreen_RefreshRateInHz : (UINT)mon->hz;
    /* triple buffering with vsync: a frame slightly over budget no longer stalls the next one */
    if (g_cfg.tripleBuffer && real->PresentationInterval != D3DPRESENT_INTERVAL_IMMEDIATE && real->BackBufferCount <= 1 &&
        (real->SwapEffect == D3DSWAPEFFECT_DISCARD || real->SwapEffect == D3DSWAPEFFECT_FLIP))
        real->BackBufferCount = 2;

    g_post.gameW = gw; g_post.gameH = gh;
    g_post.outW = ow;  g_post.outH = oh;
    /* aspect-correct fit */
    double sx = (double)ow / gw, sy = (double)oh / gh, s = sx < sy ? sx : sy;
    int dw = (int)(gw * s + 0.5), dh = (int)(gh * s + 0.5);
    if (dw > (int)ow) dw = ow;
    if (dh > (int)oh) dh = oh;
    g_post.dest.left = (ow - dw) / 2; g_post.dest.top = (oh - dh) / 2;
    g_post.dest.right = g_post.dest.left + dw; g_post.dest.bottom = g_post.dest.top + dh;
    g_post.fmt = game->BackBufferFormat == D3DFMT_UNKNOWN ? D3DFMT_X8R8G8B8 : game->BackBufferFormat;
    g_post.ms = game->MultiSampleType; g_post.msq = game->MultiSampleQuality;
    g_post.wantDepth = game->EnableAutoDepthStencil; g_post.depthFmt = game->AutoDepthStencilFormat;

    /* Same size and nothing to apply: no proxy needed (display changes, if any, still stand). */
    if (ow == gw && oh == gh && !g_cfg.sharpen && !g_cfg.grade) return 0;

    real->MultiSampleType = D3DMULTISAMPLE_NONE; real->MultiSampleQuality = 0;
    /* Keep the device's own (auto) depth-stencil whenever possible: D3D9 allows a depth buffer larger than
       the render target, and replacing it with a CreateDepthStencilSurface one breaks this game's world
       rendering. Only an MSAA proxy needs a matching multisampled depth buffer of our own. */
    if (g_post.ms == D3DMULTISAMPLE_NONE && !ini_int("Debug", "OwnDepth", 0)) {
        g_post.wantDepth = 0;
    } else {
        real->EnableAutoDepthStencil = FALSE;
        real->Flags &= ~D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL;
    }
    return 1;
}

static void log_pp(const char *tag, const D3DPRESENT_PARAMETERS *p) {
    LOGI("%s: %ux%u fmt=%u count=%u ms=%u/%lu swap=%u windowed=%d depth=%d/%u flags=0x%lx hz=%u interval=0x%x",
         tag, p->BackBufferWidth, p->BackBufferHeight, p->BackBufferFormat, p->BackBufferCount, p->MultiSampleType,
         p->MultiSampleQuality, p->SwapEffect, p->Windowed, p->EnableAutoDepthStencil, p->AutoDepthStencilFormat,
         p->Flags, p->FullScreen_RefreshRateInHz, p->PresentationInterval);
}

/* Present params as the game should see them after the call. */
static void game_view(D3DPRESENT_PARAMETERS *pp, const D3DPRESENT_PARAMETERS *game, const D3DPRESENT_PARAMETERS *real) {
    *pp = *game;
    pp->BackBufferCount = game->BackBufferCount ? game->BackBufferCount : 1;
    if (!pp->BackBufferWidth) pp->BackBufferWidth = g_post.gameW ? g_post.gameW : real->BackBufferWidth;
    if (!pp->BackBufferHeight) pp->BackBufferHeight = g_post.gameH ? g_post.gameH : real->BackBufferHeight;
    if (pp->BackBufferFormat == D3DFMT_UNKNOWN) pp->BackBufferFormat = real->BackBufferFormat;
    s_gamePP = *pp;
}

/* ---------------- vtable patching ---------------- */
#define VT_PATCH(obj, Type, member, hook, orig) do { \
    void **slot_ = (void **)&((Type *)(obj)->lpVtbl)->member; \
    if (*slot_ != (void *)(hook)) { int ok_ = patch_ptr(slot_, (void *)(hook), (void **)&(orig)); \
        LOGV("patch %s::%s vtbl %p slot %p orig %p -> %s", #Type, #member, (void *)(obj)->lpVtbl, (void *)slot_, \
             (void *)(orig), ok_ ? "ok" : "FAILED"); } } while (0)

static HRESULT WINAPI hk_Reset(IDirect3DDevice9 *dev, D3DPRESENT_PARAMETERS *pp);

/* Hook the function a vtable slot points to. Code detour first (survives d3d9 rewriting its heap vtables);
   vtable patch as a fallback for runtimes with unknown prologues. Code hooks are process-wide, so once
   'orig' is set we never hook again. */
static void hook_slot(void **slot, void *hook, void **orig, const char *name) {
    if (*orig) return;
    void *fn = *slot;
    if (detour_install(fn, hook, orig)) { LOGV("hooked %s (code %p)", name, fn); return; }
    if (patch_ptr(slot, hook, orig)) LOGI("hooked %s via vtable slot (code at %p not patchable)", name, fn);
    else LOGE("could not hook %s", name);
}

static void cache_swapchain(IDirect3DDevice9 *dev, int patch) {
    IDirect3DSwapChain9 *sc = NULL;
    if (FAILED(IDirect3DDevice9_GetSwapChain(dev, 0, &sc)) || !sc) return;
    s_implicitSC = sc;
    if (patch) {
        IDirect3DSwapChain9Vtbl *vt = sc->lpVtbl;
        hook_slot((void **)&vt->Present, (void *)hk_SC_Present, (void **)&o_SC_Present, "SwapChain::Present");
        hook_slot((void **)&vt->GetBackBuffer, (void *)hk_SC_GetBackBuffer, (void **)&o_SC_GetBackBuffer, "SwapChain::GetBackBuffer");
        hook_slot((void **)&vt->GetPresentParameters, (void *)hk_SC_GetPresentParameters, (void **)&o_SC_GetPresentParameters, "SwapChain::GetPresentParameters");
        hook_slot((void **)&vt->GetDisplayMode, (void *)hk_SC_GetDisplayMode, (void **)&o_SC_GetDisplayMode, "SwapChain::GetDisplayMode");
    }
    IDirect3DSwapChain9_Release(sc);
}

static void hook_device(IDirect3DDevice9 *dev) {
    IDirect3DDevice9Vtbl *vt = dev->lpVtbl;
    note_runtime((void *)vt->Present);
    hook_slot((void **)&vt->Reset, (void *)hk_Reset, (void **)&o_Reset, "Device::Reset");
    hook_slot((void **)&vt->Present, (void *)hk_Present, (void **)&o_Present, "Device::Present");
    hook_slot((void **)&vt->GetBackBuffer, (void *)hk_GetBackBuffer, (void **)&o_GetBackBuffer, "Device::GetBackBuffer");
    hook_slot((void **)&vt->SetSamplerState, (void *)hk_SetSamplerState, (void **)&o_SetSamplerState, "Device::SetSamplerState");
    hook_slot((void **)&vt->CreateVertexShader, (void *)hk_CreateVertexShader, (void **)&o_CreateVertexShader, "Device::CreateVertexShader");
    hook_slot((void **)&vt->CreatePixelShader, (void *)hk_CreatePixelShader, (void **)&o_CreatePixelShader, "Device::CreatePixelShader");
    hook_slot((void **)&vt->GetDisplayMode, (void *)hk_GetDisplayMode, (void **)&o_GetDisplayMode, "Device::GetDisplayMode");
    if (g_cfg.logLevel >= 2) {
        hook_slot((void **)&vt->CreateTexture, (void *)hk_CreateTexture, (void **)&o_CreateTexture, "Device::CreateTexture");
        hook_slot((void **)&vt->CreateRenderTarget, (void *)hk_CreateRenderTarget, (void **)&o_CreateRenderTarget, "Device::CreateRenderTarget");
        hook_slot((void **)&vt->CreateDepthStencilSurface, (void *)hk_CreateDepthStencilSurface, (void **)&o_CreateDepthStencilSurface, "Device::CreateDepthStencilSurface");
    }
    cache_swapchain(dev, 1);
}

/* Bring up the proxy after a successful CreateDevice/Reset. On failure, fall back to the game's own params. */
static int activate(IDirect3DDevice9 *dev, int wanted) {
    if (!wanted) { g_post.active = 0; return 1; }
    if (post_create(dev)) {
        g_post.active = 1;
        LOGI("Proxy backbuffer active: game renders %ux%u, output %ux%u, image at (%ld,%ld)-(%ld,%ld)",
             g_post.gameW, g_post.gameH, g_post.outW, g_post.outH,
             g_post.dest.left, g_post.dest.top, g_post.dest.right, g_post.dest.bottom);
        return 1;
    }
    LOGE("Could not create post-processing resources; falling back to the game's own settings");
    post_release(dev);
    g_post.active = 0;
    return 0;
}

static HRESULT WINAPI hk_Reset(IDirect3DDevice9 *dev, D3DPRESENT_PARAMETERS *pp) {
    if (dev != g_dev || !pp) return o_Reset(dev, pp);
    log_pp("Reset (game)", pp);
    gpu_release();
    hud_reset();
    post_release(dev);
    window_set_mapping(0);

    IDirect3D9 *d3d = NULL; IDirect3DDevice9_GetDirect3D(dev, &d3d);
    D3DPRESENT_PARAMETERS game = *pp, real; int borderless; Monitor mon;
    int want = d3d ? decide(d3d, s_adapter, pp->hDeviceWindow ? pp->hDeviceWindow : s_hwnd, &game, &real, &s_display, &borderless, &mon) : 0;
    if (d3d) IDirect3D9_Release(d3d); else { real = game; s_display = 0; }
    if (s_display) { window_attach(s_hwnd, borderless, &mon); window_set_mapping(1); }
    if (want) log_pp("Reset (real)", &real);

    HRESULT hr = o_Reset(dev, &real);
    if (FAILED(hr) && want) {
        LOGE("Reset with modified params failed (0x%08lx); retrying with the game's params", hr);
        window_set_mapping(0); s_display = 0; want = 0; memset(&g_post, 0, sizeof g_post);
        real = game; hr = o_Reset(dev, &real);
    }
    if (FAILED(hr)) { LOGI("Reset returned 0x%08lx", hr); return hr; }
    aniso_reset();
    cache_swapchain(dev, 0);
    if (!activate(dev, want)) {
        window_set_mapping(0); s_display = 0; memset(&g_post, 0, sizeof g_post);
        real = game; hr = o_Reset(dev, &real);
        if (FAILED(hr)) return hr;
    }
    game_view(pp, &game, &real);
    return hr;
}

static HRESULT WINAPI hk_CreateDevice(IDirect3D9 *d3d, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                      D3DPRESENT_PARAMETERS *pp, IDirect3DDevice9 **out) {
    if (!pp || !out) return o_CreateDevice(d3d, adapter, type, focus, flags, pp, out);
    LOGI("CreateDevice: adapter %u type %u focus %p flags 0x%lx", adapter, type, (void *)focus, flags);
    log_pp("CreateDevice (game)", pp);
    {
        D3DADAPTER_IDENTIFIER9 id;
        if (SUCCEEDED(IDirect3D9_GetAdapterIdentifier(d3d, adapter, 0, &id)))
            LOGI("Adapter: %s (driver %s)", id.Description, id.Driver);
    }
    HWND hwnd = pp->hDeviceWindow ? pp->hDeviceWindow : focus;
    D3DPRESENT_PARAMETERS game = *pp, real; int borderless; Monitor mon;
    int want = decide(d3d, adapter, hwnd, &game, &real, &s_display, &borderless, &mon);
    if (want || s_display) LOGI("Monitor: %dx%d @ %d Hz at (%d,%d)", mon.w, mon.h, mon.hz, mon.x, mon.y);
    if (s_display) { window_attach(hwnd, borderless, &mon); window_set_mapping(1); }
    if (want) log_pp("CreateDevice (real)", &real);

    HRESULT hr = o_CreateDevice(d3d, adapter, type, focus, flags, &real, out);
    if (FAILED(hr) && want) {
        LOGE("CreateDevice with modified params failed (0x%08lx); retrying with the game's params", hr);
        window_set_mapping(0); s_display = 0; want = 0; memset(&g_post, 0, sizeof g_post);
        real = game; hr = o_CreateDevice(d3d, adapter, type, focus, flags, &real, out);
    }
    if (FAILED(hr)) { LOGE("CreateDevice failed: 0x%08lx", hr); return hr; }

    IDirect3DDevice9 *dev = *out;
    g_dev = dev; s_hwnd = hwnd; s_adapter = adapter;
    D3DCAPS9 caps;
    if (SUCCEEDED(IDirect3DDevice9_GetDeviceCaps(dev, &caps))) {
        LOGI("Caps: VS %lu.%lu PS %lu.%lu MaxAnisotropy %lu RTs %lu",
             (caps.VertexShaderVersion >> 8) & 0xFF, caps.VertexShaderVersion & 0xFF,
             (caps.PixelShaderVersion >> 8) & 0xFF, caps.PixelShaderVersion & 0xFF,
             caps.MaxAnisotropy, caps.NumSimultaneousRTs);
        s_aniso = g_cfg.anisotropy > 1 ? (DWORD)g_cfg.anisotropy : 0;
        if (s_aniso > caps.MaxAnisotropy) s_aniso = caps.MaxAnisotropy;
        if (s_aniso < 2) s_aniso = 0;
    }
    aniso_reset();
    hook_device(dev);
    hud_install(dev);
    post_init_shaders(dev);
    if (!activate(dev, want)) {
        window_set_mapping(0); s_display = 0; memset(&g_post, 0, sizeof g_post);
        real = game;
        HRESULT h2 = o_Reset(dev, &real);
        LOGI("Fallback Reset: 0x%08lx", h2);
    }
    game_view(pp, &game, &real);
    LOGI("Device ready (anisotropy %lu)", s_aniso);
    return hr;
}

static IDirect3D9 *WINAPI hk_Direct3DCreate9(UINT sdk) {
    IDirect3D9 *d3d = o_Direct3DCreate9(sdk);
    if (!d3d) {
        /* e.g. DXVK installed on a GPU/driver it does not support: fall back to the system runtime */
        char sys[MAX_PATH]; GetSystemDirectoryA(sys, MAX_PATH); strcat(sys, "\\d3d9.dll");
        LOGE("Direct3DCreate9 failed; trying %s", sys);
        HMODULE h = LoadLibraryA(sys);
        Direct3DCreate9_t f = h ? (Direct3DCreate9_t)GetProcAddress(h, "Direct3DCreate9") : NULL;
        if (f && f != o_Direct3DCreate9) d3d = f(sdk);
        LOGI("System D3D9 fallback: %s", d3d ? "ok" : "failed");
    }
    if (d3d) {
        VT_PATCH(d3d, IDirect3D9Vtbl, CreateDevice, hk_CreateDevice, o_CreateDevice);
        VT_PATCH(d3d, IDirect3D9Vtbl, GetAdapterDisplayMode, hk_GetAdapterDisplayMode, o_GetAdapterDisplayMode);
    }
    return d3d;
}

void d3d_install(HMODULE exe) {
    if (iat_hook(exe, "d3d9.dll", "Direct3DCreate9", 0, (void *)hk_Direct3DCreate9, (void **)&o_Direct3DCreate9))
        LOGI("Hooked Direct3DCreate9");
    else
        LOGE("Direct3DCreate9 import not found");
}
