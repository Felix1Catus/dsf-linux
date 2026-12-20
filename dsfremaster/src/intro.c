/* DSFRemaster - skip the startup logo videos.
 * Driver.exe loads FMVs through its own file system and hands binkw32 _BinkOpen@8 an in-memory stream
 * (it starts with the "BIKi" header), so there is no file name to match. Instead we read the header of each
 * configured intro file from Common\fmv\ at start-up and refuse BinkOpen for a stream whose header (file
 * size + frame count) matches; the game then moves straight on. Story cinematics, menu backgrounds and PiPs
 * are never touched.  [General] SkipIntro=1, IntroVideos=<comma-separated file names in Common\fmv\> */
#include "common.h"
#include <string.h>

typedef void *(__stdcall *BinkOpen_t)(const void *nameOrData, unsigned flags);
static BinkOpen_t o_BinkOpen;

typedef struct IntroSig { DWORD size, frames; char name[48]; } IntroSig;
static IntroSig s_sig[8];
static int s_nsig;

static void load_sigs(void) {
    char list[512], tmp[512];
    ini_str("General", "IntroVideos", "ubisoft.bik,DriverSplash.bik,ESRB_warning.bik,FramePrecision.bik", list, sizeof list);
    strcpy(tmp, list);
    for (char *tok = strtok(tmp, ", "); tok && s_nsig < 8; tok = strtok(NULL, ", ")) {
        char p[MAX_PATH]; snprintf(p, sizeof p, "%sCommon\\fmv\\%s", g_gameDir, tok);
        HANDLE f = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) { LOGV("intro %s not found", p); continue; }
        BYTE h[12]; DWORD r = 0;
        if (ReadFile(f, h, 12, &r, NULL) && r == 12 && h[0] == 'B' && h[1] == 'I' && h[2] == 'K') {
            IntroSig *s = &s_sig[s_nsig++];
            memcpy(&s->size, h + 4, 4); memcpy(&s->frames, h + 8, 4);
            snprintf(s->name, sizeof s->name, "%s", tok);
        }
        CloseHandle(f);
    }
}

static const char *match(const void *p) {
    const BYTE *h = (const BYTE *)p;
    if (!mem_readable(h, 12) || h[0] != 'B' || h[1] != 'I' || h[2] != 'K') return NULL;
    DWORD size, frames; memcpy(&size, h + 4, 4); memcpy(&frames, h + 8, 4);
    for (int i = 0; i < s_nsig; i++) if (s_sig[i].size == size && s_sig[i].frames == frames) return s_sig[i].name;
    return NULL;
}

static void *__stdcall hk_BinkOpen(const void *p, unsigned flags) {
    const char *m = g_cfg.skipIntro ? match(p) : NULL;
    if (m) { LOGI("Skip intro: %s", m); return NULL; }
    if (g_cfg.logLevel >= 2) {
        const BYTE *h = (const BYTE *)p; DWORD fr = 0;
        if (mem_readable(h, 12)) memcpy(&fr, h + 8, 4);
        LOGV("BinkOpen flags 0x%x (%lu frames)", flags, fr);
    }
    return o_BinkOpen(p, flags);
}

void intro_install(HMODULE exe) {
    if (!g_cfg.skipIntro) return;
    load_sigs();
    if (!s_nsig) { LOGI("Intro skip: no intro videos found"); return; }
    if (iat_hook(exe, "binkw32.dll", "_BinkOpen@8", 0, (void *)hk_BinkOpen, (void **)&o_BinkOpen))
        LOGI("Intro skip on (%d videos recognised)", s_nsig);
    else
        LOGE("BinkOpen import not found - intro skip unavailable");
}
