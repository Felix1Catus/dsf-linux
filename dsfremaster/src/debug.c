/* DSFRemaster - watchdog: if no frame is presented for a while, log device state and every thread's
 * call-stack candidates (return addresses into executable images) so stalls can be diagnosed from the log. */
#include "common.h"
#include <tlhelp32.h>
#include <string.h>

volatile LONG g_frameCount;

static int is_code(DWORD v) {
    MEMORY_BASIC_INFORMATION mbi;
    if (v < 0x10000 || !VirtualQuery((void *)(uintptr_t)v, &mbi, sizeof mbi)) return 0;
    return mbi.Type == MEM_IMAGE && (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
}

static int addr_name(DWORD v, char *out, int n) {
    HMODULE m = NULL; char path[MAX_PATH];
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)v, &m) || !m)
        return snprintf(out, n, " %08lx", v);
    GetModuleFileNameA(m, path, MAX_PATH);
    char *b = strrchr(path, '\\'); b = b ? b + 1 : path;
    if (m == GetModuleHandleA(NULL)) return snprintf(out, n, " %08lx", v);   /* Driver.exe: absolute VA */
    return snprintf(out, n, " %s+%lx", b, v - (DWORD)(uintptr_t)m);
}

static void dump_threads(void) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te; te.dwSize = sizeof te;
    DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    static DWORD stack[4096];
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!th) continue;
        CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        SIZE_T got = 0;
        if (SuspendThread(th) != (DWORD)-1) {
            if (GetThreadContext(th, &c)) {
                for (SIZE_T off = 0; off < sizeof stack; off += 1024) {
                    SIZE_T r = 0;
                    if (!ReadProcessMemory(GetCurrentProcess(), (BYTE *)(uintptr_t)c.Esp + off, (BYTE *)stack + off, 1024, &r) || r != 1024) break;
                    got += r;
                }
            }
            ResumeThread(th);
        }
        CloseHandle(th);
        char line[1600]; int n = snprintf(line, sizeof line, "  thread %5lu%s eip", te.th32ThreadID, te.th32ThreadID == g_mainThread ? "*" : " ");
        n += addr_name(c.Eip, line + n, sizeof line - n);
        n += snprintf(line + n, sizeof line - n, " | stack:");
        int cands = 0;
        for (SIZE_T i = 0; i < got / 4 && cands < 24 && n < (int)sizeof line - 48; i++)
            if (is_code(stack[i])) { n += addr_name(stack[i], line + n, sizeof line - n); cands++; }
        LOGI("%s", line);
    }
    CloseHandle(snap);
}

static DWORD WINAPI watchdog(LPVOID p) {
    (void)p;
    LONG last = -1; int dumps = 0, still = 0;
    for (;;) {
        Sleep(1000);
        if (!g_dev) continue;
        LONG f = g_frameCount;
        if (f != last) { last = f; still = 0; continue; }
        if (++still < 6 || dumps >= 3) continue;
        still = 0; dumps++;
        HRESULT tcl = IDirect3DDevice9_TestCooperativeLevel(g_dev);
        HWND fg = GetForegroundWindow();
        LOGI("Watchdog: no frame presented for 6 s (frames so far %ld). TestCooperativeLevel=0x%08lx foreground=%p game=%p",
             f, tcl, (void *)fg, (void *)g_hwnd);
        {
            void **vt = *(void ***)g_dev;
            char a[64], b[64], c[64];
            addr_name((DWORD)(uintptr_t)vt, a, sizeof a);
            addr_name((DWORD)(uintptr_t)vt[17], b, sizeof b);
            addr_name((DWORD)(uintptr_t)vt[16], c, sizeof c);
            LOGI("Watchdog: device %p vtbl%s Present(17)=%s Reset(16)=%s", (void *)g_dev, a, b, c);
        }
        if (dumps == 1) dump_threads();
    }
    return 0;
}

void debug_start(void) {
    if (!ini_int("General", "Watchdog", 1)) return;
    HANDLE h = CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    if (h) CloseHandle(h);
}
