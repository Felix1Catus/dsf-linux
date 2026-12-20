/* DSFRemaster - minimal x86 inline detours.
 *
 * Windows 10's d3d9 keeps a per-device vtable copy in heap memory and rewrites it (e.g. around state-block
 * recording), so vtable patches get silently undone. We therefore patch the function code: copy whole
 * instructions covering >= 5 bytes into a trampoline, then write a JMP rel32 to the hook. Only a whitelist of
 * position-independent prologue instructions is accepted (plus an existing JMP rel32, which is relocated);
 * anything else makes detour_install() fail so the caller can fall back to a vtable patch. */
#include "common.h"
#include <string.h>

static BYTE *s_page; static size_t s_used;

static int insn_len(const BYTE *p) {
    switch (p[0]) {
    case 0x8B: if (p[1] == 0xFF || p[1] == 0xEC) return 2; break;     /* mov edi,edi | mov ebp,esp */
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x55: case 0x56: case 0x57: return 1;  /* push reg */
    case 0x6A: return 2;                                               /* push imm8 */
    case 0x68: case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBE: case 0xBF: return 5;  /* push/mov imm32 */
    case 0x83: if (p[1] == 0xE4 || p[1] == 0xEC) return 3; break;     /* and esp,imm8 | sub esp,imm8 */
    case 0x81: if (p[1] == 0xEC) return 6; break;                      /* sub esp,imm32 */
    case 0xFF: if (p[1] == 0x75) return 3; break;                      /* push [ebp+imm8] */
    case 0x33: if (p[1] == 0xC0 || p[1] == 0xD2 || p[1] == 0xC9) return 2; break;  /* xor r,r */
    case 0xE9: return 5;                                               /* jmp rel32 (relocated) */
    }
    return 0;
}

int detour_install(void *target, void *hook, void **orig) {
    BYTE *t = (BYTE *)target;
    if (!t || !mem_readable(t, 16)) return 0;
    if (t[0] == 0xE9 && t + 5 + *(int32_t *)(t + 1) == (BYTE *)hook) return 1;   /* already ours */
    int n = 0;
    while (n < 5) {
        int l = insn_len(t + n);
        if (!l || (t[n] == 0xE9 && n != 0)) {
            LOGV("detour: unsupported prologue at %p (%02x %02x %02x %02x %02x %02x)", (void *)t, t[0], t[1], t[2], t[3], t[4], t[5]);
            return 0;
        }
        n += l;
    }
    if (!s_page) {
        s_page = (BYTE *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (!s_page) return 0;
    }
    if (s_used + 32 > 4096) return 0;
    BYTE *tr = s_page + s_used; s_used += 32;
    memcpy(tr, t, n);
    if (t[0] == 0xE9) {   /* relocate an existing jmp (another hook was here first) */
        BYTE *dest = t + 5 + *(int32_t *)(t + 1);
        *(int32_t *)(tr + 1) = (int32_t)(dest - (tr + 5));
    }
    tr[n] = 0xE9;
    *(int32_t *)(tr + n + 1) = (int32_t)((t + n) - (tr + n + 5));
    FlushInstructionCache(GetCurrentProcess(), tr, n + 5);

    DWORD old;
    if (!VirtualProtect(t, n, PAGE_EXECUTE_READWRITE, &old)) return 0;
    *orig = tr;
    BYTE patch[16];
    patch[0] = 0xE9; *(int32_t *)(patch + 1) = (int32_t)((BYTE *)hook - (t + 5));
    for (int i = 5; i < n; i++) patch[i] = 0x90;
    memcpy(t, patch, n);
    VirtualProtect(t, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), t, n);
    return 1;
}
