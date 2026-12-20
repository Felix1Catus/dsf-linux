/* DSFRemaster - Driver: San Francisco enhancement plugin (ASI)
 * Shared declarations. C, CINTERFACE Direct3D 9, built with llvm-mingw (i686). */
#pragma once
#define WIN32_LEAN_AND_MEAN
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#define COBJMACROS
#define CINTERFACE
#include <windows.h>
#include <d3d9.h>
#include <stdint.h>
#include <stdio.h>

#define DSFR_VERSION "1.1.0"

/* ---------------- config ---------------- */
enum { DISP_OFF = 0, DISP_AUTO, DISP_BORDERLESS, DISP_FULLSCREEN };
enum { UPF_EASU = 0, UPF_LANCZOS, UPF_BILINEAR, UPF_AUTO, UPF_CATMULL };

typedef struct Config {
    int enable;
    int logLevel;           /* 0 err, 1 info, 2 verbose */
    int logFps;
    int skipIntro;
    /* display */
    int dispMode;           /* DISP_* */
    int refreshRate;        /* 0 = highest */
    int dpiAware;
    /* post */
    int upscale;
    int upFilter;           /* UPF_* */
    float flatThreshold;    /* EASU: flat-area early-out (0 = off) */
    float autoMarginMs, autoTailMs;  /* Filter=auto tuning */
    int aa;                 /* 0 off, 1 FXAA */
    float aaSubpix;
    int tripleBuffer;
    int sharpen;
    float sharpness;        /* RCAS stops, 0 = max */
    int denoise;
    int grade;
    float warmth, contrast, saturation, grain;
    int anisotropy;         /* 0/1 = off */
    /* engine */
    int engine;
    int shaderLOD;          /* -1 leave, 0 full, 1 engine LOD */
    float lodScale;
    float imposterDist;     /* 0 = leave */
    int highFps;
    /* controller */
    int pad;
    int rumble;
    int skipXbox;
    int padOnlyWithoutXInput;   /* stay dormant while any real XInput pad is connected */
    float deadzone;         /* 0..1, applied to SDL sticks only */
    /* shaders */
    int dumpShaders;
    int overrideShaders;
    int keepCtab;               /* splice the original constant table into replacements */
    int hudNative;              /* draw HUD/UI at output resolution */
} Config;

extern Config g_cfg;
extern char g_dir[MAX_PATH];      /* folder of the .asi (scripts\) with trailing backslash */
extern char g_gameDir[MAX_PATH];  /* folder of Driver.exe with trailing backslash */
extern DWORD g_mainThread;
extern int g_wine;                 /* running under Wine/Proton (Linux, macOS) */
extern char g_wineVersion[64];     /* e.g. "10.20" when g_wine */
extern char g_wineHost[64];        /* host kernel, e.g. "Linux 6.17.2" */

/* ---------------- log ---------------- */
void log_open(const char *path);
void log_write(int level, const char *fmt, ...);
#define LOGE(...) log_write(0, __VA_ARGS__)
#define LOGI(...) log_write(1, __VA_ARGS__)
#define LOGV(...) log_write(2, __VA_ARGS__)

/* ---------------- iat ---------------- */
/* name == NULL -> match by ordinal. Returns 1 if patched. */
int iat_hook(HMODULE mod, const char *dll, const char *name, WORD ordinal, void *hook, void **orig);
int patch_ptr(void **slot, void *val, void **orig);
int detour_install(void *target, void *hook, void **orig);   /* inline code hook; 0 if prologue unsupported */
extern volatile int g_recording;                              /* our own state-block recording in progress */

/* ---------------- d3d ---------------- */
void d3d_install(HMODULE exe);
extern IDirect3DDevice9 *g_dev;
/* originals (bypass our own hooks) */
HRESULT d3d_real_backbuffer(IDirect3DDevice9 *dev, IDirect3DSurface9 **out);
HRESULT d3d_set_sampler(IDirect3DDevice9 *dev, DWORD s, D3DSAMPLERSTATETYPE t, DWORD v);
HRESULT d3d_create_vs(IDirect3DDevice9 *dev, const DWORD *code, IDirect3DVertexShader9 **out);
HRESULT d3d_create_ps(IDirect3DDevice9 *dev, const DWORD *code, IDirect3DPixelShader9 **out);

/* ---------------- post (upscale / sharpen / grade) ---------------- */
typedef struct PostState {
    int active;               /* proxy backbuffer in use */
    UINT gameW, gameH;        /* what the game thinks the backbuffer is */
    UINT outW, outH;          /* real backbuffer */
    RECT dest;                /* where the game image lands in the real backbuffer */
    D3DFORMAT fmt;
    D3DMULTISAMPLE_TYPE ms; DWORD msq;
    int wantDepth; D3DFORMAT depthFmt;
    UINT refreshHz;           /* output refresh (vsync budget) */
} PostState;
extern PostState g_post;

int  post_init_shaders(IDirect3DDevice9 *dev);
int  post_create(IDirect3DDevice9 *dev);
void post_release(IDirect3DDevice9 *dev);
void post_run(IDirect3DDevice9 *dev);
IDirect3DSurface9 *post_proxy(void);
extern volatile int g_canvasFrame;
int  post_canvas(IDirect3DDevice9 *dev, D3DFORMAT dsFmt, IDirect3DSurface9 **rt, IDirect3DSurface9 **ds);
int  post_scene_to_canvas(IDirect3DDevice9 *dev, IDirect3DSurface9 *src);
int  post_canvas_is_backbuffer(void);
void post_shutdown(void);

/* ---------------- window / mouse mapping ---------------- */
typedef struct Monitor { int x, y, w, h, hz; } Monitor;
void window_install(HMODULE exe, HMODULE dfengine);
void window_attach(HWND hwnd, int borderless, const Monitor *mon);   /* called at device creation */
void window_set_mapping(int active);
int  monitor_native(HMONITOR mon, Monitor *out);
extern HWND g_hwnd;

/* ---------------- engine ---------------- */
void engine_init(void);
void engine_tick(void);

/* ---------------- controller ---------------- */
void pad_install(HMODULE exe);

/* ---------------- shaders ---------------- */
void shaders_init(void);
HRESULT shaders_create(IDirect3DDevice9 *dev, int isPixel, const DWORD *code, void **out,
                       HRESULT (WINAPI *orig)(IDirect3DDevice9 *, const DWORD *, void **));
int shaders_lookup(void *obj, uint64_t *hash, const char **name);   /* registry of created shaders */

/* ---------------- d3dx / d3dcompiler (loaded at runtime) ---------------- */
int  dx_load(void);
void *dx_compile(const char *src, size_t len, const char *name, const char *entry, const char *target, size_t *outLen, char *err, size_t errLen);
void  dx_free(void *p);
char *dx_disassemble(const DWORD *code, size_t *outLen);    /* malloc'd, free() */
void *dx_assemble(const char *src, size_t len, size_t *outLen, char *err, size_t errLen); /* malloc'd */
void  dx_compare_constants(const DWORD *orig, const DWORD *repl, const char *tag);

/* IID_IDirect3DTexture9 {85C31227-3DE5-4F00-9B3A-F11AC38C18B5}, defined here to avoid linking all of dxguid */
static const GUID kIID_Tex9 = { 0x85c31227, 0x3de5, 0x4f00, { 0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5 } };

/* ---------------- draw hooks / HUD ---------------- */
extern volatile int g_inPost;
void hud_install(IDirect3DDevice9 *dev);
void hud_present(IDirect3DDevice9 *dev, double secondsSinceFirst);
void hud_reset(void);

/* ---------------- GPU timing / auto filter ---------------- */
extern float g_gpuScene, g_gpuUp;
void gpu_frame_begin(IDirect3DDevice9 *dev);
void gpu_frame_end(IDirect3DDevice9 *dev);
void gpu_mark_up(IDirect3DDevice9 *dev, int after);
void gpu_release(void);
int  gpu_want_easu(void);
void gpu_stats(unsigned *ok, unsigned *dis, unsigned *wait);
int  post_filter_now(void);   /* UPF_EASU/LANCZOS/BILINEAR actually used this frame */

/* ---------------- intro skip ---------------- */
void intro_install(HMODULE exe);

/* ---------------- debug ---------------- */
extern volatile LONG g_frameCount;
void debug_start(void);

/* ---------------- util ---------------- */
int  mem_readable(const void *p, size_t n);
size_t shader_size(const DWORD *code);
uint64_t fnv1a64(const void *p, size_t n);
float ini_float(const char *sec, const char *key, float def);
int   ini_int(const char *sec, const char *key, int def);
void  ini_str(const char *sec, const char *key, const char *def, char *out, int n);
