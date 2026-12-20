/* DSFRemaster - generic controller support: SDL3 gamepads (DualShock/DualSense/Switch/generic) exposed as XInput.
 *
 * Driver.exe imports XINPUT1_3 by ordinal: #2 XInputGetState, #3 XInputSetState, #4 XInputGetCapabilities.
 * Real XInput pads always win their slot; SDL pads fill the free slots. Xbox-type SDL devices are skipped
 * (they are already visible through XInput). SDL3.dll is loaded at runtime - if absent, this is a no-op.
 * Wheels keep going through DirectInput8 + Input\<vid>\<pid>\ForceFeedback.ini, untouched. */
#include "common.h"
#include <xinput.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>

typedef uint32_t SDL_JoystickID;
typedef struct SDL_Gamepad SDL_Gamepad;
#define SDL_INIT_GAMEPAD 0x00002000u
enum { GP_SOUTH, GP_EAST, GP_WEST, GP_NORTH, GP_BACK, GP_GUIDE, GP_START, GP_LSTICK, GP_RSTICK,
       GP_LSHOULDER, GP_RSHOULDER, GP_DUP, GP_DDOWN, GP_DLEFT, GP_DRIGHT };
enum { AX_LX, AX_LY, AX_RX, AX_RY, AX_LT, AX_RT };
enum { TYPE_XBOX360 = 2, TYPE_XBOXONE = 3 };

static struct {
    HMODULE h;
    bool (__cdecl *Init)(uint32_t);
    bool (__cdecl *SetHint)(const char *, const char *);
    SDL_JoystickID *(__cdecl *GetGamepads)(int *);
    SDL_Gamepad *(__cdecl *OpenGamepad)(SDL_JoystickID);
    void (__cdecl *CloseGamepad)(SDL_Gamepad *);
    bool (__cdecl *GamepadConnected)(SDL_Gamepad *);
    int (__cdecl *GetGamepadTypeForID)(SDL_JoystickID);
    const char *(__cdecl *GetGamepadNameForID)(SDL_JoystickID);
    bool (__cdecl *GetGamepadButton)(SDL_Gamepad *, int);
    int16_t (__cdecl *GetGamepadAxis)(SDL_Gamepad *, int);
    bool (__cdecl *RumbleGamepad)(SDL_Gamepad *, uint16_t, uint16_t, uint32_t);
    void (__cdecl *UpdateGamepads)(void);
    void (__cdecl *free)(void *);
    const char *(__cdecl *GetError)(void);
} sdl;

typedef struct Pad {
    SDL_JoystickID id;
    SDL_Gamepad *gp;
    int slot;                      /* 0..3 or -1 */
    XINPUT_STATE last;
    WORD rumL, rumR; DWORD rumTick;
} Pad;

static DWORD (WINAPI *o_GetState)(DWORD, XINPUT_STATE *);
static DWORD (WINAPI *o_SetState)(DWORD, XINPUT_VIBRATION *);
static DWORD (WINAPI *o_GetCaps)(DWORD, DWORD, XINPUT_CAPABILITIES *);

static CRITICAL_SECTION s_cs;
static int s_state;                /* 0 not tried, 1 ready, -1 unavailable */
static Pad s_pads[8];
static int s_npads;
static DWORD s_lastScan, s_lastUpdate;
static unsigned s_realMask;        /* slots with a real XInput pad */

static int sdl_load(void) {
    char p[MAX_PATH];
    snprintf(p, sizeof p, "%sSDL3.dll", g_gameDir);
    sdl.h = LoadLibraryA(p);
    if (!sdl.h) { snprintf(p, sizeof p, "%sSDL3.dll", g_dir); sdl.h = LoadLibraryA(p); }
    if (!sdl.h) { LOGI("Controller: SDL3.dll not found - generic pad support off"); return 0; }
#define L(f, n) if (!(*(FARPROC *)&sdl.f = GetProcAddress(sdl.h, n))) { LOGE("Controller: SDL3 lacks %s", n); return 0; }
    L(Init, "SDL_Init") L(SetHint, "SDL_SetHint") L(GetGamepads, "SDL_GetGamepads") L(OpenGamepad, "SDL_OpenGamepad")
    L(CloseGamepad, "SDL_CloseGamepad") L(GamepadConnected, "SDL_GamepadConnected")
    L(GetGamepadTypeForID, "SDL_GetGamepadTypeForID") L(GetGamepadNameForID, "SDL_GetGamepadNameForID")
    L(GetGamepadButton, "SDL_GetGamepadButton") L(GetGamepadAxis, "SDL_GetGamepadAxis")
    L(RumbleGamepad, "SDL_RumbleGamepad") L(UpdateGamepads, "SDL_UpdateGamepads") L(free, "SDL_free") L(GetError, "SDL_GetError")
#undef L
    sdl.SetHint("SDL_JOYSTICK_THREAD", "1");
    sdl.SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
    if (!sdl.Init(SDL_INIT_GAMEPAD)) { LOGE("Controller: SDL_Init failed: %s", sdl.GetError()); return 0; }
    LOGI("Controller: SDL3 ready (%s)", p);
    return 1;
}

static void scan(void) {
    /* real XInput occupancy */
    s_realMask = 0;
    for (DWORD i = 0; i < 4; i++) { XINPUT_STATE st; if (o_GetState(i, &st) == ERROR_SUCCESS) s_realMask |= 1u << i; }

    /* drop disconnected */
    for (int i = 0; i < s_npads; i++) {
        if (!sdl.GamepadConnected(s_pads[i].gp)) {
            LOGI("Controller: pad %u left slot %d", s_pads[i].id, s_pads[i].slot);
            sdl.CloseGamepad(s_pads[i].gp);
            s_pads[i--] = s_pads[--s_npads];
        }
    }
    /* open new */
    int n = 0; SDL_JoystickID *ids = sdl.GetGamepads(&n);
    for (int k = 0; ids && k < n; k++) {
        int known = 0;
        for (int i = 0; i < s_npads; i++) if (s_pads[i].id == ids[k]) known = 1;
        if (known || s_npads >= (int)(sizeof s_pads / sizeof *s_pads)) continue;
        int type = sdl.GetGamepadTypeForID(ids[k]);
        if (g_cfg.skipXbox && (type == TYPE_XBOX360 || type == TYPE_XBOXONE)) continue;
        SDL_Gamepad *gp = sdl.OpenGamepad(ids[k]);
        if (!gp) continue;
        Pad *p = &s_pads[s_npads++]; memset(p, 0, sizeof *p);
        p->id = ids[k]; p->gp = gp; p->slot = -1;
        LOGI("Controller: opened \"%s\" (type %d)", sdl.GetGamepadNameForID(ids[k]), type);
    }
    if (ids) sdl.free(ids);

    /* (re)assign slots: real pads take precedence */
    unsigned used = s_realMask;
    for (int i = 0; i < s_npads; i++) if (s_pads[i].slot >= 0 && !(used & (1u << s_pads[i].slot))) used |= 1u << s_pads[i].slot; else s_pads[i].slot = -1;
    for (int i = 0; i < s_npads; i++) {
        if (s_pads[i].slot >= 0) continue;
        for (int sl = 0; sl < 4; sl++) if (!(used & (1u << sl))) { s_pads[i].slot = sl; used |= 1u << sl; LOGI("Controller: pad %u -> XInput slot %d", s_pads[i].id, sl); break; }
    }
}

static int s_xiPresent = -1; static DWORD s_lastXiCheck;

static Pad *pad_for(DWORD slot) {
    if (g_cfg.padOnlyWithoutXInput) {
        DWORD t = GetTickCount();
        if (s_xiPresent < 0 || t - s_lastXiCheck > 2000) {
            int any = 0; XINPUT_STATE st;
            for (DWORD i = 0; i < 4; i++) if (o_GetState(i, &st) == ERROR_SUCCESS) any = 1;
            if (any != s_xiPresent)
                LOGI(any ? "Controller: XInput pad present - SDL layer dormant (avoids duplicates from DS4Windows/Steam/ViGEm)"
                         : "Controller: no XInput pad - SDL layer active");
            s_xiPresent = any; s_lastXiCheck = t;
        }
        if (s_xiPresent) return NULL;
    }
    if (s_state == 0) { s_state = sdl_load() ? 1 : -1; s_lastScan = GetTickCount() - 100000; }
    if (s_state != 1) return NULL;
    DWORD now = GetTickCount();
    if (now - s_lastScan > 1000) { s_lastScan = now; scan(); }
    if (now - s_lastUpdate >= 2) { s_lastUpdate = now; sdl.UpdateGamepads(); }
    for (int i = 0; i < s_npads; i++) if (s_pads[i].slot == (int)slot) return &s_pads[i];
    return NULL;
}

static SHORT stick(int v) { return (SHORT)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

static void deadzone(SHORT *x, SHORT *y) {
    if (g_cfg.deadzone <= 0.0f) return;
    float fx = *x / 32767.0f, fy = *y / 32767.0f, m = fx * fx + fy * fy;
    float dz = g_cfg.deadzone;
    if (m < dz * dz) { *x = *y = 0; return; }
    /* rescale outside the deadzone (radial) */
    float len = sqrtf(m), k = (len - dz) / (1.0f - dz) / len;
    *x = stick((int)(fx * k * 32767.0f)); *y = stick((int)(fy * k * 32767.0f));
}

static DWORD WINAPI hk_GetState(DWORD slot, XINPUT_STATE *st) {
    DWORD r = o_GetState(slot, st);
    if (r == ERROR_SUCCESS || slot > 3 || !st) return r;
    EnterCriticalSection(&s_cs);
    Pad *p = pad_for(slot);
    if (p) {
        XINPUT_GAMEPAD g; memset(&g, 0, sizeof g);
        static const struct { int b; WORD x; } map[] = {
            { GP_SOUTH, XINPUT_GAMEPAD_A }, { GP_EAST, XINPUT_GAMEPAD_B }, { GP_WEST, XINPUT_GAMEPAD_X }, { GP_NORTH, XINPUT_GAMEPAD_Y },
            { GP_BACK, XINPUT_GAMEPAD_BACK }, { GP_START, XINPUT_GAMEPAD_START }, { GP_LSTICK, XINPUT_GAMEPAD_LEFT_THUMB },
            { GP_RSTICK, XINPUT_GAMEPAD_RIGHT_THUMB }, { GP_LSHOULDER, XINPUT_GAMEPAD_LEFT_SHOULDER },
            { GP_RSHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER }, { GP_DUP, XINPUT_GAMEPAD_DPAD_UP },
            { GP_DDOWN, XINPUT_GAMEPAD_DPAD_DOWN }, { GP_DLEFT, XINPUT_GAMEPAD_DPAD_LEFT }, { GP_DRIGHT, XINPUT_GAMEPAD_DPAD_RIGHT } };
        for (unsigned i = 0; i < sizeof map / sizeof *map; i++) if (sdl.GetGamepadButton(p->gp, map[i].b)) g.wButtons |= map[i].x;
        g.sThumbLX = stick(sdl.GetGamepadAxis(p->gp, AX_LX));
        g.sThumbLY = stick(-1 - (int)sdl.GetGamepadAxis(p->gp, AX_LY));   /* SDL: down = +, XInput: up = + */
        g.sThumbRX = stick(sdl.GetGamepadAxis(p->gp, AX_RX));
        g.sThumbRY = stick(-1 - (int)sdl.GetGamepadAxis(p->gp, AX_RY));
        deadzone(&g.sThumbLX, &g.sThumbLY); deadzone(&g.sThumbRX, &g.sThumbRY);
        int lt = sdl.GetGamepadAxis(p->gp, AX_LT), rt = sdl.GetGamepadAxis(p->gp, AX_RT);
        g.bLeftTrigger = (BYTE)(lt <= 0 ? 0 : lt * 255 / 32767);
        g.bRightTrigger = (BYTE)(rt <= 0 ? 0 : rt * 255 / 32767);
        if (memcmp(&g, &p->last.Gamepad, sizeof g)) { p->last.Gamepad = g; p->last.dwPacketNumber++; }
        *st = p->last;
        /* keep long rumbles alive (XInput vibration persists until changed, SDL rumble has a duration) */
        if ((p->rumL || p->rumR) && GetTickCount() - p->rumTick > 1500) {
            sdl.RumbleGamepad(p->gp, p->rumL, p->rumR, 2500); p->rumTick = GetTickCount();
        }
        r = ERROR_SUCCESS;
    }
    LeaveCriticalSection(&s_cs);
    return r;
}

static DWORD WINAPI hk_SetState(DWORD slot, XINPUT_VIBRATION *v) {
    DWORD r = o_SetState(slot, v);
    if (r == ERROR_SUCCESS || slot > 3 || !v) return r;
    EnterCriticalSection(&s_cs);
    Pad *p = s_state == 1 ? pad_for(slot) : NULL;
    if (p) {
        if (g_cfg.rumble && (v->wLeftMotorSpeed != p->rumL || v->wRightMotorSpeed != p->rumR)) {
            p->rumL = v->wLeftMotorSpeed; p->rumR = v->wRightMotorSpeed; p->rumTick = GetTickCount();
            sdl.RumbleGamepad(p->gp, p->rumL, p->rumR, (p->rumL || p->rumR) ? 2500 : 0);
        }
        r = ERROR_SUCCESS;
    }
    LeaveCriticalSection(&s_cs);
    return r;
}

static DWORD WINAPI hk_GetCaps(DWORD slot, DWORD flags, XINPUT_CAPABILITIES *c) {
    DWORD r = o_GetCaps(slot, flags, c);
    if (r == ERROR_SUCCESS || slot > 3 || !c) return r;
    EnterCriticalSection(&s_cs);
    Pad *p = pad_for(slot);
    if (p) {
        memset(c, 0, sizeof *c);
        c->Type = XINPUT_DEVTYPE_GAMEPAD; c->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
        c->Gamepad.wButtons = 0xF3FF; c->Gamepad.bLeftTrigger = c->Gamepad.bRightTrigger = 0xFF;
        c->Gamepad.sThumbLX = c->Gamepad.sThumbLY = c->Gamepad.sThumbRX = c->Gamepad.sThumbRY = (SHORT)0xFFC0;
        c->Vibration.wLeftMotorSpeed = c->Vibration.wRightMotorSpeed = 0xFF00;
        r = ERROR_SUCCESS;
    }
    LeaveCriticalSection(&s_cs);
    return r;
}

void pad_install(HMODULE exe) {
    InitializeCriticalSection(&s_cs);
    int n = 0;
    n += iat_hook(exe, "XINPUT1_3.dll", NULL, 2, (void *)hk_GetState, (void **)&o_GetState);
    n += iat_hook(exe, "XINPUT1_3.dll", NULL, 3, (void *)hk_SetState, (void **)&o_SetState);
    n += iat_hook(exe, "XINPUT1_3.dll", NULL, 4, (void *)hk_GetCaps, (void **)&o_GetCaps);
    LOGI("Controller hooks: %d/3 XInput imports (by ordinal)", n);
}
