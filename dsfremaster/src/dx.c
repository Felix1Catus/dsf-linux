/* DSFRemaster - runtime-loaded D3DCompiler_47 (HLSL -> SM3) and D3DX9_36 (SM1-3 assemble/disassemble/constants). */
#include "common.h"
#include <d3dcompiler.h>
#include <d3dx9shader.h>
#include <stdlib.h>
#include <string.h>

typedef HRESULT (WINAPI *D3DCompile_t)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR,
                                       UINT, UINT, ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *D3DXDisassembleShader_t)(const DWORD *, BOOL, LPCSTR, LPD3DXBUFFER *);
typedef HRESULT (WINAPI *D3DXAssembleShader_t)(LPCSTR, UINT, const D3DXMACRO *, LPD3DXINCLUDE, DWORD, LPD3DXBUFFER *, LPD3DXBUFFER *);
typedef HRESULT (WINAPI *D3DXGetShaderConstantTable_t)(const DWORD *, LPD3DXCONSTANTTABLE *);

static D3DCompile_t fnD3DCompile;
static D3DXDisassembleShader_t pDisasm;
static D3DXAssembleShader_t pAsm;
static D3DXGetShaderConstantTable_t pGetCT;
static int s_loaded;

int dx_load(void) {
    if (s_loaded) return fnD3DCompile != NULL;
    s_loaded = 1;
    HMODULE c = LoadLibraryA("d3dcompiler_47.dll");
    if (c) fnD3DCompile = (D3DCompile_t)GetProcAddress(c, "D3DCompile");
    HMODULE x = GetModuleHandleA("d3dx9_36.dll");
    if (!x) x = LoadLibraryA("d3dx9_36.dll");
    if (x) {
        pDisasm = (D3DXDisassembleShader_t)GetProcAddress(x, "D3DXDisassembleShader");
        pAsm = (D3DXAssembleShader_t)GetProcAddress(x, "D3DXAssembleShader");
        pGetCT = (D3DXGetShaderConstantTable_t)GetProcAddress(x, "D3DXGetShaderConstantTable");
    }
    LOGI("D3DCompile: %s, D3DX9_36: %s", fnD3DCompile ? "ok" : "missing", (pDisasm && pAsm && pGetCT) ? "ok" : "missing");
    return fnD3DCompile != NULL;
}

void *dx_compile(const char *src, size_t len, const char *name, const char *entry, const char *target, size_t *outLen, char *err, size_t errLen) {
    if (!dx_load()) { snprintf(err, errLen, "d3dcompiler_47.dll missing"); return NULL; }
    ID3DBlob *code = NULL, *msg = NULL;
    HRESULT hr = fnD3DCompile(src, len, name, NULL, NULL, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &msg);
    if (msg) {
        snprintf(err, errLen, "%.*s", (int)ID3D10Blob_GetBufferSize(msg), (const char *)ID3D10Blob_GetBufferPointer(msg));
        ID3D10Blob_Release(msg);
    }
    if (FAILED(hr) || !code) { if (code) ID3D10Blob_Release(code); return NULL; }
    size_t n = ID3D10Blob_GetBufferSize(code);
    void *out = malloc(n);
    if (out) memcpy(out, ID3D10Blob_GetBufferPointer(code), n);
    ID3D10Blob_Release(code);
    *outLen = n;
    return out;
}

void dx_free(void *p) { free(p); }

char *dx_disassemble(const DWORD *code, size_t *outLen) {
    dx_load();
    if (!pDisasm) return NULL;
    LPD3DXBUFFER b = NULL;
    if (FAILED(pDisasm(code, FALSE, NULL, &b)) || !b) return NULL;
    size_t n = ID3DXBuffer_GetBufferSize(b);
    char *out = (char *)malloc(n + 1);
    if (out) { memcpy(out, ID3DXBuffer_GetBufferPointer(b), n); out[n] = 0; while (n && !out[n - 1]) n--; }
    ID3DXBuffer_Release(b);
    *outLen = n;
    return out;
}

void *dx_assemble(const char *src, size_t len, size_t *outLen, char *err, size_t errLen) {
    dx_load();
    if (!pAsm) { snprintf(err, errLen, "d3dx9_36.dll missing"); return NULL; }
    LPD3DXBUFFER code = NULL, msg = NULL;
    HRESULT hr = pAsm(src, (UINT)len, NULL, NULL, 0, &code, &msg);
    if (msg) {
        snprintf(err, errLen, "%.*s", (int)ID3DXBuffer_GetBufferSize(msg), (const char *)ID3DXBuffer_GetBufferPointer(msg));
        ID3DXBuffer_Release(msg);
    }
    if (FAILED(hr) || !code) { if (code) ID3DXBuffer_Release(code); return NULL; }
    size_t n = ID3DXBuffer_GetBufferSize(code);
    void *out = malloc(n);
    if (out) memcpy(out, ID3DXBuffer_GetBufferPointer(code), n);
    ID3DXBuffer_Release(code);
    *outLen = n;
    return out;
}

/* The game reads constant tables from the ORIGINAL bytecode (D3DXGetShaderConstantTable), so a replacement
   must keep every original constant at the same register. Log any difference. */
void dx_compare_constants(const DWORD *orig, const DWORD *repl, const char *tag) {
    dx_load();
    if (!pGetCT) return;
    LPD3DXCONSTANTTABLE a = NULL, b = NULL;
    if (FAILED(pGetCT(orig, &a)) || !a) return;
    if (FAILED(pGetCT(repl, &b)) || !b) {
        LOGI("%s: replacement has no constant table (cannot verify register layout)", tag);
        ID3DXConstantTable_Release(a); return;
    }
    D3DXCONSTANTTABLE_DESC da;
    ID3DXConstantTable_GetDesc(a, &da);
    int bad = 0;
    for (UINT i = 0; i < da.Constants; i++) {
        D3DXHANDLE h = ID3DXConstantTable_GetConstant(a, NULL, i);
        D3DXCONSTANT_DESC ca, cb; UINT n = 1;
        if (!h || FAILED(ID3DXConstantTable_GetConstantDesc(a, h, &ca, &n))) continue;
        D3DXHANDLE hb = ID3DXConstantTable_GetConstantByName(b, NULL, ca.Name);
        n = 1;
        if (!hb || FAILED(ID3DXConstantTable_GetConstantDesc(b, hb, &cb, &n))) {
            LOGV("%s: constant %s (reg %u) not used by replacement", tag, ca.Name, ca.RegisterIndex); continue;
        }
        if (ca.RegisterSet != cb.RegisterSet || ca.RegisterIndex != cb.RegisterIndex || cb.RegisterCount > ca.RegisterCount) {
            LOGE("%s: constant %s moved: set %d reg %u x%u -> set %d reg %u x%u (pin it with : register(...))", tag, ca.Name,
                 ca.RegisterSet, ca.RegisterIndex, ca.RegisterCount, cb.RegisterSet, cb.RegisterIndex, cb.RegisterCount);
            bad++;
        }
    }
    if (!bad) LOGV("%s: constant layout matches (%u constants)", tag, da.Constants);
    ID3DXConstantTable_Release(a); ID3DXConstantTable_Release(b);
}
