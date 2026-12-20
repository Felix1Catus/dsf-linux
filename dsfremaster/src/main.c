/* DSFRemaster - entry point, config, logging, IAT hooking, utilities */
#include "common.h"
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

Config g_cfg;
char g_dir[MAX_PATH];
char g_gameDir[MAX_PATH];
DWORD g_mainThread;
int g_wine;
char g_wineVersion[64];
char g_wineHost[64];
static char s_ini[MAX_PATH];

/* ======================= logging ======================= */
static HANDLE s_log = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION s_logCs;
static LARGE_INTEGER s_qpf, s_qp0;

void log_open(const char *path) {
    InitializeCriticalSection(&s_logCs);
    QueryPerformanceFrequency(&s_qpf);
    QueryPerformanceCounter(&s_qp0);
    s_log = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

void log_write(int level, const char *fmt, ...) {
    if (s_log == INVALID_HANDLE_VALUE || level > g_cfg.logLevel) return;
    char buf[2048];
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    double t = (double)(now.QuadPart - s_qp0.QuadPart) / (double)s_qpf.QuadPart;
    int n = snprintf(buf, sizeof buf, "[%9.3f][%5lu] %s", t, GetCurrentThreadId(),
                     level == 0 ? "ERROR " : (level == 2 ? "  " : ""));
    va_list ap; va_start(ap, fmt);
    int m = vsnprintf(buf + n, sizeof buf - n - 2, fmt, ap);
    va_end(ap);
    if (m < 0) m = 0;
    n += m; if (n > (int)sizeof buf - 3) n = sizeof buf - 3;
    buf[n++] = '\r'; buf[n++] = '\n';
    EnterCriticalSection(&s_logCs);
    DWORD w; WriteFile(s_log, buf, n, &w, NULL);
    LeaveCriticalSection(&s_logCs);
}

/* ======================= ini ======================= */
void ini_str(const char *sec, const char *key, const char *def, char *out, int n) {
    GetPrivateProfileStringA(sec, key, def, out, n, s_ini);
    /* strip inline comments and trailing spaces */
    char *c = strchr(out, ';'); if (c) *c = 0;
    size_t l = strlen(out); while (l && (out[l-1] == ' ' || out[l-1] == '\t')) out[--l] = 0;
}
int ini_int(const char *sec, const char *key, int def) {
    char b[64], d[32]; snprintf(d, sizeof d, "%d", def);
    ini_str(sec, key, d, b, sizeof b);
    return (int)strtol(b, NULL, 0);
}
float ini_float(const char *sec, const char *key, float def) {
    char b[64], d[32]; snprintf(d, sizeof d, "%g", def);
    ini_str(sec, key, d, b, sizeof b);
    return (float)atof(b);
}

/* ======================= Wine / Proton ======================= */
/* Wine exports wine_get_version / wine_get_host_version from ntdll; Windows does not. */
static void detect_wine(void) {
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    if (!nt) return;
    typedef const char *(__cdecl *wine_get_version_t)(void);
    typedef void (__cdecl *wine_get_host_version_t)(const char **sysname, const char **release);
    wine_get_version_t gv = (wine_get_version_t)(void *)GetProcAddress(nt, "wine_get_version");
    if (!gv) return;
    g_wine = 1;
    const char *v = gv();
    snprintf(g_wineVersion, sizeof g_wineVersion, "%s", v ? v : "?");
    wine_get_host_version_t hv = (wine_get_host_version_t)(void *)GetProcAddress(nt, "wine_get_host_version");
    if (hv) {
        const char *sys = NULL, *rel = NULL; hv(&sys, &rel);
        snprintf(g_wineHost, sizeof g_wineHost, "%s %s", sys ? sys : "?", rel ? rel : "");
    }
}

static void load_config(void) {
    char s[64];
    g_cfg.enable   = ini_int("General", "Enable", 1);
    g_cfg.logLevel = ini_int("General", "LogLevel", 1);
    g_cfg.logFps   = ini_int("General", "LogFPS", 1);
    g_cfg.skipIntro = ini_int("General", "SkipIntro", 1);

    ini_str("Display", "Mode", "auto", s, sizeof s);
    g_cfg.dispMode = !_stricmp(s, "off") ? DISP_OFF : !_stricmp(s, "borderless") ? DISP_BORDERLESS :
                     !_stricmp(s, "fullscreen") ? DISP_FULLSCREEN : DISP_AUTO;
    if (g_wine && g_cfg.dispMode == DISP_AUTO) {
        /* Exclusive mode switches are unreliable under Wine (XWayland in particular): use the [Linux] choice. */
        ini_str("Linux", "DisplayMode", "borderless", s, sizeof s);
        g_cfg.dispMode = !_stricmp(s, "off") ? DISP_OFF : !_stricmp(s, "fullscreen") ? DISP_FULLSCREEN :
                         !_stricmp(s, "auto") ? DISP_AUTO : DISP_BORDERLESS;
    }
    g_cfg.refreshRate = ini_int("Display", "RefreshRate", 0);
    g_cfg.dpiAware    = ini_int("Display", "DpiAware", 1);

    g_cfg.upscale = ini_int("Upscale", "Enable", 1);
    ini_str("Upscale", "Filter", "easu", s, sizeof s);
    g_cfg.upFilter = !_stricmp(s, "lanczos") ? UPF_LANCZOS : !_stricmp(s, "bilinear") ? UPF_BILINEAR :
                     !_stricmp(s, "auto") ? UPF_AUTO : !_stricmp(s, "catmull") ? UPF_CATMULL : UPF_EASU;
    g_cfg.autoMarginMs = ini_float("Upscale", "AutoMarginMs", 1.0f);
    g_cfg.autoTailMs   = ini_float("Upscale", "AutoTailMs", 2.0f);
    ini_str("AntiAliasing", "Mode", "fxaa", s, sizeof s);
    g_cfg.aa = !_stricmp(s, "fxaa") ? 1 : 0;
    g_cfg.aaSubpix = ini_float("AntiAliasing", "Subpixel", 0.5f);
    g_cfg.tripleBuffer = ini_int("Display", "TripleBuffer", 1);
    g_cfg.flatThreshold = ini_float("Upscale", "FlatThreshold", 0.016f);

    g_cfg.sharpen   = ini_int("Sharpen", "Enable", 1);
    g_cfg.sharpness = ini_float("Sharpen", "Sharpness", 0.25f);
    g_cfg.denoise   = ini_int("Sharpen", "Denoise", 1);

    g_cfg.grade      = ini_int("Grade", "Enable", 0);
    g_cfg.warmth     = ini_float("Grade", "Warmth", 0.3f);
    g_cfg.contrast   = ini_float("Grade", "Contrast", 1.05f);
    g_cfg.saturation = ini_float("Grade", "Saturation", 1.05f);
    g_cfg.grain      = ini_float("Grade", "Grain", 0.0f);

    g_cfg.anisotropy = ini_int("Textures", "Anisotropy", 16);

    g_cfg.engine       = ini_int("Engine", "Enable", 1);
    g_cfg.shaderLOD    = ini_int("Engine", "ShaderLOD", -1);
    g_cfg.lodScale     = ini_float("Engine", "LODDistanceScale", 1.0f);
    g_cfg.imposterDist = ini_float("Engine", "ImposterDistance", 0.0f);
    g_cfg.highFps      = ini_int("Engine", "HighFPSMode", 0);

    g_cfg.pad      = ini_int("Controller", "Enable", 1);
    /* Wine already exposes every SDL-supported pad (PlayStation, Switch, generic) as an XInput pad,
       so the SDL3 layer would only add duplicates there unless asked for. */
    if (g_wine && !ini_int("Linux", "SdlControllers", 0)) g_cfg.pad = 0;
    g_cfg.rumble   = ini_int("Controller", "Rumble", 1);
    g_cfg.skipXbox = ini_int("Controller", "SkipXboxPads", 1);
    g_cfg.padOnlyWithoutXInput = ini_int("Controller", "OnlyWithoutXInput", 1);
    g_cfg.deadzone = ini_float("Controller", "Deadzone", 0.0f);

    g_cfg.dumpShaders     = ini_int("Shaders", "Dump", 0);
    g_cfg.overrideShaders = ini_int("Shaders", "Override", 1);
    g_cfg.keepCtab        = ini_int("Shaders", "KeepOriginalConstantTable", 1);
    g_cfg.hudNative       = ini_int("Upscale", "NativeHUD", 0);
}

/* ======================= IAT hooking ======================= */
int patch_ptr(void **slot, void *val, void **orig) {
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old)) return 0;
    if (orig && !*orig) *orig = *slot;
    *slot = val;
    VirtualProtect(slot, sizeof(void *), old, &old);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void *));
    return 1;
}

int iat_hook(HMODULE mod, const char *dll, const char *name, WORD ordinal, void *hook, void **orig) {
    if (!mod) return 0;
    BYTE *base = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS32 *nt = (IMAGE_NT_HEADERS32 *)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY *dd = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dd->VirtualAddress) return 0;
    IMAGE_IMPORT_DESCRIPTOR *imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dd->VirtualAddress);
    int hits = 0;
    for (; imp->Name; imp++) {
        if (_stricmp((char *)(base + imp->Name), dll)) continue;
        IMAGE_THUNK_DATA32 *iat = (IMAGE_THUNK_DATA32 *)(base + imp->FirstThunk);
        IMAGE_THUNK_DATA32 *ilt = imp->OriginalFirstThunk ? (IMAGE_THUNK_DATA32 *)(base + imp->OriginalFirstThunk) : NULL;
        for (int i = 0; iat[i].u1.Function; i++) {
            int match = 0;
            if (ilt) {
                DWORD v = ilt[i].u1.Ordinal;
                if (v & IMAGE_ORDINAL_FLAG32) match = !name && (WORD)(v & 0xFFFF) == ordinal;
                else if (name) match = !strcmp((char *)((IMAGE_IMPORT_BY_NAME *)(base + v))->Name, name);
            } else {
                HMODULE h = GetModuleHandleA(dll);
                void *p = h ? (void *)GetProcAddress(h, name ? name : MAKEINTRESOURCEA(ordinal)) : NULL;
                match = p && (void *)iat[i].u1.Function == p;
            }
            if (match) hits += patch_ptr((void **)&iat[i].u1.Function, hook, orig);
        }
    }
    return hits;
}

/* ======================= utilities ======================= */
int mem_readable(const void *p, size_t n) {
    if ((uintptr_t)p < 0x10000) return 0;
    MEMORY_BASIC_INFORMATION mbi;
    const BYTE *c = (const BYTE *)p, *end = c + n;
    while (c < end) {
        if (!VirtualQuery(c, &mbi, sizeof mbi)) return 0;
        if (mbi.State != MEM_COMMIT) return 0;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
        if (!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                             PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) return 0;
        c = (const BYTE *)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}

uint64_t fnv1a64(const void *p, size_t n) {
    const BYTE *b = (const BYTE *)p; uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ULL; }
    return h;
}

/* Length in bytes of SM1-3 bytecode: walk tokens, skipping comment blocks, until END (0x0000FFFF). */
size_t shader_size(const DWORD *code) {
    size_t i = 1; /* version token */
    for (;;) {
        DWORD t = code[i];
        if (t == 0x0000FFFF) return (i + 1) * 4;
        if ((t & 0xFFFF) == 0xFFFE) { i += 1 + ((t >> 16) & 0x7FFF); continue; }
        i++;
        if (i > (1u << 20)) return 0; /* sanity */
    }
}

/* ======================= entry ======================= */
static void init(HMODULE self) {
    GetModuleFileNameA(self, g_dir, MAX_PATH);
    char *s = strrchr(g_dir, '\\'); if (s) s[1] = 0;
    GetModuleFileNameA(NULL, g_gameDir, MAX_PATH);
    char exeName[MAX_PATH]; strcpy(exeName, (s = strrchr(g_gameDir, '\\')) ? s + 1 : g_gameDir);
    if (s) s[1] = 0;

    snprintf(s_ini, sizeof s_ini, "%sDSFRemaster.ini", g_dir);
    detect_wine();
    load_config();
    if (!g_cfg.enable) return;
    if (_stricmp(exeName, "Driver.exe")) return; /* only run inside the game */

    char lp[MAX_PATH]; snprintf(lp, sizeof lp, "%sDSFRemaster.log", g_dir);
    log_open(lp);
    g_mainThread = GetCurrentThreadId();
    LOGI("DSFRemaster %s (built " __DATE__ " " __TIME__ ") loaded into %s", DSFR_VERSION, exeName);

    {   /* environment summary */
        MEMORYSTATUSEX ms; memset(&ms, 0, sizeof ms); ms.dwLength = sizeof ms; GlobalMemoryStatusEx(&ms);
        IMAGE_NT_HEADERS32 *nt = (IMAGE_NT_HEADERS32 *)((BYTE *)GetModuleHandleA(NULL) + ((IMAGE_DOS_HEADER *)GetModuleHandleA(NULL))->e_lfanew);
        LOGI("Address space: %llu MB total virtual (LAA flag %s)", ms.ullTotalVirtual >> 20,
             (nt->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) ? "set" : "NOT set");
        char d3dpath[MAX_PATH] = "?"; HMODULE hd = GetModuleHandleA("d3d9.dll");
        if (hd) GetModuleFileNameA(hd, d3dpath, MAX_PATH);
        LOGI("d3d9.dll: %s", d3dpath);
        if (g_wine) LOGI("Running under Wine %s on %s (Display=%d, SDL controllers %s)", g_wineVersion,
                         g_wineHost[0] ? g_wineHost : "?", g_cfg.dispMode, g_cfg.pad ? "on" : "off (Wine provides XInput)");
    }

    if (g_cfg.dpiAware && g_cfg.dispMode != DISP_OFF) {
        /* System-DPI aware: the game sees real pixels (at 150% scaling Windows would otherwise
           report a 1280x720 desktop and DWM-stretch any window we make). */
        BOOL ok = SetProcessDPIAware();
        LOGI("DPI awareness: %s (system DPI %u)", ok ? "enabled" : "failed", GetDpiForSystem());
    }

    HMODULE exe = GetModuleHandleA(NULL);
    HMODULE dfe = GetModuleHandleA("DfEngine.dll");
    engine_init();
    shaders_init();
    d3d_install(exe);
    window_install(exe, dfe);
    if (g_cfg.pad) pad_install(exe);
    intro_install(exe);
    debug_start();
    LOGI("Init done (Display=%d Upscale=%d Filter=%d Sharpen=%d/%.2f AF=%d Engine=%d Pad=%d Dump=%d)",
         g_cfg.dispMode, g_cfg.upscale, g_cfg.upFilter, g_cfg.sharpen, g_cfg.sharpness, g_cfg.anisotropy,
         g_cfg.engine, g_cfg.pad, g_cfg.dumpShaders);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        init(inst);
    }
    return TRUE;
}
