/* DSFRemaster - shader dump / replace framework (Tier 2).
 *
 * Every CreateVertexShader/CreatePixelShader is identified by a 64-bit FNV-1a hash of its bytecode.
 *   [Shaders] Dump=1     -> scripts\shaders\dump\{vs,ps}_<hash>.bin + .asm (D3DX disassembly)
 *   [Shaders] Override=1 -> scripts\shaders\override\{vs,ps}_<hash>.{hlsl,asm,bin} replaces that shader
 * .hlsl: entry point "main", target = the original's model (ps_3_0 / ps_2_0 / ps_2_a ...) unless the first
 *        line is "//target=ps_3_0". Keep the original constant registers (the game reads the ORIGINAL
 *        constant table) - mismatches are logged.
 * .asm:  D3DX assembler syntax (start from the dumped .asm).  .bin: raw bytecode. */
#include "common.h"
#include <stdlib.h>
#include <string.h>

typedef struct Ovr { uint64_t hash; int pixel; int kind; /* 0 hlsl 1 asm 2 bin */ } Ovr;
static Ovr *s_ovr; static int s_novr;
static char s_dumpDir[MAX_PATH], s_ovrDir[MAX_PATH];
static volatile LONG s_count[2], s_dumped, s_replaced, s_failed;
static CRITICAL_SECTION s_cs;

static int parse_name(const char *fn, Ovr *o) {
    /* vs_0123456789abcdef.ext */
    if (strlen(fn) < 3 + 16 + 4 || fn[2] != '_') return 0;
    if (!_strnicmp(fn, "ps", 2)) o->pixel = 1; else if (!_strnicmp(fn, "vs", 2)) o->pixel = 0; else return 0;
    char hex[17]; memcpy(hex, fn + 3, 16); hex[16] = 0;
    char *end; o->hash = strtoull(hex, &end, 16);
    if (*end) return 0;
    const char *ext = fn + 19;
    if (!_stricmp(ext, ".hlsl")) o->kind = 0; else if (!_stricmp(ext, ".asm")) o->kind = 1;
    else if (!_stricmp(ext, ".bin")) o->kind = 2; else return 0;
    return 1;
}

void shaders_init(void) {
    InitializeCriticalSection(&s_cs);
    snprintf(s_dumpDir, sizeof s_dumpDir, "%sshaders\\dump\\", g_dir);
    snprintf(s_ovrDir, sizeof s_ovrDir, "%sshaders\\override\\", g_dir);
    if (g_cfg.dumpShaders) {
        char d[MAX_PATH]; snprintf(d, sizeof d, "%sshaders", g_dir);
        CreateDirectoryA(d, NULL); CreateDirectoryA(s_dumpDir, NULL);
        LOGI("Shader dump enabled -> %s", s_dumpDir);
    }
    if (!g_cfg.overrideShaders) return;
    char pat[MAX_PATH]; snprintf(pat, sizeof pat, "%s*.*", s_ovrDir);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        Ovr o;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!parse_name(fd.cFileName, &o)) continue;
        Ovr *n = realloc(s_ovr, (s_novr + 1) * sizeof *s_ovr);
        if (!n) break;
        s_ovr = n; s_ovr[s_novr++] = o;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    LOGI("Shader overrides found: %d", s_novr);
}

static void *read_file(const char *path, size_t *len) {
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    DWORD n = GetFileSize(f, NULL), r = 0;
    char *b = (char *)malloc(n + 1);
    if (b && ReadFile(f, b, n, &r, NULL) && r == n) { b[n] = 0; *len = n; } else { free(b); b = NULL; }
    CloseHandle(f);
    return b;
}

static void write_file(const char *path, const void *data, size_t len) {
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;   /* exists already */
    DWORD w; WriteFile(f, data, (DWORD)len, &w, NULL);
    CloseHandle(f);
}

static void dump(const char *base, const DWORD *code, size_t n) {
    char p[MAX_PATH];
    snprintf(p, sizeof p, "%s%s.bin", s_dumpDir, base);
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) return;
    write_file(p, code, n);
    size_t al; char *as = dx_disassemble(code, &al);
    if (as) { snprintf(p, sizeof p, "%s%s.asm", s_dumpDir, base); write_file(p, as, al); free(as); }
    InterlockedIncrement(&s_dumped);
}

static void *build_override(const Ovr *o, const char *base, const DWORD *orig, size_t *outLen) {
    static const char *ext[] = { ".hlsl", ".asm", ".bin" };
    char p[MAX_PATH]; snprintf(p, sizeof p, "%s%s%s", s_ovrDir, base, ext[o->kind]);
    size_t len; char *src = (char *)read_file(p, &len);
    if (!src) { LOGE("Override %s: cannot read %s", base, p); return NULL; }
    void *code = NULL; char err[2048] = "";
    if (o->kind == 2) { code = src; *outLen = len; src = NULL; }
    else if (o->kind == 1) code = dx_assemble(src, len, outLen, err, sizeof err);
    else {
        char target[16];
        DWORD v = orig[0]; int major = (v >> 8) & 0xFF, minor = v & 0xFF;
        if (!strncmp(src, "//target=", 9)) { snprintf(target, sizeof target, "%.*s", (int)strcspn(src + 9, "\r\n "), src + 9); }
        else if (major == 2 && minor == 1) snprintf(target, sizeof target, "%s_2_a", o->pixel ? "ps" : "vs");
        else snprintf(target, sizeof target, "%s_%d_%d", o->pixel ? "ps" : "vs", major, minor);
        code = dx_compile(src, len, p, "main", target, outLen, err, sizeof err);
    }
    free(src);
    if (!code) LOGE("Override %s failed to build: %s", base, err);
    return code;
}

/* Locate the CTAB comment block (constant table) in SM1-3 bytecode: returns DWORD index of its comment token. */
static int find_ctab(const DWORD *c, size_t dwords, DWORD *lenOut) {
    for (size_t i = 1; i < dwords; ) {
        DWORD t = c[i];
        if (t == 0x0000FFFF) break;
        if ((t & 0xFFFF) == 0xFFFE) {
            DWORD l = (t >> 16) & 0x7FFF;
            if (l >= 1 && i + 1 < dwords && c[i + 1] == 0x42415443 /* 'CTAB' */) { *lenOut = l; return (int)i; }
            i += 1 + l; continue;
        }
        i++;
    }
    return -1;
}

/* The game reflects shaders with D3DXGetShaderConstantTable(), so every replacement carries the ORIGINAL
   constant table (replacements must keep the original registers anyway). Assembled .asm has no CTAB at all,
   and compiled HLSL may name things differently - both would otherwise break the game's reflection. */
static void *splice_ctab(const DWORD *orig, void *repl, size_t *len, const char *tag) {
    size_t on = shader_size(orig) / 4, rn = *len / 4;
    DWORD ol = 0, rlen = 0;
    int oi = find_ctab(orig, on, &ol);
    if (oi < 0) return repl;                                  /* original had none: nothing to keep */
    const DWORD *r = (const DWORD *)repl;
    int ri = find_ctab(r, rn, &rlen);
    size_t outn = rn - (ri >= 0 ? 1 + rlen : 0) + 1 + ol;
    DWORD *o = (DWORD *)malloc(outn * 4);
    if (!o) return repl;
    size_t k = 0;
    o[k++] = r[0];                                            /* version token */
    memcpy(o + k, orig + oi, (1 + ol) * 4); k += 1 + ol;      /* original CTAB */
    for (size_t i = 1; i < rn; i++) {
        if (ri >= 0 && i == (size_t)ri) { i += rlen; continue; }  /* drop replacement's own CTAB */
        o[k++] = r[i];
    }
    LOGV("%s: original constant table spliced into replacement", tag);
    free(repl);
    *len = k * 4;
    return o;
}

/* ---------------- registry: shader object -> hash + source name ----------------
   Lets other modules (HUD split, tracer) recognise shaders cheaply at draw time. Open addressing,
   keyed by object pointer; entries of released shaders may linger (pointer reuse overwrites them). */
#define REG_SIZE 16384
typedef struct RegEnt { void *obj; uint64_t hash; char name[56]; } RegEnt;
static RegEnt s_reg[REG_SIZE];
static SRWLOCK s_regLock = SRWLOCK_INIT;

static void src_name(const DWORD *code, size_t n, char *out, size_t on) {
    /* debug info carries paths like R:\Resources\Shaders\Sprite\sprite.fx */
    const char *b = (const char *)code, *e = b + n, *key = "Shaders\\";
    out[0] = 0;
    for (const char *p = b; p + 8 < e; p++) {
        if (memcmp(p, key, 8)) continue;
        p += 8;
        size_t k = 0;
        while (p < e && k + 1 < on && *p >= 0x20 && *p < 0x7f && *p != '"') out[k++] = *p++;
        out[k] = 0;
        return;
    }
}

static void reg_put(void *obj, uint64_t h, const DWORD *code, size_t n) {
    if (!obj) return;
    uintptr_t i = ((uintptr_t)obj >> 3) & (REG_SIZE - 1);
    AcquireSRWLockExclusive(&s_regLock);
    for (int k = 0; k < REG_SIZE; k++, i = (i + 1) & (REG_SIZE - 1)) {
        if (!s_reg[i].obj || s_reg[i].obj == obj) {
            s_reg[i].obj = obj; s_reg[i].hash = h;
            src_name(code, n, s_reg[i].name, sizeof s_reg[i].name);
            break;
        }
    }
    ReleaseSRWLockExclusive(&s_regLock);
}

int shaders_lookup(void *obj, uint64_t *hash, const char **name) {
    if (!obj) return 0;
    uintptr_t i = ((uintptr_t)obj >> 3) & (REG_SIZE - 1);
    int found = 0;
    AcquireSRWLockShared(&s_regLock);
    for (int k = 0; k < REG_SIZE && s_reg[i].obj; k++, i = (i + 1) & (REG_SIZE - 1)) {
        if (s_reg[i].obj == obj) { if (hash) *hash = s_reg[i].hash; if (name) *name = s_reg[i].name; found = 1; break; }
    }
    ReleaseSRWLockShared(&s_regLock);
    return found;
}

HRESULT shaders_create(IDirect3DDevice9 *dev, int isPixel, const DWORD *code, void **out,
                       HRESULT (WINAPI *orig)(IDirect3DDevice9 *, const DWORD *, void **)) {
    if (!code) return orig(dev, code, out);
    if (!g_cfg.dumpShaders && !s_novr) {
        HRESULT hr0 = orig(dev, code, out);
        if (SUCCEEDED(hr0) && out) {
            size_t n0 = shader_size(code);
            if (n0) reg_put(*out, fnv1a64(code, n0), code, n0);
        }
        return hr0;
    }
    size_t n = shader_size(code);
    if (!n) return orig(dev, code, out);
    uint64_t h = fnv1a64(code, n);
    char base[32]; snprintf(base, sizeof base, "%s_%016llx", isPixel ? "ps" : "vs", (unsigned long long)h);
    InterlockedIncrement(&s_count[isPixel]);

    EnterCriticalSection(&s_cs);
    if (g_cfg.dumpShaders) dump(base, code, n);
    const Ovr *o = NULL;
    for (int i = 0; i < s_novr; i++) if (s_ovr[i].hash == h && s_ovr[i].pixel == isPixel) { o = &s_ovr[i]; break; }
    void *repl = NULL; size_t rl = 0;
    if (o) repl = build_override(o, base, code, &rl);
    LeaveCriticalSection(&s_cs);

    if (repl) {
        dx_compare_constants(code, (const DWORD *)repl, base);
        if (g_cfg.keepCtab) repl = splice_ctab(code, repl, &rl, base);
        HRESULT hr = orig(dev, (const DWORD *)repl, out);
        free(repl);
        if (SUCCEEDED(hr)) { InterlockedIncrement(&s_replaced); LOGI("Shader %s replaced", base); reg_put(*out, h, code, n); return hr; }
        InterlockedIncrement(&s_failed);
        LOGE("Shader %s: device rejected replacement (0x%08lx); using original", base, hr);
    }
    HRESULT hr = orig(dev, code, out);
    if (SUCCEEDED(hr) && out) reg_put(*out, h, code, n);
    LONG total = s_count[0] + s_count[1];
    if (g_cfg.dumpShaders && (total % 250) == 0)
        LOGI("Shaders seen: %ld VS, %ld PS (%ld dumped, %ld replaced)", s_count[0], s_count[1], s_dumped, s_replaced);
    return hr;
}
