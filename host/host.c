/*
 * startrek-unity native host, milestone 1: load STTNG.OVL (DOS/4G LE, flat 32-bit) into a 32-bit Windows
 * process at its fixed addresses, apply fixups, jump to the entry point and log every DOS interrupt or
 * port access the game makes. Nothing here emulates a CPU: the game's code runs natively.
 *
 * Build: host\build.ps1      Run: host\sttng-host.exe game\STTNG\STTNG.OVL
 */
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <math.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "le.h"

#ifndef __i386__
#error "build as 32-bit (x86): the game is 32-bit flat code and runs natively"
#endif

static const uint8_t *g_file;
static size_t g_size;
static LE_IMAGE g_img;
static LE_OBJECT g_obj[8];
static uint32_t g_dbase;       /* base that data_pages is relative to */
static FILE *g_log;
static int g_traps;
static uint8_t g_bda[0x100];   /* stand-in for the BIOS data area at 0x400 (keyboard flags, tick counter ...) */
static uint8_t *g_psp;        /* fake DOS PSP (256 bytes) that ES-relative reads are redirected to */
static uint32_t g_dpmi_next = 0x30000000u;                 /* next DPMI 0501 block address */
static uint32_t g_watch;                                   /* STTNG_HOST_WATCH=<hex addr>: log writes to this dword */
static volatile int g_watch_rearm;
static volatile int g_vif = 1;        /* virtual interrupt flag (CLI/STI are privileged in Windows) */
static volatile LONGLONG g_cli_qpc;    /* when the game last executed CLI (see timer_thread: POPFD can't be observed) */

#define LOG(...) do { fprintf(stderr, __VA_ARGS__); if (g_log) { fprintf(g_log, __VA_ARGS__); fflush(g_log);} } while (0)

/* ---- LE parsing ---- */
int le_open(LE_IMAGE *img, const uint8_t *file, size_t size)
{
    memset(img, 0, sizeof *img);
    img->file = file; img->size = size;
    for (size_t i = 0; i + 0x40 < size; i++) {
        if (file[i] != 'M' || file[i + 1] != 'Z') continue;
        uint32_t lfa = *(const uint32_t *)(file + i + 0x3C);
        if (lfa && i + lfa + 2 < size && file[i + lfa] == 'L' && (file[i + lfa + 1] == 'E' || file[i + lfa + 1] == 'X')) {
            img->mz_off = i; img->le_off = i + lfa; img->h = (const LE_HEADER *)(file + img->le_off);
            return 0;
        }
    }
    return -1;
}

static uint32_t page_file_offset(uint32_t page_idx /* 0-based */)
{
    const LE_HEADER *h = g_img.h;
    const uint8_t *e = g_file + g_img.le_off + h->obj_pagemap + page_idx * 4;
    uint32_t pn = ((uint32_t)e[0] << 16) | ((uint32_t)e[1] << 8) | e[2];   /* 3-byte big-endian page number */
    if (pn != page_idx + 1) LOG("note: page %u has page number %u in the map\n", page_idx + 1, pn);
    return g_dbase + h->data_pages + (pn - 1) * h->page_size;
}

/* Memory layout. The LE asks for object 1 at 0x10000 and object 2 at 0xF0000, but that collides with the VGA window the
 * game draws into (0xA0000, which the game addresses with plain constants), so both objects are moved up by OBJ_SHIFT
 * (all internal references are fixups, branches are relative, so a uniform shift is safe). Below 1 MB we then keep:
 *   0x20000-0x9FFFF  DOS memory pool (DPMI 0100h blocks: real-mode segment = address >> 4)
 *   0xA0000-0xBFFFF  VGA/VBE window, backed by ordinary memory the host copies to the screen */
#define OBJ_SHIFT   0x3FF0000u
#define POOL_BASE   0x20000u
#define POOL_END    0xA0000u
#define VIDEO_BASE  0xA0000u
#define VIDEO_SIZE  0x20000u

static int load_objects(void)
{
    const LE_HEADER *h = g_img.h;
    if (h->nobj > 8) { LOG("too many objects\n"); return -1; }
    for (uint32_t i = 0; i < h->nobj; i++) {
        memcpy(&g_obj[i], g_file + g_img.le_off + h->obj_tbl + i * sizeof(LE_OBJECT), sizeof(LE_OBJECT));
        LE_OBJECT *o = &g_obj[i];
        o->base += OBJ_SHIFT;      /* relocated (the fixups follow): keeps 0x20000-0xBFFFF free for DOS memory and the VGA window */
        /* round the reservation up to the next 64 KB boundary: Windows only hands out such units, and the tail of
         * object 1 becomes the DOS-memory pool (see POOL_BASE) */
        SIZE_T sz = ((o->base + o->vsize + 0xFFFFu) & ~0xFFFFu) - o->base;
        void *p = VirtualAlloc((void *)(uintptr_t)o->base, sz, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (p != (void *)(uintptr_t)o->base) {
            LOG("cannot map object %u at 0x%08x (size 0x%x): error %lu\n", i + 1, o->base, (unsigned)sz, GetLastError());
            return -1;
        }
        for (uint32_t k = 0; k < o->npages; k++) {
            uint32_t idx = o->pagemap_index - 1 + k;
            uint32_t off = page_file_offset(idx);
            uint32_t len = h->page_size;
            if (idx == h->pages - 1) len = h->last_page_bytes;
            if ((size_t)off + len > g_size) { LOG("page %u out of file (off 0x%x)\n", idx + 1, off); return -1; }
            if ((uint64_t)k * h->page_size + len > o->vsize + 0xFFF) break;
            memcpy((uint8_t *)(uintptr_t)o->base + (size_t)k * h->page_size, g_file + off, len);
        }
        LOG("object %u: base 0x%08x size 0x%x, %u pages, flags 0x%x\n", i + 1, o->base, o->vsize, o->npages, o->flags);
    }
    return 0;
}

static int apply_fixups(void)
{
    const LE_HEADER *h = g_img.h;
    const uint8_t *lx = g_file + g_img.le_off;
    const uint32_t *ptab = (const uint32_t *)(lx + h->fixup_page_tbl);
    unsigned n_total = 0, n_skipped = 0, n_sel = 0;
    for (uint32_t pg = 0; pg < h->pages; pg++) {
        /* find the object and in-object offset of this page */
        uint32_t obj = 0, kin = 0;
        for (uint32_t i = 0; i < h->nobj; i++)
            if (pg + 1 >= g_obj[i].pagemap_index && pg + 1 < g_obj[i].pagemap_index + g_obj[i].npages) { obj = i; kin = pg + 1 - g_obj[i].pagemap_index; }
        uint32_t page_addr = g_obj[obj].base + kin * h->page_size;
        const uint8_t *r = lx + h->fixup_rec_tbl + ptab[pg];
        const uint8_t *end = lx + h->fixup_rec_tbl + ptab[pg + 1];
        while (r < end) {
            uint8_t sf = r[0], tf = r[1]; r += 2;
            uint8_t stype = sf & 0x0F;
            int16_t soff = 0; uint8_t cnt = 1; const int16_t *srcs = NULL;
            if (sf & 0x20) { cnt = *r++; } else { soff = *(const int16_t *)r; r += 2; }
            uint32_t tobj = 0, toff = 0;
            if ((tf & 3) != 0) { LOG("fixup with non-internal target (type %u) on page %u: unsupported\n", tf & 3, pg + 1); return -1; }
            tobj = (tf & 0x40) ? *(const uint16_t *)r : *r; r += (tf & 0x40) ? 2 : 1;
            if (stype != 2) { if (tf & 0x10) { toff = *(const uint32_t *)r; r += 4; } else { toff = *(const uint16_t *)r; r += 2; } }
            if (tf & 4) { r += (tf & 0x20) ? 4 : 2; }           /* additive value (ignored: not seen on internal refs) */
            if (sf & 0x20) { srcs = (const int16_t *)r; r += cnt * 2; }
            if (tobj < 1 || tobj > h->nobj) { LOG("fixup refers to object %u\n", tobj); return -1; }
            uint32_t target = g_obj[tobj - 1].base + toff;
            for (uint8_t c = 0; c < cnt; c++) {
                int16_t so = (sf & 0x20) ? srcs[c] : soff;
                uint32_t at = page_addr + (uint32_t)(int32_t)so;
                if (so < 0) n_skipped++;     /* straddles: the record sits on this page but patches the end of the previous one */
                if (stype == 7) { *(uint32_t *)(uintptr_t)at = target; }
                else if (stype == 8) { *(uint32_t *)(uintptr_t)at = target - (at + 4); }
                else if (stype == 5) { *(uint16_t *)(uintptr_t)at = (uint16_t)target; }
                else if (stype == 2) { n_sel++; }
                else if (stype == 6) { *(uint32_t *)(uintptr_t)at = target; n_sel++; }
                else { LOG("fixup source type %u not handled\n", stype); return -1; }
                n_total++;
            }
        }
    }
    LOG("fixups: %u applied, %u straddling skipped, %u selector refs\n", n_total, n_skipped, n_sel);
    return 0;
}

/* ---- trapping DOS interrupts and port I/O ---- */
static int g_sound;            /* on unless STTNG_HOST_NOSOUND: replace the HMI library, else run with Audio=None */
static uint8_t *g_code_snap;   /* copy of object 1 as loaded, for diagnosing overwritten code */
static const char *region_of(uint32_t a, uint32_t *off)
{
    static char buf[32];
    for (uint32_t i = 0; i < g_img.h->nobj; i++)
        if (a >= g_obj[i].base && a < g_obj[i].base + g_obj[i].vsize) { *off = a - g_obj[i].base; snprintf(buf, sizeof buf, "obj%u", i + 1); return buf; }
    *off = a; return "?";
}

static uint32_t g_vec[256];    /* protected-mode interrupt vectors the game installs (offsets in the flat code selector) */

#define SET_AX(c, v) ((c)->Eax = ((c)->Eax & ~0xFFFFu) | ((v) & 0xFFFFu))
#define CF_CLEAR(c)  ((c)->EFlags &= ~1u)
#define CF_SET(c)    ((c)->EFlags |= 1u)

/* ---- DOS file layer: C: = <project>\game, current directory \STTNG ---- */
static char g_root[MAX_PATH];                 /* host path of DOS C:\ */
static char g_cwd[128] = "\\STTNG";           /* DOS current directory on C: */
static HANDLE g_handles[64];
static uint8_t g_dta_default[128], *g_dta = g_dta_default;   /* DOS disk transfer area */

static int host_path(const char *dos, char *out, size_t n)
{
    char tmp[260]; size_t i = 0; int cd = 0;
    if (dos[0] && dos[1] == ':') {
        char dl = dos[0] | 0x20;
        if (dl == 'd') cd = 1; else if (dl != 'c') return -1;        /* C: = game\, D: = extracted CD */
        dos += 2;
    }
    if (dos[0] == '\\' || dos[0] == '/') snprintf(tmp, sizeof tmp, "%s", dos);
    else if (cd) snprintf(tmp, sizeof tmp, "\\%s", dos);
    else snprintf(tmp, sizeof tmp, "%s\\%s", g_cwd, dos);
    for (i = 0; tmp[i]; i++) if (tmp[i] == '/') tmp[i] = '\\';
    {   /* the host reads its own copy of the INI (sound settings differ from the DOSBox setup) */
        size_t L = strlen(tmp);
        if (!cd && L >= 9 && _stricmp(tmp + L - 9, "sttng.ini") == 0) { memcpy(tmp + L - 9, "STTNG-HOST", 10); memcpy(tmp + L + 1, ".INI", 5); }
    }
    if (cd) snprintf(out, n, "%s\\..\\cd\\data%s", g_root, tmp);
    else snprintf(out, n, "%s%s", g_root, tmp);
    return 0;
}
static int new_handle(HANDLE h) { for (int i = 5; i < 64; i++) if (!g_handles[i]) { g_handles[i] = h; return i; } return -1; }
static HANDLE get_handle(unsigned i) { return i < 64 ? g_handles[i] : NULL; }

static int dos21(CONTEXT *c)
{
    unsigned ah = (c->Eax >> 8) & 0xFF;
    switch (ah) {
    case 0x2C: { SYSTEMTIME t; GetLocalTime(&t);
        c->Ecx = (t.wHour << 8) | t.wMinute; c->Edx = (t.wSecond << 8) | (t.wMilliseconds / 10); return 1; }
    case 0x2A: { SYSTEMTIME t; GetLocalTime(&t);
        c->Ecx = t.wYear; c->Edx = (t.wMonth << 8) | t.wDay; SET_AX(c, t.wDayOfWeek); return 1; }
    case 0x25: g_vec[c->Eax & 0xFF] = c->Edx; return 1;                 /* set interrupt vector (DS:EDX) */
    case 0x35: c->Ebx = g_vec[c->Eax & 0xFF]; return 1;                 /* get interrupt vector (ES:EBX) */
    case 0x0E: SET_AX(c, 0x0500 | (c->Eax & 0xFF)); return 1;           /* select drive: 5 drives */
    case 0x19: SET_AX(c, 0x0002); return 1;                             /* current drive = C: */
    case 0x47: { char *p = (char *)(uintptr_t)c->Esi; strcpy(p, g_cwd + 1); CF_CLEAR(c); return 1; }
    case 0x3B: { char hp[260]; const char *d = (const char *)(uintptr_t)c->Edx;
        if (host_path(d, hp, sizeof hp) || GetFileAttributesA(hp) == INVALID_FILE_ATTRIBUTES) { CF_SET(c); SET_AX(c, 3); return 1; }
        if (d[0] == '\\' ) snprintf(g_cwd, sizeof g_cwd, "%s", d); CF_CLEAR(c); return 1; }
    case 0x3C: case 0x5B: { char hp[260]; const char *d = (const char *)(uintptr_t)c->Edx;   /* create / create new */
        if (host_path(d, hp, sizeof hp)) { CF_SET(c); SET_AX(c, 3); return 1; }
        HANDLE h = CreateFileA(hp, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, ah == 0x5B ? CREATE_NEW : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        LOG("  create \"%s\" -> %s\n", d, h == INVALID_HANDLE_VALUE ? "failed" : "ok");
        if (h == INVALID_HANDLE_VALUE) { CF_SET(c); SET_AX(c, GetLastError() == ERROR_FILE_EXISTS ? 80 : 3); return 1; }
        SET_AX(c, new_handle(h)); CF_CLEAR(c); return 1; }
    case 0x3D: { char hp[260]; const char *d = (const char *)(uintptr_t)c->Edx; unsigned mode = c->Eax & 7;
        if (host_path(d, hp, sizeof hp)) { CF_SET(c); SET_AX(c, 3); return 1; }
        if (getenv("STTNG_HOST_NOSAVE") && mode == 0 && strstr(hp, "avegame.")) {   /* test hook: pretend there is no saved game (new game,
                                                 intro movies). Reads only: the C library reopens a file it creates for writing, and
                                                 refusing that left an empty savegame.0 (the game then never rewrites it). */
            LOG("  open \"%s\" -> hidden (STTNG_HOST_NOSAVE)\n", d); CF_SET(c); SET_AX(c, 2); return 1; }
        if (strstr(hp, "HMI") || strstr(hp, "hmi")) {            /* HMI .386 drivers run in their own segments: not loadable here */
            const char *base = strrchr(hp, '\\'); base = base ? base + 1 : hp;
            if (_strnicmp(base, "hmidrv", 6) == 0 || _strnicmp(base, "hmidet", 6) == 0) {
                LOG("  open \"%s\" -> refused (HMI driver can't run in a flat Windows process)\n", d);
                CF_SET(c); SET_AX(c, 2); return 1;
            }
        }
        HANDLE h = CreateFileA(hp, mode == 0 ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        LOG("  open \"%s\" -> %s\n", d, h == INVALID_HANDLE_VALUE ? "not found" : "ok");
        if (h == INVALID_HANDLE_VALUE) { CF_SET(c); SET_AX(c, 2); return 1; }
        int dh = new_handle(h); SET_AX(c, dh); CF_CLEAR(c); return 1; }
    case 0x3E: { HANDLE h = get_handle(c->Ebx & 0xFFFF); if (h) { CloseHandle(h); g_handles[c->Ebx & 0xFFFF] = NULL; } CF_CLEAR(c); return 1; }
    case 0x3F: { HANDLE h = get_handle(c->Ebx & 0xFFFF); DWORD got = 0;
        DWORD wold; int wp = g_watch && c->Edx <= g_watch && g_watch < c->Edx + c->Ecx + 0x1000;   /* a watched page is read-only: ReadFile would fail */
        if (wp) VirtualProtect((void *)(uintptr_t)(g_watch & ~0xFFFu), 0x1000, PAGE_READWRITE, &wold);
        BOOL rok = h && ReadFile(h, (void *)(uintptr_t)c->Edx, c->Ecx, &got, NULL);
        if (wp) VirtualProtect((void *)(uintptr_t)(g_watch & ~0xFFFu), 0x1000, PAGE_READONLY, &wold);
        if (!rok) { CF_SET(c); SET_AX(c, 6); return 1; }
        c->Eax = got; CF_CLEAR(c); return 1; }          /* DOS/4G returns the full 32-bit byte count in EAX */
    case 0x40: { unsigned hnd = c->Ebx & 0xFFFF; DWORD put = 0;
        if (hnd == 1 || hnd == 2) { fwrite((void *)(uintptr_t)c->Edx, 1, c->Ecx, stdout); c->Eax = c->Ecx; CF_CLEAR(c); return 1; }
        HANDLE h = get_handle(hnd);
        if (!h || !WriteFile(h, (void *)(uintptr_t)c->Edx, c->Ecx, &put, NULL)) { CF_SET(c); SET_AX(c, 6); return 1; }
        c->Eax = put; CF_CLEAR(c); return 1; }
    case 0x42: { HANDLE h = get_handle(c->Ebx & 0xFFFF); LONG hi = (LONG)(c->Ecx & 0xFFFF);
        if (!h) { CF_SET(c); SET_AX(c, 6); return 1; }
        DWORD lo = SetFilePointer(h, (LONG)(((c->Ecx & 0xFFFF) << 16) | (c->Edx & 0xFFFF)), NULL, c->Eax & 3); (void)hi;
        {   static int sl = -1; if (sl < 0) sl = getenv("STTNG_HOST_SEEKLOG") != NULL;     /* testing: which archive entries are read */
            if (sl && (c->Eax & 3) == 0) LOG("seek: handle %u to %lu, tick %lu\n", (unsigned)(c->Ebx & 0xFFFF), (unsigned long)lo, (unsigned long)GetTickCount()); }
        c->Edx = lo >> 16; SET_AX(c, lo & 0xFFFF); CF_CLEAR(c); return 1; }
    case 0x1A: g_dta = (uint8_t *)(uintptr_t)c->Edx; return 1;           /* set disk transfer area */
    case 0x2F: c->Ebx = (uint32_t)(uintptr_t)g_dta; return 1;            /* get DTA (ES:EBX) */
    case 0x4E: case 0x4F: {                                              /* find first / next */
        static HANDLE fh = INVALID_HANDLE_VALUE; WIN32_FIND_DATAA fd; BOOL ok;
        if (ah == 0x4E) {
            char hp[260]; const char *dp = (const char *)(uintptr_t)c->Edx;
            if (host_path(dp, hp, sizeof hp)) { LOG("  findfirst \"%s\" -> bad drive\n", dp); CF_SET(c); SET_AX(c, 3); return 1; }
            if (fh != INVALID_HANDLE_VALUE) FindClose(fh);
            fh = FindFirstFileA(hp, &fd); ok = fh != INVALID_HANDLE_VALUE;
            LOG("  findfirst \"%s\" (%s) -> %s\n", dp, hp, ok ? fd.cFileName : "none");
        } else ok = fh != INVALID_HANDLE_VALUE && FindNextFileA(fh, &fd);
        if (!ok) { CF_SET(c); SET_AX(c, ah == 0x4E ? 2 : 18); return 1; }
        FILETIME lt; SYSTEMTIME st; FileTimeToLocalFileTime(&fd.ftLastWriteTime, &lt); FileTimeToSystemTime(&lt, &st);
        g_dta[0x15] = (uint8_t)fd.dwFileAttributes;
        *(uint16_t *)(g_dta + 0x16) = (uint16_t)((st.wHour << 11) | (st.wMinute << 5) | (st.wSecond / 2));
        *(uint16_t *)(g_dta + 0x18) = (uint16_t)(((st.wYear - 1980) << 9) | (st.wMonth << 5) | st.wDay);
        *(uint32_t *)(g_dta + 0x1A) = fd.nFileSizeLow;
        { char nm[16]; snprintf(nm, sizeof nm, "%s", fd.cAlternateFileName[0] ? fd.cAlternateFileName : fd.cFileName);
          if (_stricmp(fd.cFileName, "STTNG-HOST.INI") == 0) strcpy(nm, "STTNG.INI");      /* hide the host-only INI redirect */
          strcpy((char *)g_dta + 0x1E, nm); }
        CF_CLEAR(c); return 1; }
    case 0x43: { char hp[260]; if (host_path((const char *)(uintptr_t)c->Edx, hp, sizeof hp)) { CF_SET(c); SET_AX(c, 3); return 1; }
        DWORD a = GetFileAttributesA(hp); if (a == INVALID_FILE_ATTRIBUTES) { CF_SET(c); SET_AX(c, 2); return 1; }
        c->Ecx = a & 0xFF; CF_CLEAR(c); return 1; }
    case 0x48: { void *p = VirtualAlloc(NULL, (c->Ebx + 0xFFF) & ~0xFFFu, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);   /* DOS allocate (flat: EBX = bytes here is a guess; logged) */
        LOG("  DOS alloc EBX=%lx (unverified semantics)\n", c->Ebx);
        if (!p) { CF_SET(c); SET_AX(c, 8); return 1; } c->Eax = (uint32_t)(uintptr_t)p; CF_CLEAR(c); return 1; }
    case 0x44: if ((c->Eax & 0xFF) == 0) { c->Edx = 0x80D3; CF_CLEAR(c); return 1; } break;   /* ioctl get device info */
    }
    return 0;
}

/* ---- DOS memory pool (the only free low addresses: the gap between the two LE objects) ---- */
static uint32_t g_pool_top = POOL_BASE;
#define FAKE_SEL_BASE 0x1000u            /* invented selector values; segment loads of these are emulated */
static uint32_t g_fake_base[64];         /* base address for fake selector FAKE_SEL_BASE + 8*n */
static int g_nfake;                      /* slots ever used (high-water mark) */
static uint8_t g_fake_used[64];
static int fake_alloc(unsigned cnt)      /* first run of cnt free fake selector slots, marked used; -1 if none */
{
    for (unsigned i = 0; i + cnt <= 64; i++) {
        unsigned k = 0; while (k < cnt && !g_fake_used[i + k]) k++;
        if (k == cnt) { for (k = 0; k < cnt; k++) { g_fake_used[i + k] = 1; g_fake_base[i + k] = 0; } if ((int)(i + cnt) > g_nfake) g_nfake = i + cnt; return (int)i; }
    }
    return -1;
}
static void fake_free(uint32_t sel) { if (sel >= FAKE_SEL_BASE && sel < FAKE_SEL_BASE + 8 * 64) g_fake_used[(sel - FAKE_SEL_BASE) / 8] = 0; }
#define XL_SLOT 0x10000u                 /* each translation of the movie decoder gets a 64 KB slot in one reserved region */
#ifndef XL_SLOTS
#define XL_SLOTS 256                     /* (build with -DXL_SLOTS=12 to exercise slot reuse) */
#endif
static uint8_t *g_xl_region;
#define IN_GAME_CODE(e) (((e) >= g_obj[0].base && (e) < g_obj[0].base + g_obj[0].vsize) || \
    (g_xl_region && (e) >= (uint32_t)(uintptr_t)g_xl_region && (e) < (uint32_t)(uintptr_t)g_xl_region + XL_SLOT * XL_SLOTS))
static uint32_t g_vseg[6];               /* virtual segment base for ES CS SS DS FS GS (0 = flat) */

static uint32_t pool_alloc(uint32_t bytes)
{
    uint32_t a = g_pool_top, n = (bytes + 15) & ~15u;
    if (a + n > POOL_END) return 0;
    g_pool_top += n; memset((void *)(uintptr_t)a, 0, n);
    return a;
}

/* ---- Minimal VBE (INT 10h AX=4Fxx) ---- */
typedef struct { uint16_t mode, w, h, bpp; } VMODE;
static const VMODE g_vmodes[] = { {0x101, 640, 480, 8}, {0x110, 640, 480, 15}, {0x111, 640, 480, 16} };
static int g_cur_mode = 3;

static const VMODE *find_mode(unsigned m) { for (unsigned i = 0; i < sizeof g_vmodes / sizeof *g_vmodes; i++) if (g_vmodes[i].mode == m) return &g_vmodes[i]; return NULL; }

static void vbe_info(uint8_t *b, uint16_t seg, uint16_t off)
{
    memset(b, 0, 512);
    memcpy(b, "VESA", 4); *(uint16_t *)(b + 4) = 0x0200;
    *(uint16_t *)(b + 6) = off + 0x100; *(uint16_t *)(b + 8) = seg;          /* OEM string far ptr */
    memcpy(b + 0x100, "startrek-unity host", 20);
    *(uint32_t *)(b + 0xA) = 1;                                              /* capabilities: 8-bit DAC */
    *(uint16_t *)(b + 0xE) = off + 0x120; *(uint16_t *)(b + 0x10) = seg;     /* mode list far ptr */
    uint16_t *ml = (uint16_t *)(b + 0x120);
    for (unsigned i = 0; i < sizeof g_vmodes / sizeof *g_vmodes; i++) ml[i] = g_vmodes[i].mode;
    ml[sizeof g_vmodes / sizeof *g_vmodes] = 0xFFFF;
    *(uint16_t *)(b + 0x12) = 64;                                            /* 4 MB */
}
static int vbe_modeinfo(uint8_t *b, unsigned mode)
{
    const VMODE *m = find_mode(mode); if (!m) return 0;
    memset(b, 0, 256);
    *(uint16_t *)(b + 0) = 0x1B;  b[2] = 7; *(uint16_t *)(b + 4) = 64; *(uint16_t *)(b + 6) = 64; *(uint16_t *)(b + 8) = 0xA000;
    *(uint16_t *)(b + 0x10) = (uint16_t)(m->w * ((m->bpp + 7) / 8)); *(uint16_t *)(b + 0x12) = m->w; *(uint16_t *)(b + 0x14) = m->h;
    b[0x16] = 8; b[0x17] = 16; b[0x18] = 1; b[0x19] = (uint8_t)m->bpp; b[0x1A] = 1; b[0x1B] = m->bpp == 8 ? 4 : 6; b[0x1D] = 0; b[0x1E] = 1;
    if (m->bpp == 16) { b[0x1F] = 5; b[0x20] = 11; b[0x21] = 6; b[0x22] = 5; b[0x23] = 5; b[0x24] = 0; }
    if (m->bpp == 15) { b[0x1F] = 5; b[0x20] = 10; b[0x21] = 5; b[0x22] = 5; b[0x23] = 5; b[0x24] = 0; }
    return 1;
}

static volatile uint8_t g_kq[128]; static volatile unsigned g_kq_head, g_kq_tail;
static volatile uint32_t g_key_port;                   /* what port 60h reads while the keyboard ISR runs */
static volatile uint32_t g_mx = 2560, g_my = 1920, g_mb;   /* mouse position in the game's units (8 per pixel) and button bits */
static volatile uint32_t g_mpend;                      /* pending callback event mask (1 move, 2/4 left down/up, 8/0x10 right down/up) */
static uint32_t g_mcb, g_mcb_mask;                     /* INT 33h AX=000Ch: user callback and call mask */
static volatile uint32_t g_mcount[2][2], g_mpos[2][2][2];   /* [press|release][button] event counts and positions (AX=5, AX=6) */
static volatile DWORD g_game_click;          /* (defined below) also stamped by a key press: a target picked with the keyboard is the captain's too */
static void key_push(uint8_t sc) { if (!(sc & 0x80)) g_game_click = GetTickCount(); unsigned t = g_kq_tail; if (((t + 1) & 127) != g_kq_head) { g_kq[t] = sc; g_kq_tail = (t + 1) & 127; } }

/* ---- Sound engine: voices mixed on an audio thread, played through waveOut ----
 * Everything the game plays is 16-bit mono PCM at the driver rate it asked for (22050 Hz). Voices with a refill callback are the
 * game's streaming buffers (music): when playback crosses the middle of the buffer or wraps, the game's callback has to run on
 * the game thread, so the audio thread queues the event and deliver_pending() runs it. */
#define SND_VOICES 32
#define SND_RATE   22050
static struct Voice {
    volatile int active; const int16_t *data; uint32_t len;     /* len in bytes */
    volatile uint64_t pos;                                      /* 16.16 fixed-point position in samples */
    int vol; uint32_t cb;                                       /* volume 0..0x7fff; buffer-finished callback (0 = none: one-shot) */
    const int16_t *ndata[2]; uint32_t nlen[2]; int nn;          /* buffers queued behind the current one (ContinueSample) */
    int toggle, starved;
    volatile uint32_t done;                                     /* bytes of earlier buffers played since StartSample (GetPosition) */
    int bits8;                                                  /* 8-bit unsigned PCM (the movies) instead of 16-bit signed */
    int stereo;                                                 /* 16-bit interleaved left/right (sound effects such as doors) */
    uint32_t lastpos;                                           /* last GetPosition answer (kept monotonic) */
    int early;                                                  /* movie stream: refill callback already asked for this buffer */
} g_voice[SND_VOICES];
static volatile uint32_t g_sq[64][2]; static volatile unsigned g_sq_head, g_sq_tail;      /* pending (slot, source) callbacks */
static volatile uint32_t g_sc_a0, g_sc_a1, g_sc_a2;
static uint8_t *g_snd_entry;
static volatile uint32_t g_call_fn, g_call_arg, g_call_pend;    /* test hook: run a game function (obj1 offset) on the game thread */
static uint8_t *g_call_entry;
static volatile LONG g_trace_left;                               /* STTNG_HOST_TRACE: single-step and log CALL targets after the test hook */
static void snd_queue(uint32_t slot, uint32_t src) { unsigned t = g_sq_tail; if (((t + 1) & 63) != g_sq_head) { g_sq[t][0] = slot; g_sq[t][1] = src; g_sq_tail = (t + 1) & 63; } }

/* Mix n stereo frames at 44100 Hz into out (the voices are 22050 Hz mono, so each source sample is used for two frames). */
/* ---- Host options (F10 menu), saved in sttng-host.ini next to the exe ---- */
static struct { int fullscreen, aspect, smooth, volume, mute, intro, combat, turn, wide, chase, ssaa, asave, aslots, cam, tc; } g_opt = { 0, 1, 1, 100, 0, 1, 0, 100, 0, 1, 1, 10, 3, 0, 1 };
/* asave: AUTO-SAVE interval in minutes of play (0 = off); aslots: how many of the game's 9 save slots it rotates through,
 * counted from the last (3: slots 9, 8, 7). See autosave_pick. */
/* wide: WIDESCREEN, a 16:9 picture (854x480) with a wider tactical screen; other screens are shown 4:3 in the middle.
 * Default on when the primary monitor is wider than 4:3. */
/* combat: frame cap for tactical (frames per second, 0 = none), ini only. The host holds each new tactical frame (the game
 * redraws banks 0-3 in turn) back to its time slot. No longer needed for ship turning, which turn_scale ties to elapsed time.
 * turn: TURN SPEED in percent; 100 = ships turn per second what they turned per frame at 20 frames a second. */
static int g_ncount; static uint32_t g_count_at[16]; static uint8_t g_count_op[16]; static int32_t g_count_rel[16]; static volatile unsigned long g_count_n[16];   /* testing */
static int g_worf_patched, g_cam_patched, g_pal_patched;
static const struct { uint32_t at; uint8_t first, tail; int kind; } g_palsite[4] = {   /* the game's palette upload loops (see veh_inner) */
    { 0x23b5f, 0xac, 0xe2, 0 }, { 0x23c1a, 0xac, 0xe2, 0 }, { 0xd3887, 0xac, 0x49, 1 }, { 0x23b20, 0x6e, 0xfe, 2 } };
static int g_nsl; static uint32_t g_sl_at[9];   /* testing: STTNG_HOST_SNDLIST */
static int g_sndwalk_patched;                   /* the sound update's list walk checks its node (stub called at obj1+0x1358b) */
static volatile uint32_t *g_sndwalk_cut;        /* passes the stub ended at a freed node */
static int sndlist_readable(uint32_t a)         /* a list node: game heap (obj2 or the DPMI blocks) */
{
    return (a >= g_obj[1].base && a + 12 <= g_obj[1].base + g_obj[1].vsize) || (a >= 0x30000000u && a + 12 <= g_dpmi_next);
}
static volatile LONG g_zoom_notch; static volatile int g_zoom_init;   /* tactical map: wheel notches (+ closer), default zoom applied */
static volatile int g_layout;                           /* 0: 640x480, 1: 854 wide with the game in the middle, 2: wide tactical */
static volatile int g_worf_on, g_strafe;               /* DELEGATE on; Q (-1) / E (+1) held in tactical with DELEGATE off */
static volatile int g_tactical;
/* Tactical with DELEGATE off: W/A/S/D steer like the arrow keys, Q/E strafe (the host nudges the ship sideways, strafe_step).
 * Returns 1 when the key was handled here. */
static int key_remap(unsigned sc, int up, int ext)
{
    if (up && (sc == 0x10 || sc == 0x12) && g_strafe) { g_strafe = 0; if (!g_tactical || g_worf_on) return 0; }
    if (!g_tactical || g_worf_on || ext) return 0;
    static const struct { uint8_t from, to; } wm[4] = { { 0x11, 0x48 }, { 0x1F, 0x50 }, { 0x1E, 0x4B }, { 0x20, 0x4D } };
    for (int i = 0; i < 4; i++) if (sc == wm[i].from) { key_push(0xE0); key_push((uint8_t)(wm[i].to | (up ? 0x80 : 0))); return 1; }
    if (sc == 0x10 || sc == 0x12) { if (!up) g_strafe = sc == 0x10 ? -1 : 1; return 1; }
    return 0;
}
static volatile int g_tactical;   /* aspect: 0 stretch, 1 keep 4:3, 2 whole multiples */
static char g_ini[MAX_PATH];
static void opt_load(void)
{
    GetModuleFileNameA(NULL, g_ini, sizeof g_ini);           /* <exe name>.ini next to the exe (a test build gets its own) */
    char *dot = strrchr(g_ini, '.'), *sl = strrchr(g_ini, '\\');
    if (dot && (!sl || dot > sl)) *dot = 0;
    strncat(g_ini, ".ini", sizeof g_ini - strlen(g_ini) - 1);
    g_opt.fullscreen = GetPrivateProfileIntA("video", "fullscreen", g_opt.fullscreen, g_ini);
    g_opt.aspect = GetPrivateProfileIntA("video", "aspect", g_opt.aspect, g_ini);
    g_opt.smooth = GetPrivateProfileIntA("video", "smooth", g_opt.smooth, g_ini);
    g_opt.volume = GetPrivateProfileIntA("audio", "volume", g_opt.volume, g_ini);
    g_opt.mute = GetPrivateProfileIntA("audio", "mute", g_opt.mute, g_ini);
    g_opt.intro = GetPrivateProfileIntA("game", "intro_movies", g_opt.intro, g_ini);
    g_opt.combat = GetPrivateProfileIntA("game", "combat_fps_cap", g_opt.combat, g_ini);
    if (g_opt.combat < 0 || g_opt.combat > 120) g_opt.combat = 0;
    g_opt.turn = GetPrivateProfileIntA("game", "turn_speed", g_opt.turn, g_ini);
    if (g_opt.turn < 25 || g_opt.turn > 400) g_opt.turn = 100;
    g_opt.ssaa = GetPrivateProfileIntA("video", "view_supersample", g_opt.ssaa, g_ini) != 0;   /* 3D view drawn at 2x the window */
    g_opt.tc = !getenv("STTNG_HOST_TC") || atoi(getenv("STTNG_HOST_TC"));   /* 3D view drawn by the host in 32-bit colour (tcview.h): always, but for testing */
    g_opt.chase = GetPrivateProfileIntA("game", "worf_tactics", g_opt.chase, g_ini) != 0;   /* Worf's tactics (worf_think) */
    g_opt.cam = GetPrivateProfileIntA("game", "tactical_camera", g_opt.cam, g_ini);   /* 0 auto (the game's cuts), 1 Enterprise, 2 target */
    if (g_opt.cam < 0 || g_opt.cam > 2) g_opt.cam = 0;
    g_opt.asave = GetPrivateProfileIntA("game", "autosave", g_opt.asave, g_ini);
    if (g_opt.asave < 0 || g_opt.asave > 120) g_opt.asave = 10;
    g_opt.aslots = GetPrivateProfileIntA("game", "autosave_slots", g_opt.aslots, g_ini);
    if (g_opt.aslots < 1 || g_opt.aslots > 4) g_opt.aslots = 3;
    if (g_opt.aspect < 0 || g_opt.aspect > 2) g_opt.aspect = 1;
    if (g_opt.volume < 0 || g_opt.volume > 100) g_opt.volume = 100;
    {   int sx = GetSystemMetrics(SM_CXSCREEN), sy = GetSystemMetrics(SM_CYSCREEN);
        g_opt.wide = GetPrivateProfileIntA("video", "widescreen", sy > 0 && sx * 3 > sy * 4 + sy / 8, g_ini) != 0; }
}
static void opt_save(void)
{
    char v[16];
#define OPT_W(sec, key, val) (snprintf(v, sizeof v, "%d", (val)), WritePrivateProfileStringA(sec, key, v, g_ini))
    OPT_W("video", "fullscreen", g_opt.fullscreen); OPT_W("video", "aspect", g_opt.aspect); OPT_W("video", "smooth", g_opt.smooth);
    OPT_W("audio", "volume", g_opt.volume); OPT_W("audio", "mute", g_opt.mute); OPT_W("game", "intro_movies", g_opt.intro);
    OPT_W("game", "combat_fps_cap", g_opt.combat); OPT_W("game", "turn_speed", g_opt.turn); OPT_W("video", "widescreen", g_opt.wide);
    OPT_W("game", "worf_tactics", g_opt.chase); OPT_W("video", "view_supersample", g_opt.ssaa);
    OPT_W("game", "tactical_camera", g_opt.cam); OPT_W("game", "autosave", g_opt.asave); OPT_W("game", "autosave_slots", g_opt.aslots);
#undef OPT_W
}
static volatile int g_paused;                                   /* the options panel is open: no ticks, no sound, no input */
static volatile uint32_t g_mixed_frames;                        /* 44.1 kHz frames mixed so far (ahead of what is audible) */
static HWAVEOUT g_wo;
/* Output frames heard so far, smooth: the performance counter, corrected towards waveOut's position (or, without a device,
 * the mixer's count) by 1/16 of the error every 5 ms; snaps if more than 100 ms off. */
static double snd_heard_frames(void)
{
    static LONG lock; static double base; static LONGLONG bq, lastq; static double fq, last;
    while (InterlockedExchange(&lock, 1)) YieldProcessor();
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    if (!fq) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); fq = (double)f.QuadPart; bq = q.QuadPart; base = g_mixed_frames; }
    double est = base + (q.QuadPart - bq) / fq * 44100.0;
    if (q.QuadPart - lastq > (LONGLONG)(fq / 200)) {
        lastq = q.QuadPart; double truth = -1; MMTIME mt; mt.wType = TIME_SAMPLES;
        if (g_wo) { if (waveOutGetPosition(g_wo, &mt, sizeof mt) == MMSYSERR_NOERROR && mt.wType == TIME_SAMPLES) truth = (double)mt.u.sample; }
        else truth = (double)g_mixed_frames;
        if (truth >= 0) { double err = truth - est; if (err > 4410 || err < -4410) { base = truth; bq = q.QuadPart; est = truth; }
                          else { base += err / 16; est += err / 16; } }
    }
    if (est > g_mixed_frames) est = g_mixed_frames;
    if (est < last) est = last;
    last = est;
    InterlockedExchange(&lock, 0);
    return est;
}
static void snd_mix(int16_t *out, int frames)
{
    g_mixed_frames += frames;
    if (g_paused) { memset(out, 0, (size_t)frames * 4); return; }
    for (int f = 0; f < frames; f++) {
        int acc = 0, accr = 0;                                     /* acc: left (and mono voices), accr: extra right-only part */
        for (int v = 0; v < SND_VOICES; v++) {
            struct Voice *s = &g_voice[v]; if (!s->active) continue;
            uint32_t n = s->bits8 ? s->len : s->len / (s->stereo ? 4 : 2); uint32_t ip = (uint32_t)(s->pos >> 16);
            /* Movie sound comes in 2 KB pieces and the game only queues the next one from the callback: ask ~25 ms before the
             * end, or each piece ends in a gap while the game refills (an audible ~10 Hz crackle). The movie ring is much larger
             * than one piece, so the tail being played is not overwritten. */
            if (s->bits8 && s->cb && !s->early && !s->starved && s->nn == 0 && n - ip < 560) { snd_queue(v, s->toggle); s->toggle ^= 1; s->early = 1; }
            if (s->starved || ip >= n) {                      /* the current buffer is finished */
                if (!s->starved) { if (s->cb && !s->early) { snd_queue(v, s->toggle); s->toggle ^= 1; } s->starved = 1; s->done += s->len; s->early = 0; }
                if (s->nn > 0) { s->data = s->ndata[0]; s->len = s->nlen[0]; s->ndata[0] = s->ndata[1]; s->nlen[0] = s->nlen[1]; s->nn--;
                                 s->pos = 0; s->starved = 0; s->early = 0; n = s->bits8 ? s->len : s->len / (s->stereo ? 4 : 2); ip = 0; }
                else if (s->cb) continue;                    /* streaming voice waiting for its next buffer: silence */
                else { s->active = 0; continue; }
            }
            int32_t a, b; uint32_t fr = (uint32_t)(s->pos & 0xFFFF);
            if (s->bits8) {
                /* 8-bit movie sound: [1 2 1]/4 smoothing stands in for the Sound Blaster's output filter; without it the
                 * alternating 0x7f/0x81 "silence" in the movies is an audible 11 kHz whine */
                const uint8_t *d8 = (const uint8_t *)s->data;
                #define S8(i) ((int32_t)d8[(i) < n ? (i) : n - 1] - 128)
                uint32_t im = ip ? ip - 1 : 0;
                a = (S8(im) + 2 * S8(ip) + S8(ip + 1)) << 6;
                b = (S8(ip) + 2 * S8(ip + 1) + S8(ip + 2)) << 6;
                #undef S8
            }
            else if (s->stereo) {
                const int16_t *d = s->data; uint32_t i1 = ip + 1 < n ? ip + 1 : ip;
                int32_t l = d[2 * ip] + (int32_t)(((int64_t)(d[2 * i1] - d[2 * ip]) * fr) >> 16);
                int32_t r = d[2 * ip + 1] + (int32_t)(((int64_t)(d[2 * i1 + 1] - d[2 * ip + 1]) * fr) >> 16);
                int lv = (int)((int64_t)l * s->vol >> 15), rv = (int)((int64_t)r * s->vol >> 15);
                acc += lv; accr += rv - lv;
                s->pos += 0x10000ull / 2;
                continue;
            }
            else { a = s->data[ip]; b = ip + 1 < n ? s->data[ip + 1] : a; }
            int32_t smp = a + (int32_t)(((int64_t)(b - a) * fr) >> 16);
            acc += (int)((int64_t)smp * s->vol >> 15);
            uint64_t np = s->pos + (0x10000ull / 2);          /* 22050 -> 44100: half a source sample per output frame */
            s->pos = np;
        }
        int l = acc * g_opt.volume / 100, r = (acc + accr) * g_opt.volume / 100;
        if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
        if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
        out[2 * f] = (int16_t)l; out[2 * f + 1] = (int16_t)r;
    }
}
static DWORD WINAPI snd_thread(LPVOID unused)
{
    (void)unused;
    /* Small buffers, refilled as soon as the device returns one (event callback): the mixer stays only ~25 ms ahead of the
     * speaker. The movie player reads its sound from the file in step with the clock it gets from GetPosition, so a mixer far
     * ahead of what is heard runs its 2 KB stream dry (gaps in the sound, movies at ~85% speed). */
    enum { NBUF = 6, FRAMES = 288 };                  /* ~39 ms in flight: enough margin against short stalls, little lag */
    timeBeginPeriod(1);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);   /* a late refill is an audible crackle */
    HANDLE wev = CreateEventA(NULL, FALSE, FALSE, NULL);
    static int16_t bufs[NBUF][FRAMES * 2]; WAVEHDR hdr[NBUF]; HWAVEOUT wo = NULL;
    WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 2, 44100, 44100 * 4, 4, 16, 0 };
    const char *wavpath = getenv("STTNG_HOST_WAV"); FILE *wav = wavpath ? fopen(wavpath, "wb") : NULL; uint32_t wavbytes = 0;
    if (wav) { uint8_t h[44] = { 'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,2,0,0x44,0xAC,0,0,0x10,0xB1,2,0,4,0,16,0,'d','a','t','a' }; fwrite(h, 1, 44, wav); }
    /* STTNG_HOST_MUTE=1: no audio device (tests); the voices still advance in real time and STTNG_HOST_WAV still records */
    MMRESULT mr = getenv("STTNG_HOST_MUTE") ? MMSYSERR_NODRIVER : waveOutOpen(&wo, WAVE_MAPPER, &wf, (DWORD_PTR)wev, 0, CALLBACK_EVENT);
    if (mr != MMSYSERR_NOERROR) { LOG("sound: no audio device (waveOutOpen %u)%s\n", mr, wav ? ", writing the WAV only" : ""); wo = NULL; }
    g_wo = wo;
    memset(hdr, 0, sizeof hdr);
    for (int i = 0; wo && i < NBUF; i++) { hdr[i].lpData = (LPSTR)bufs[i]; hdr[i].dwBufferLength = FRAMES * 4; waveOutPrepareHeader(wo, &hdr[i], sizeof hdr[i]); hdr[i].dwFlags |= WHDR_DONE; }
    LARGE_INTEGER q0, q1, fq; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&q0); double owed = 0;
    for (;;) {
        if (wo) {
            int did = 0, ndone = 0;
            for (int i = 0; i < NBUF; i++) ndone += !!(hdr[i].dwFlags & WHDR_DONE);
            if (ndone == NBUF) { static unsigned nu; if (nu++ < 20 || !(nu & 255)) LOG("sound: device ran dry (%u times)\n", nu); }
            for (int i = 0; i < NBUF; i++) if (hdr[i].dwFlags & WHDR_DONE) { snd_mix(bufs[i], FRAMES); hdr[i].dwFlags &= ~WHDR_DONE;
                if (wav) { fwrite(bufs[i], 4, FRAMES, wav); wavbytes += FRAMES * 4; }
                if (g_opt.mute) memset(bufs[i], 0, sizeof bufs[i]);        /* muted after the WAV copy, so tests can record silently */
                waveOutWrite(wo, &hdr[i], sizeof hdr[i]); did = 1; }
            if (!did) WaitForSingleObject(wev, 3);
        } else {                                          /* no device: still advance the voices in real time so the game's streaming keeps working */
            QueryPerformanceCounter(&q1); owed += (double)(q1.QuadPart - q0.QuadPart) / fq.QuadPart * 44100; q0 = q1;
            enum { SMALL = 64 };                          /* small steps: the movie clock (GetPosition) moves smoothly */
            while (owed >= SMALL) { static int16_t tmp[SMALL * 2]; snd_mix(tmp, SMALL); owed -= SMALL; if (wav) { fwrite(tmp, 4, SMALL, wav); wavbytes += SMALL * 4; } }
            Sleep(1);
        }
        if (wav && (wavbytes & 0xFFFF) < 4096) { long p = ftell(wav); uint32_t a = wavbytes + 36; fseek(wav, 4, SEEK_SET); fwrite(&a, 4, 1, wav); fseek(wav, 40, SEEK_SET); fwrite(&wavbytes, 4, 1, wav); fseek(wav, p, SEEK_SET); fflush(wav); }
    }
}

/* ---- Display: banked VGA window -> Win32 window ----
 * The game draws through one 64 KB window at 0xA0000 and moves it with VBE 4F05h. We keep a full frame buffer; on a bank change
 * the window is saved into its bank and the new bank loaded, so the buffer plus the live window is always the whole picture.
 * A presenter thread converts it (8-bit palette or RGB565) and shows it paced by the compositor, i.e. at the monitor's refresh
 * rate, independent of the game's own 72 Hz tick. */
#define FB_SIZE (1024 * 1024)
static uint8_t g_fb[FB_SIZE];
static volatile unsigned g_bank;
static volatile LONG64 g_bank_time;                    /* QPC time of the last bank switch */
static volatile LONG g_bank_seq;
static SRWLOCK g_bank_lock = SRWLOCK_INIT;             /* a bank switch and the presenter's snapshot never overlap */                       /* odd while a bank switch is copying (the presenter retries its snapshot) */
static uint8_t g_pal[256][3];                          /* 6-bit VGA DAC values */
static unsigned g_pal_idx, g_pal_sub;
static volatile int g_disp_started;
static volatile unsigned g_frames_shown;

/* Combat frame cap: is the switch to bank 0 (a new frame) early for its slot? Then the INT 10h is not done but retried a
 * millisecond later (the game re-executes it), so clock ticks and other interrupts are still delivered while it waits. */
static volatile int g_int_retry;
/* WIDESCREEN tactical view: the game draws its 3D view into this buffer (pitch WBUF_P) at g_wide_w x g_wide_h, the size of the
 * wide layout's view (WV_W x WV_H in 854x480 picture pixels) times the window's scale. */
enum { WBUF_P = 2048, WBUF_H = 1024, WV_X = 319, WV_Y = 23, WV_W = 534, WV_H = 220 };
static uint8_t g_wbuf[WBUF_P * (WBUF_H + 8)], g_wshow[WBUF_P * WBUF_H]; static volatile int g_wide_w, g_wide_h;
static volatile int g_wide_on, g_wide_patched; static volatile unsigned g_wide_frames; static SRWLOCK g_wide_lock = SRWLOCK_INIT;
#include "tcview.h"
static volatile float g_out_k = 1.0f;                  /* window pixels per picture pixel (display thread) */
/* The DAMAGE (0: the Enterprise) and SENSORS (1: the target) pictures of the tactical panel, drawn every frame by the game for
 * both at once (see the hook at obj1+0x72b74): palette indices of the panel area x DOLL_X.., y DOLL_Y.. */
enum { DOLL_X = 124, DOLL_Y = 312, DOLL_W = 244, DOLL_H = 110 };
static uint8_t g_doll[2][DOLL_W * DOLL_H], g_scr[640 * 480], g_shcol[2][33]; static volatile int g_doll_ok[2], g_shcol_ok[2]; static SRWLOCK g_doll_lock = SRWLOCK_INIT;
/* The pictures are drawn by the tab's page (obj1+0x21144) when DAMAGE or SENSORS opens, so they are copied from the screen while
 * a tab shows them, kept per ship class (ship+0x1c); their shield sections use palette entries 245-255, which the panel sets
 * from the ship's shields every frame: those colours (g_shcol, 11 x RGB) come from the extra panel calls, for each ship. */
static struct { int cls; uint8_t pix[DOLL_W * DOLL_H], pal[256][3]; } g_pics[8]; static int g_npics;   /* (a tab loads its own colours) */
static uint8_t g_dpal[2][256][3];                       /* the palette each shown picture was drawn with */
static volatile int g_hw_n, g_hw_reset; static volatile uint32_t g_hw_addr[4], g_hw_hits[4];   /* testing: hardware write breakpoints */
static void watch_angles(void)          /* "ms:A:": move the breakpoints to the angles (+0xc..+0x14) of the busiest matrix's object */
{
    int b = 0; for (int i = 1; i < g_hw_n; i++) if (g_hw_hits[i] > g_hw_hits[b]) b = i;
    uint32_t m = g_hw_addr[b];
    LOG("watching angles of the object at %08x (matrix %08x, %u hits): %08x %08x %08x = %08x %08x %08x\n", m - 0x1c, m, g_hw_hits[b],
        m - 0x10, m - 0xc, m - 8, *(uint32_t *)(uintptr_t)(m - 0x10), *(uint32_t *)(uintptr_t)(m - 0xc), *(uint32_t *)(uintptr_t)(m - 8));
    g_hw_addr[0] = m - 0x10; g_hw_addr[1] = m - 0xc; g_hw_addr[2] = m - 8; g_hw_hits[0] = g_hw_hits[1] = g_hw_hits[2] = 0; g_hw_n = 3; g_hw_reset = 1;
}
/* Testing: find 3D objects' orientation matrices (9 floats, orthonormal, its transpose 0x30 bytes later) in the DPMI blocks,
 * log them, and put hardware write breakpoints on the first element of up to four that are not axis-aligned. */
static void find_matrices(void)
{
    int n = 0;
    for (uint32_t a = 0x30000000u; a + 0x60 < g_dpmi_next; a += 4) {
        if ((a & 0xFFF) == 0) { MEMORY_BASIC_INFORMATION mi; VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi);
            if (mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) { a += 0xFFC; continue; } }
        if ((a & 0xFFF) > 0xFA0) { MEMORY_BASIC_INFORMATION mi; VirtualQuery((void *)(uintptr_t)((a + 0x1000) & ~0xFFFu), &mi, sizeof mi);
            if (mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) continue; }   /* the read would cross into it */
        const float *m = (const float *)(uintptr_t)a, *t = m + 12;
        int ok = 1, skew = 0;
        for (int i = 0; i < 9 && ok; i++) { float v = m[i]; if (!(v >= -1.001f && v <= 1.001f)) ok = 0; else if (i % 4 && (v > 0.05f || v < -0.05f)) skew = 1; }
        if (!ok || !skew) continue;
        for (int r = 0; r < 3 && ok; r++) { float l = m[r*3]*m[r*3] + m[r*3+1]*m[r*3+1] + m[r*3+2]*m[r*3+2]; if (l < 0.99f || l > 1.01f) ok = 0; }
        for (int i = 0; i < 3 && ok; i++) for (int j = 0; j < 3 && ok; j++) if (t[i*3+j] != m[j*3+i]) ok = 0;
        if (!ok) continue;
        const float *p = (const float *)(uintptr_t)(a - 0x1c);
        LOG("matrix at %08x  pos %.1f %.1f %.1f  row0 %.3f %.3f %.3f\n", a, p[0], p[1], p[2], m[0], m[1], m[2]);
        if (n < 4) g_hw_addr[n++] = a;
        a += 0x5c;
    }
    g_hw_n = n;
}
static int combat_frame_early(unsigned nb)
{
    if (!(g_tactical && g_opt.combat && nb == 0 && g_bank != 0 && !g_paused)) return 0;
    static LONGLONG next; LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
    LONGLONG per = f.QuadPart / g_opt.combat;
    if (next - q.QuadPart > f.QuadPart / 4 || q.QuadPart - next > per) next = q.QuadPart;   /* first frame, or fell behind */
    if (q.QuadPart < next) return 1;
    next += per;
    return 0;
}
static void disp_bank(unsigned nb)
{
    if (nb > 15) nb = 15;
    InterlockedIncrement(&g_bank_seq);
    AcquireSRWLockExclusive(&g_bank_lock);
    { static int flog = -1; if (flog < 0) flog = getenv("STTNG_HOST_FRAMELOG") != NULL;
      if (flog == 1 && g_tactical && nb != g_bank) { static int n; if (n++ < 400) LOG("  bank %u tick %u\n", nb, *(volatile uint32_t *)(uintptr_t)0x04149554u); }
      if (flog && nb == 0 && g_bank != 0) LOG("  frame tick %u\n", *(volatile uint32_t *)(uintptr_t)0x04149554u); }   /* game tick counter (obj2+0x69554) */
    { static int thr = -1; static DWORD t0; if (thr < 0) { const char *e = getenv("STTNG_HOST_THROTTLE"); thr = e ? atoi(e) : 0; t0 = GetTickCount(); }
      if (thr && nb == 0 && g_bank != 0 && GetTickCount() - t0 > 32000) Sleep(thr); }   /* testing: slow the game's drawing after 32 s */
    if (nb != g_bank) {                                  /* re-selecting the mapped bank (the pointer code does it all the time) is a no-op */
        memcpy(g_fb + g_bank * 0x10000, (void *)(uintptr_t)VIDEO_BASE, 0x10000);
        memcpy((void *)(uintptr_t)VIDEO_BASE, g_fb + nb * 0x10000, 0x10000);
        g_bank = nb;
    }
    ReleaseSRWLockExclusive(&g_bank_lock);
    { LARGE_INTEGER q; QueryPerformanceCounter(&q); g_bank_time = q.QuadPart; }
    InterlockedIncrement(&g_bank_seq);
}
static void disp_pal_write(unsigned port, uint32_t v)
{
    if (port == 0x3C8) { g_pal_idx = v & 0xFF; g_pal_sub = 0; return; }
    g_pal[g_pal_idx & 0xFF][g_pal_sub] = v & 0x3F;
    if (++g_pal_sub == 3) { g_pal_sub = 0; g_pal_idx++; }
}
/* Mouse state change in screen pixels (0..639, 0..479) and button bits (1 left, 2 right). */
static volatile DWORD g_game_click;          /* when the left button last went down for the game (not the host's parts) */
static void input_mouse(int px, int py, uint32_t buttons)
{
    { static uint32_t lb; if ((buttons & 1) && !(lb & 1)) g_game_click = GetTickCount(); lb = buttons; }
    if (px < 0) px = 0;
    if (px > 639) px = 639;
    if (py < 0) py = 0;
    if (py > 479) py = 479;
    uint32_t ev = 0, nx = px * 8, ny = py * 8;
    if (nx != g_mx || ny != g_my) ev |= 1;
    g_mx = nx; g_my = ny;
    uint32_t ch = buttons ^ g_mb;
    for (int bt = 0; bt < 2; bt++) if (ch & (1u << bt)) {      /* INT 33h AX=5/6 bookkeeping: counts and position at the event */
        int down = (buttons >> bt) & 1; g_mcount[down ? 0 : 1][bt]++; g_mpos[down ? 0 : 1][bt][0] = nx; g_mpos[down ? 0 : 1][bt][1] = ny; }
    if (ch & 1) ev |= (buttons & 1) ? 2 : 4;
    if (ch & 2) ev |= (buttons & 2) ? 8 : 0x10;
    g_mb = buttons; g_mpend |= ev;
}
static void menu_open(int on); static int menu_pointer(int px, int py, uint32_t buttons);
static int camera_click(int x, int y, uint32_t buttons);
static int tactic_click(int x, int y, uint32_t buttons);   /* the TACTICS button (wide tactical layout) */
/* STTNG_HOST_SCRIPT="ms:k:scancode:1|0;ms:m:x:y:buttons;..." drives input without any window messages (headless testing). */
enum { MAP_GAME, MAP_VIEW, MAP_HOST, MAP_BTN };         /* WIDESCREEN layout (below): who draws the pointer at a picture position
                                                           (MAP_BTN: the game gets the pointer, the host draws it) */
static int wide_map(int x, int y, int *gx, int *gy); static volatile int g_cv_x, g_cv_y;
static volatile int g_pause_shown, g_pause_hover;
static volatile int g_fire_shots;             /* testing (STTNG_HOST_SHOTFIRE): frames still to save after Worf fires */
static volatile LONG g_as_now;              /* testing (script "ms:V:"): auto-save at the next chance, whatever the interval */
static uint32_t g_tl_ent; static int sread(uint32_t a, void *dst, uint32_t n); static uint32_t sread32(uint32_t a); static uint32_t targets_current(void);
static void input_script(void)
{
    static const char *sp; static DWORD t0; static int init;
    if (!init) { init = 1; sp = getenv("STTNG_HOST_SCRIPT"); t0 = GetTickCount(); }
    static DWORD wig_until;                                         /* "ms:w:duration": circle the mouse on every presenter frame */
    if (wig_until && GetTickCount() < wig_until) { double a = GetTickCount() / 150.0; input_mouse((int)(320 + 250 * cos(a)), (int)(220 + 180 * sin(a)), 0); }
    while (sp && *sp) {
        unsigned ms = 0; char kind = 0; int a = 0, b = 0, c2 = 0, n = 0;
        if (sscanf(sp, "%u:%c:%n", &ms, &kind, &n) < 2) { sp = NULL; break; }
        if (GetTickCount() - t0 < ms) break;
        if (kind == 'T' || kind == 'U') {           /* "ms:T:": wait for the tactical screen, then count later times from here; */
            if (!g_tactical) {                      /* "ms:U:" also clicks the bridge's tactical console every 4 s meanwhile */
                static DWORD lastc; static int down; DWORD now = GetTickCount();
                if (kind == 'U' && !down && now - lastc > 4000) { lastc = now; down = 1; input_mouse(369, 173, 1); }
                else if (kind == 'U' && down && now - lastc > 300) { down = 0; input_mouse(369, 173, 0); }
                break;
            }
            t0 = GetTickCount() - ms;
        }
        if (kind == 'P') {                          /* "ms:P:": wait for the game's pause panel (pressing Esc every 5 s), then
                                                       count later times from here */
            if (!g_pause_shown) {
                static DWORD lastk; static int down; DWORD now = GetTickCount();
                if (!lastk) lastk = now;
                if (!down && now - lastk > 5000) { lastk = now; down = 1; key_push(0x01); }
                else if (down && now - lastk > 200) { down = 0; key_push(0x81); }
                break;
            }
            t0 = GetTickCount() - ms; LOG("script: pause panel up\n");
        }
        sp += n;
        if (kind == 'k') { sscanf(sp, "%x:%d%n", &a, &b, &n); if (!key_remap(a & 0xFF, !b, a > 0xFF)) { if (a > 0xFF) key_push(0xE0); key_push((uint8_t)((a & 0xFF) | (b ? 0 : 0x80))); } }
        else if (kind == 'w') { sscanf(sp, "%d%n", &a, &n); wig_until = GetTickCount() + a; }
        else if (kind == 'c') { unsigned fn = 0, arg = 0; sscanf(sp, "%x:%x%n", &fn, &arg, &n); g_call_fn = g_obj[0].base + fn; g_call_arg = g_obj[1].base + arg; g_call_pend = 1; }
        else if (kind == 'o') { menu_open(!g_paused); n = 0; }
        else if (kind == 'V') { g_as_now = 1; n = 0; }   /* "ms:V:": auto-save at the next chance (testing) */
        else if (kind == 'd') {                     /* "ms:d:": dump obj2 and the DPMI blocks (0x30000000 up) to STTNG_HOST_DUMPDIR */
            n = 0; const char *dd = getenv("STTNG_HOST_DUMPDIR"); char fn[MAX_PATH];
            snprintf(fn, sizeof fn, "%s\\mem_%u.bin", dd ? dd : ".", ms);
            FILE *f = fopen(fn, "wb");
            if (f) {
                static uint8_t zero[0x1000];
                fwrite((void *)(uintptr_t)g_obj[1].base, 1, g_obj[1].vsize, f);
                for (uint32_t a = 0x30000000u; a < g_dpmi_next; a += 0x1000) {
                    MEMORY_BASIC_INFORMATION mi; VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi);
                    fwrite(mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ? (void *)(uintptr_t)a : zero, 1, 0x1000, f);
                }
                fclose(f);
                LOG("dumped %s: obj2 %u bytes, then 0x30000000-0x%08x\n", fn, g_obj[1].vsize, g_dpmi_next);
            }
        }
        else if (kind == 'T' || kind == 'U' || kind == 'P') n = 0;
        else if (kind == 'R') {                     /* "ms:R:": click the first red marker in the tactical grid (testing target selection) */
            n = 0; int fx = -1, fy = -1;
            for (int y = 22; y < 268 && fx < 0; y++) for (int x = 2; x < 298; x++) {
                uint8_t ci = g_fb[y * 640 + x]; if (y * 640 + x >= (int)g_bank * 0x10000 && y * 640 + x < (int)g_bank * 0x10000 + 0x10000) ci = ((uint8_t *)(uintptr_t)VIDEO_BASE)[(y * 640 + x) & 0xFFFF];
                if (g_pal[ci][0] > 40 && g_pal[ci][1] < 24 && g_pal[ci][2] < 24) { fx = x; fy = y; break; }
            }
            LOG("red marker in the grid: %d,%d\n", fx, fy);
            if (fx >= 0) { input_mouse(fx, fy, 0); Sleep(50); input_mouse(fx, fy, 1); Sleep(250); input_mouse(fx, fy, 0); }
        }
        else if (kind == 'X') {                     /* "ms:X:": list ship objects (text at +0x14), retarget the Enterprise (+0x548) */
            n = 0; uint32_t ent = 0, ships[32]; int ns = 0;
            uint32_t rend = 0;                      /* end of the committed region a is in */
            for (uint32_t a = 0x30000000u; a + 0x600 < g_dpmi_next && ns < 32; a += 4) {
                if (a + 0x18 > rend) { MEMORY_BASIC_INFORMATION mi; VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi);
                    rend = (uint32_t)(uintptr_t)mi.BaseAddress + (uint32_t)mi.RegionSize;
                    if (mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) { a = rend - 4; continue; }
                    if (a + 0x18 > rend) continue; }
                uint32_t t = *(uint32_t *)(uintptr_t)(a + 0x14);
                if (t < 0x30000000u || t >= g_dpmi_next - 64) continue;
                MEMORY_BASIC_INFORMATION mt; VirtualQuery((void *)(uintptr_t)t, &mt, sizeof mt); if (mt.State != MEM_COMMIT) continue;
                MEMORY_BASIC_INFORMATION mo; VirtualQuery((void *)(uintptr_t)(a + 0x548), &mo, sizeof mo); if (mo.State != MEM_COMMIT) continue;
                const char *s = (const char *)(uintptr_t)t;
                if (strncmp(s, "USS Enterprise NCC-1701-D\\n", 27) && !strstr(s, " class ship") && strncmp(s, "Garidian Shuttle", 16)) continue;
                uint32_t tg = *(uint32_t *)(uintptr_t)(a + 0x548);
                LOG("ship %08x  target %08x  \"%.40s\"\n", a, tg, s);
                if (!strncmp(s, "USS Enterprise", 14)) ent = a; else ships[ns++] = a;
            }
            if (ent) {
                uint32_t cur = *(uint32_t *)(uintptr_t)(ent + 0x548);
                for (int i = 0; i < ns; i++) if (ships[i] != cur) { *(uint32_t *)(uintptr_t)(ent + 0x548) = ships[i]; LOG("Enterprise target %08x -> %08x\n", cur, ships[i]); break; }
            }
        }
        else if (kind == 'W') {                     /* "ms:W:x:y:b": pointer at x,y of the picture (854 wide with WIDESCREEN), as from the window */
            sscanf(sp, "%d:%d:%d%n", &a, &b, &c2, &n); int gx, gy, reg = wide_map(a, b, &gx, &gy); g_cv_x = a; g_cv_y = b;
            LOG("picture %d,%d -> game %d,%d (%s)\n", a, b, gx, gy, reg == MAP_GAME ? "game" : reg == MAP_VIEW ? "view" : "host");
            if (tactic_click(a, b, c2) || camera_click(a, b, c2)) c2 = 0, reg = MAP_HOST;          /* the TACTICS button took it */
            if (reg == MAP_HOST) c2 = 0;
            if (!menu_pointer(gx, gy, c2)) input_mouse(gx, gy, c2);
        }
        else if (kind == 'S') {                     /* "ms:S:secs": log the Enterprise and its target once a second (testing) */
            sscanf(sp, "%d%n", &a, &n);
            for (int t = 0; t < a; t++) {
                uint32_t sh[2] = { g_tl_ent, targets_current() }; float P[2][3];
                LOG("combat %ds:", t);
                for (int w = 0; w < 2; w++) {
                    uint32_t s = sh[w], so = s ? sread32(s + 0x564) : 0, arr = so ? sread32(so + 0x20) : 0; int cnt = so ? (int)sread32(so + 0x24) : 0;
                    int shl = 0, phs = 0, trp = 0; static uint8_t rec[40 * 0x9c]; if (cnt > 40) cnt = 40;
                    if (arr && cnt > 0 && sread(arr, rec, cnt * 0x9c))
                        for (int i = 0; i < cnt; i++) { const uint8_t *r = rec + i * 0x9c; char lw[33]; for (int k = 0; k < 32; k++) lw[k] = (char)tolower(r[k]); lw[32] = 0;
                            int cu = *(const int32_t *)(r + 0x30);
                            if (strstr(lw, "shield")) shl += cu; else if (strstr(lw, "phaser")) phs += cu; else if (strstr(lw, "torpedo")) trp += cu; }
                    float pos[3] = {0}; if (s) sread(s + 0x12c, pos, sizeof pos); memcpy(P[w], pos, sizeof pos);
                    LOG(" %s shields %d phasers %d torps %d pos %.0f %.0f %.0f;", w ? "target" : "ent", shl, phs, trp, pos[0], pos[1], pos[2]);
                    if (!w && s) { float dst[3] = {0}, spd = 0; uint8_t f = 0; int32_t tn[3] = {0}; sread(s + 0x1b8, dst, sizeof dst); sread(s + 0x190, &spd, 4); sread(s + 0x1c4, &f, 1); sread(s + 0x18, tn, sizeof tn);
                        LOG(" goto %.0f %.0f %.0f on %d speed %.0f turn %d %d %d;", dst[0], dst[1], dst[2], f, spd, tn[0], tn[1], tn[2]);
                        uint32_t o2 = g_obj[1].base, tg = sread32(s + 0x548);
                        LOG(" ai: type %d t7d0 %d tick %d st76430 %x tgt+24 %d 7bc %d 7b4 %d;", (int)(sread32(s + 0x15) >> 24), (int)sread32(s + 0x7d0), *(int32_t *)(uintptr_t)(o2 + 0x69554),
                            *(uint32_t *)(uintptr_t)(o2 + 0x76430), tg ? (int)sread32(tg + 0x24) : -1, (int)sread32(s + 0x7bc), (int)sread32(s + 0x7b4)); }
                }
                { float dx = P[1][0] - P[0][0], dy = P[1][1] - P[0][1], dz = P[1][2] - P[0][2]; LOG(" dist %.0f\n", sqrtf(dx * dx + dy * dy + dz * dz)); }
                Sleep(1000);
            }
        }
        else if (kind == 'Z') { sscanf(sp, "%d%n", &a, &n); InterlockedExchangeAdd(&g_zoom_notch, a); }   /* "ms:Z:n": n wheel notches on the map */
        else if (kind == 'H') {                     /* "ms:H:hexaddr": hardware write breakpoint 0 on that address (testing) */
            unsigned ad = 0; sscanf(sp, "%x%n", &ad, &n); g_hw_addr[0] = ad; g_hw_hits[0] = 0; g_hw_n = 1; g_hw_reset = 1;
            LOG("watching writes to %08x\n", ad);
        }
        else if (kind == 'M') { n = 0; find_matrices(); }
        else if (kind == 'A') { n = 0; watch_angles(); }
        else { sscanf(sp, "%d:%d:%d%n", &a, &b, &c2, &n); if (!menu_pointer(a, b, c2)) input_mouse(a, b, c2); }
        sp += n; if (*sp == ';') sp++;
        LOG("script input: %c at %ums\n", kind, ms);
    }
}
/* The picture the window shows: 640x480, or 854x480 with WIDESCREEN. */
enum { CV_WIDE = 854, CV_PILLAR = (854 - 640) / 2 };
static int canvas_w(void) { return g_opt.wide ? CV_WIDE : 640; }
/* Where the picture goes in the client area, for the chosen aspect mode. */
static RECT disp_dest(HWND h)
{
    RECT cr; GetClientRect(h, &cr); int cw = cr.right, ch = cr.bottom, w = cw, hh = ch, W = canvas_w();
    if (g_opt.aspect == 1) { if (cw * 480 > ch * W) w = ch * W / 480; else hh = cw * 480 / W; }
    else if (g_opt.aspect == 2) { int k = cw / W < ch / 480 ? cw / W : ch / 480; if (k < 1) k = 1; w = W * k; hh = 480 * k;
        if (w > cw || hh > ch) { if (cw * 480 > ch * W) { w = ch * W / 480; hh = ch; } else { w = cw; hh = cw * 480 / W; } } }
    RECT r = { (cw - w) / 2, (ch - hh) / 2, (cw - w) / 2 + w, (ch - hh) / 2 + hh }; return r;
}
static volatile LONG g_disp_dirty = 1;                  /* client area must be cleared (borders) before the next frame */
static void disp_apply_fullscreen(HWND h)
{
    static WINDOWPLACEMENT wp = { sizeof wp }; static int is_fs;
    if (g_opt.fullscreen && !is_fs) {
        MONITORINFO mi = { sizeof mi }; GetWindowPlacement(h, &wp);
        if (GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetWindowLongA(h, GWL_STYLE, (GetWindowLongA(h, GWL_STYLE) & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
            SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            is_fs = 1;
        }
    } else if (!g_opt.fullscreen && is_fs) {
        SetWindowLongA(h, GWL_STYLE, (GetWindowLongA(h, GWL_STYLE) & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(h, &wp);
        SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        is_fs = 0;
    }
    g_disp_dirty = 1;
}
static void disp_window_scale(HWND h, int k)
{
    if (g_opt.fullscreen) { g_opt.fullscreen = 0; disp_apply_fullscreen(h); }
    ShowWindow(h, SW_RESTORE);
    RECT r = { 0, 0, canvas_w() * k, 480 * k }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    SetWindowPos(h, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
    g_disp_dirty = 1;
}
/* ---- Options panel (OPTIONS on the game's Esc panel), drawn into the game picture in the style of the game's own pause panel: grey frame, black screen
 * with a blue LCARS border and blue rounded items, grey buttons with pale yellow labels below. 640x480 coordinates. ---- */
enum { OB_FULL = 1, OB_SCALE, OB_SMOOTH, OB_WIN, OB_VOL, OB_MUTE, OB_INTRO, OB_COMBAT, OB_QUIT, OB_RESUME, OB_WIDE, OB_ASAVE };
static struct { RECT r; int id; } g_ob[16]; static int g_nob;
static int g_menu_hover;
static uint32_t g_ovl[640 * 480];                      /* the panel, 0xFF00FF where the game shows through */
static volatile int g_ovl_dirty = 1;
static HWND g_menu_hwnd;
static const char *menu_scale_name(void) { return g_opt.aspect == 1 ? "4:3" : g_opt.aspect == 2 ? "SHARP" : "STRETCH"; }
static void menu_round(HDC dc, int x0, int y0, int x1, int y1, int rad, COLORREF fill, COLORREF edge)
{
    HBRUSH b = CreateSolidBrush(fill); HPEN p = CreatePen(PS_SOLID, 1, edge);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    RoundRect(dc, x0, y0, x1, y1, rad, rad);
    SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(b); DeleteObject(p);
}
static HFONT menu_font(int h, int weight, int italic)
{
    static const char *faces[] = { "Bahnschrift SemiBold Condensed", "Bahnschrift Condensed", "Arial Narrow", "Arial" };
    for (int i = 0; i < 4; i++) {
        HFONT f = CreateFontA(-h, 0, 0, 0, weight, italic, 0, 0, ANSI_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, faces[i]);
        if (f) { HDC t = CreateCompatibleDC(NULL); HGDIOBJ o = SelectObject(t, f); char nm[64] = ""; GetTextFaceA(t, sizeof nm, nm);
                 SelectObject(t, o); DeleteDC(t); if (!_stricmp(nm, faces[i]) || i == 3) return f; DeleteObject(f); }
    }
    return (HFONT)GetStockObject(DEFAULT_GUI_FONT);
}
static void menu_text(HDC dc, HFONT f, const char *t, RECT r, COLORREF c, UINT fmt)
{
    HGDIOBJ o = SelectObject(dc, f); SetTextColor(dc, c); SetBkMode(dc, TRANSPARENT);
    DrawTextA(dc, t, -1, &r, fmt | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX); SelectObject(dc, o);
}
static void menu_add(int id, int x0, int y0, int x1, int y1) { if (g_nob < 16) { g_ob[g_nob].r = (RECT){ x0, y0, x1, y1 }; g_ob[g_nob].id = id; g_nob++; } }
/* A blue LCARS item like the game's LOAD/SAVE: end caps and bars around a blue label. */
static void menu_lcars(HDC dc, HFONT f, int id, int x0, int y0, int x1, const char *label, int lit, int hover)
{
    COLORREF blue = hover ? RGB(150, 210, 255) : lit ? RGB(40, 140, 240) : RGB(18, 70, 130); int y1 = y0 + 24;
    HBRUSH b = CreateSolidBrush(blue);
    menu_round(dc, x0, y0, x0 + 20, y1, 22, blue, blue); { RECT q = { x0 + 10, y0, x0 + 16, y1 }; FillRect(dc, &q, b); }   /* rounded end cap */
    { RECT q = { x0 + 19, y0, x0 + 31, y1 }; FillRect(dc, &q, b); }                                                         /* bar */
    menu_round(dc, x1 - 20, y0, x1, y1, 22, blue, blue); { RECT q = { x1 - 16, y0, x1 - 10, y1 }; FillRect(dc, &q, b); }
    { RECT q = { x1 - 31, y0, x1 - 19, y1 }; FillRect(dc, &q, b); }
    DeleteObject(b);
    RECT t = { x0 + 33, y0 - 3, x1 - 33, y1 + 3 }; menu_text(dc, f, label, t, blue, DT_CENTER);
    menu_add(id, x0, y0, x1, y1);
}
/* A grey bevelled button like SOUND LEVELS / TEXT OFF: lit (olive, pale yellow text) when the setting is on. */
static void menu_button(HDC dc, HFONT f, int id, int x0, int y0, int x1, int y1, const char *label, int lit, int hover)
{
    menu_round(dc, x0, y0, x1, y1, 12, RGB(36, 36, 36), RGB(20, 20, 20));
    menu_round(dc, x0 + 1, y0 + 1, x1 - 1, y1 - 1, 12, RGB(36, 36, 36), RGB(96, 96, 96));
    COLORREF in = lit ? RGB(104, 100, 72) : RGB(52, 52, 52); if (hover) in = lit ? RGB(128, 124, 90) : RGB(70, 70, 70);
    menu_round(dc, x0 + 6, y0 + 5, x1 - 6, y1 - 5, 6, in, RGB(24, 24, 24));
    RECT t = { x0 + 6, y0 + 4, x1 - 6, y1 - 4 }; menu_text(dc, f, label, t, lit ? RGB(240, 230, 160) : RGB(150, 150, 135), DT_CENTER);
    menu_add(id, x0, y0, x1, y1);
}
static void menu_dots(HDC dc, int x0, int y, int n, int lit)
{
    for (int i = 0; i < n; i++) { int cx = x0 + i * 13; COLORREF c = i == lit ? RGB(140, 210, 255) : RGB(30, 110, 200), e = RGB(10, 30, 60);
        menu_round(dc, cx - (i == lit ? 5 : 3), y - (i == lit ? 5 : 3), cx + (i == lit ? 5 : 3), y + (i == lit ? 5 : 3), 10, c, e); }
}
static void menu_render(void)
{
    static HDC dc; static HBITMAP bm; static uint32_t *bits; static HFONT fbig, fitem, fbtn, ftitle;
    if (!dc) {
        BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = 640; bi.bmiHeader.biHeight = -480;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        dc = CreateCompatibleDC(NULL); bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0); SelectObject(dc, bm);
        fbig = menu_font(34, FW_BOLD, 1); fitem = menu_font(21, FW_SEMIBOLD, 0); fbtn = menu_font(20, FW_SEMIBOLD, 0); ftitle = menu_font(19, FW_NORMAL, 0);
    }
    g_nob = 0;
    { RECT all = { 0, 0, 640, 480 }; HBRUSH k = CreateSolidBrush(RGB(255, 0, 255)); FillRect(dc, &all, k); DeleteObject(k); }
    int X0 = 105, Y0 = 28, X1 = 535, Y1 = 452;                       /* the panel */
    menu_round(dc, X0, Y0, X1, Y1, 26, RGB(74, 74, 74), RGB(30, 30, 30));
    menu_round(dc, X0 + 3, Y0 + 3, X1 - 3, Y1 - 3, 22, RGB(74, 74, 74), RGB(110, 110, 110));
    for (int y = Y0 + 14; y < Y1 - 14; y += 3) { HPEN p = CreatePen(PS_SOLID, 1, RGB(58, 58, 58)); HGDIOBJ o = SelectObject(dc, p);   /* ribbed sides */
        MoveToEx(dc, X0 + 6, y, NULL); LineTo(dc, X0 + 16, y); MoveToEx(dc, X1 - 16, y, NULL); LineTo(dc, X1 - 6, y); SelectObject(dc, o); DeleteObject(p); }
    menu_round(dc, X0 + 22, Y0 + 14, X0 + 206, Y0 + 38, 14, RGB(16, 16, 16), RGB(100, 100, 100)); menu_dots(dc, X0 + 36, Y0 + 26, 13, 9);
    menu_round(dc, X0 + 214, Y0 + 10, X1 - 22, Y0 + 44, 14, RGB(10, 10, 10), RGB(100, 100, 100));
    { RECT t = { X0 + 214, Y0 + 10, X1 - 34, Y0 + 44 }; menu_text(dc, ftitle, "Game paused", t, RGB(225, 225, 225), DT_RIGHT); }
    /* the black screen: a blue LCARS frame open at the bottom, the setting items below it like the game's LOAD/SAVE */
    int SX0 = X0 + 22, SY0 = Y0 + 50, SX1 = X1 - 22, SY1 = Y0 + 268;
    menu_round(dc, SX0, SY0, SX1, SY1, 18, RGB(0, 0, 0), RGB(100, 100, 100));
    COLORREF lb = RGB(30, 128, 230);
    menu_round(dc, SX0 + 10, SY0 + 10, SX1 - 10, SY1 - 50, 34, lb, lb);
    menu_round(dc, SX0 + 22, SY0 + 22, SX1 - 22, SY1 - 30, 22, RGB(0, 0, 0), RGB(0, 0, 0));
    { RECT cut = { SX0 + 22, SY1 - 80, SX1 - 22, SY1 - 50 }; HBRUSH k = CreateSolidBrush(RGB(0, 0, 0)); FillRect(dc, &cut, k); DeleteObject(k); }
    { RECT t = { SX0 + 30, SY0 + 24, SX1 - 30, SY0 + 66 }; menu_text(dc, fbig, "DISPLAY", t, lb, DT_CENTER); }
    { char as[40]; if (g_opt.asave) snprintf(as, sizeof as, "AUTO-SAVE %d MIN", g_opt.asave); else snprintf(as, sizeof as, "AUTO-SAVE OFF");
      int cx = (SX0 + SX1) / 2; menu_lcars(dc, fitem, OB_ASAVE, cx - 120, SY0 + 112, cx + 120, as, g_opt.asave != 0, g_menu_hover == OB_ASAVE); }
    { RECT t1 = { SX0 + 30, SY0 + 66, SX1 - 30, SY0 + 86 }, t2 = { SX0 + 30, SY0 + 86, SX1 - 30, SY0 + 106 };
      menu_text(dc, ftitle, "ESC or RESUME: back to the game", t1, RGB(18, 90, 170), DT_CENTER);
      menu_text(dc, ftitle, "ALT+ENTER: fullscreen    CTRL+M: sound on/off", t2, RGB(18, 90, 170), DT_CENTER); }
    char b2[24], b4[24]; RECT cr0 = { 0 };
    snprintf(b2, sizeof b2, "SHAPE %s", menu_scale_name());
    if (g_menu_hwnd) GetClientRect(g_menu_hwnd, &cr0);
    snprintf(b4, sizeof b4, "WINDOW %dX", cr0.right >= 1600 ? 3 : cr0.right >= 1000 ? 2 : 1);
    int IW = 160, L0 = SX0 + 10, R1 = SX1 - 10, IY0 = SY1 - 72, IY1 = SY1 - 40;
    menu_lcars(dc, fitem, OB_FULL, L0, IY0, L0 + IW, "FULLSCREEN", g_opt.fullscreen, g_menu_hover == OB_FULL);
    menu_lcars(dc, fitem, OB_SMOOTH, L0, IY1, L0 + IW, "SMOOTH", g_opt.smooth, g_menu_hover == OB_SMOOTH);
    menu_lcars(dc, fitem, OB_SCALE, R1 - IW, IY0, R1, b2, 1, g_menu_hover == OB_SCALE);
    menu_lcars(dc, fitem, OB_WIN, R1 - IW, IY1, R1, b4, 1, g_menu_hover == OB_WIN);
    { int ex = (SX0 + SX1) / 2, ey = (IY0 + IY1 + 24) / 2;            /* emblem between the items */
      menu_round(dc, ex - 26, ey - 26, ex + 26, ey + 26, 52, RGB(200, 200, 200), RGB(90, 90, 90));
      menu_round(dc, ex - 21, ey - 21, ex + 21, ey + 21, 42, RGB(30, 90, 170), RGB(10, 40, 90));
      static const int st[][2] = { {-9,-6}, {4,-11}, {10,2}, {-3,8}, {-12,5}, {7,10}, {0,-2}, {-6,-13}, {13,-6} };
      for (int k = 0; k < 9; k++) SetPixel(dc, ex + st[k][0], ey + st[k][1], RGB(235, 240, 255)); }
    /* grey buttons */
    char v[40], mu[40], in[40]; snprintf(v, sizeof v, "VOLUME %d%%", g_opt.volume); snprintf(mu, sizeof mu, "SOUND %s", g_opt.mute ? "OFF" : "ON");
    snprintf(in, sizeof in, "INTRO MOVIES %s", g_opt.intro ? "ON" : "OFF");
    int BY = SY1 + 12, BX0 = X0 + 22, BXM = (X0 + X1) / 2, BX1 = X1 - 22;
    menu_button(dc, fbtn, OB_VOL, BX0, BY, BXM - 6, BY + 40, v, g_opt.volume > 0 && !g_opt.mute, g_menu_hover == OB_VOL);
    menu_button(dc, fbtn, OB_MUTE, BXM + 6, BY, BX1, BY + 40, mu, !g_opt.mute, g_menu_hover == OB_MUTE);
    menu_button(dc, fbtn, OB_INTRO, BX0, BY + 50, BXM - 6, BY + 90, in, g_opt.intro, g_menu_hover == OB_INTRO);
    char cs[40]; snprintf(cs, sizeof cs, "TURN SPEED %d%%", g_opt.turn);
    menu_button(dc, fbtn, OB_COMBAT, BXM + 6, BY + 50, BX1, BY + 90, cs, g_opt.turn != 100, g_menu_hover == OB_COMBAT);
    {   int bw = (BX1 - BX0 - 12) / 3;
        menu_button(dc, fbtn, OB_QUIT, BX0, BY + 100, BX0 + bw, BY + 140, "QUIT GAME", 0, g_menu_hover == OB_QUIT);
        menu_button(dc, fbtn, OB_WIDE, BX0 + bw + 6, BY + 100, BX1 - bw - 6, BY + 140, "WIDESCREEN", g_opt.wide, g_menu_hover == OB_WIDE);
        menu_button(dc, fbtn, OB_RESUME, BX1 - bw, BY + 100, BX1, BY + 140, "RESUME", 1, g_menu_hover == OB_RESUME); }
    GdiFlush();
    for (int i = 0; i < 640 * 480; i++) g_ovl[i] = bits[i] & 0xFFFFFF;
    g_ovl_dirty = 0;
}
static const uint32_t g_pause_sig[64][3] = {   /* x, y, RGB of the game's pause panel (captured from the game) */
    {237,161,0x000000}, {342,22,0x000000}, {162,341,0x61615d}, {157,346,0x303030},
    {501,64,0x404040}, {433,438,0x404040}, {502,302,0x505050}, {387,462,0x404040},
    {165,337,0x61615d}, {479,21,0x000000}, {224,342,0x383838}, {123,43,0x505050},
    {259,334,0x303030}, {374,96,0x000000}, {165,348,0x61615d}, {446,234,0x000000},
    {503,317,0x303030}, {231,336,0x919179}, {209,200,0x000000}, {346,38,0x000000},
    {135,125,0x303030}, {467,453,0x404040}, {479,446,0x404040}, {454,450,0x404040},
    {313,123,0x000000}, {522,419,0x404040}, {502,314,0x505050}, {428,186,0x000000},
    {389,133,0x208de2}, {159,333,0x303030}, {203,335,0x61615d}, {237,185,0x000000},
    {385,457,0x404040}, {133,313,0x404040}, {334,237,0x000000}, {464,187,0x000000},
    {252,344,0x303030}, {118,158,0x303030}, {469,457,0x404040}, {117,394,0x404040},
    {409,38,0x000000}, {444,29,0x000000}, {428,31,0x000000}, {130,201,0x404040},
    {519,79,0x303030}, {387,442,0x404040}, {226,123,0x000000}, {430,463,0x404040},
    {390,441,0x404040}, {431,453,0x000000}, {230,170,0x000000}, {185,352,0x303030},
    {425,457,0x000000}, {409,440,0x404040}, {121,97,0x404040}, {521,139,0x505050},
    {131,445,0x303030}, {173,338,0x303030}, {162,97,0x208de2}, {448,447,0x404040},
    {222,340,0x404040}, {522,459,0x404040}, {271,349,0x61615d}, {343,34,0x000000}
};
/* The game's own pause panel (Esc) is recognised by 64 of its pixels; while it is up the host adds an OPTIONS button in its
 * empty bottom-left corner, beside RESUME, which opens the options panel. */
static const uint16_t g_tac_sig[48][2] = {
    {57,17}, {59,14}, {65,18}, {24,5}, {65,15}, {80,5}, {12,14}, {38,4},
    {11,17}, {88,1}, {76,12}, {57,5}, {79,0}, {67,2}, {7,1}, {24,7},
    {76,0}, {59,10}, {56,18}, {25,16}, {29,9}, {63,0}, {84,2}, {58,8},
    {304,17}, {138,8}, {257,7}, {358,9}, {111,2}, {301,3}, {244,12}, {130,0},
    {446,0}, {205,6}, {122,15}, {288,12}, {310,2}, {441,8}, {268,2}, {255,10},
    {103,13}, {156,4}, {222,3}, {101,1}, {334,15}, {186,17}, {192,14}, {356,6}
};
static const uint32_t g_tac_rgb[48] = {
    0x000000, 0x000000, 0x000000, 0x1c75ba, 0x1c75ba, 0x0c2c44, 0x1c75ba, 0x000000,
    0x1c75ba, 0x000000, 0x1c75ba, 0x000000, 0x0c0c0c, 0x000000, 0x1c75ba, 0x1c75ba,
    0x0c0c0c, 0x000000, 0x000000, 0x1c75ba, 0x000000, 0x000000, 0x000000, 0x000000,
    0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba,
    0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba,
    0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba, 0x1c75ba
};
static int tactical_visible(const uint32_t *px)        /* the tactical screen's top bar and its TACTICAL label */
{
    int ok = 0; for (int i = 0; i < 48; i++) ok += (px[g_tac_sig[i][1] * 640 + g_tac_sig[i][0]] & 0xFFFFFF) == g_tac_rgb[i];
    return ok >= 44;
}
/* The same by palette index (learnt from a frame whose colours matched): a palette effect such as the red flash when the ship
 * is hit changes the colours, not the indices. Returns how many of the 48 points match, -1 before anything was learnt. */
static uint8_t g_tac_idx[48]; static int g_tac_idx_ok;
static int tactical_index_match(const uint8_t *fb, int learn)
{
    if (learn) { for (int i = 0; i < 48; i++) g_tac_idx[i] = fb[g_tac_sig[i][1] * 640 + g_tac_sig[i][0]]; g_tac_idx_ok = 1; return 48; }
    if (!g_tac_idx_ok) return -1;
    int ok = 0; for (int i = 0; i < 48; i++) ok += fb[g_tac_sig[i][1] * 640 + g_tac_sig[i][0]] == g_tac_idx[i];
    return ok;
}
static volatile int g_ptr_x = 320, g_ptr_y = 240;       /* pointer position in 640x480, kept while the panel takes the input */
/* The game's arrow (copied from a capture), for the options panel and until the game has loaded its own. 'o' white, 'x' black. */
static const char *const g_arrow[16] = {
    "oo", "oxo", "oxxo", "oxxxo", "oxxxxo", "oxxxxxo", "oxxxxxxo", "oxxxxxxxo", "oxxxxxxxxo", "oxxxxxooooo",
    "oxxoxxo", "oxo.oxxo", "oo..oxxo", ".....oxxo", ".....oxxo", "......ooo" };
static volatile int g_cv_x = 427, g_cv_y = 240;         /* pointer position in the picture (854 or 640 wide) */
/* The pointer is a Windows one, moved by Windows itself: it keeps up with the hand whatever the game or the picture is doing. It is made
 * from the game's current pointer picture: obj2+0x683b8 -> width x height pairs (AND byte, XOR byte), size +0x683a8/ac, tip +0x683b0/b4,
 * hidden while the count at +0x683c0 is not 0. The game's drawing of it (obj1+0x24600) is patched to a plain return. */
static HCURSOR g_cursor; static int g_ptr_patched;
static HCURSOR cursor_make(const uint32_t *p, int w, int h, int hx, int hy, int W, int H)     /* w x h picture (alpha on top) -> W x H */
{
    BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    uint32_t *q = NULL; HBITMAP c = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&q, NULL, 0), m = CreateBitmap(W, H, 1, 1, NULL); HCURSOR r = NULL;
    if (c && m && q) {
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) q[y * W + x] = p[y * h / H * w + x * w / W];
        GdiFlush(); ICONINFO ii = { FALSE, hx * W / w + (hx ? W / w / 2 : 0), hy * H / h + (hy ? H / h / 2 : 0), m, c }; r = CreateIconIndirect(&ii);
        const char *shot = getenv("STTNG_HOST_SHOTCURSOR"); static int n;          /* testing: save each pointer picture */
        if (shot && n < 200) { char fn[300]; snprintf(fn, sizeof fn, "%s%d.bmp", shot, n++); FILE *f = fopen(fn, "wb");
            if (f) { BITMAPFILEHEADER fh = {0x4D42, 54 + W * H * 4, 0, 0, 54}; fwrite(&fh, 1, 14, f); fwrite(&bi.bmiHeader, 1, 40, f); fwrite(q, 1, W * H * 4, f); fclose(f); } }
    }
    if (c) DeleteObject(c);
    if (m) DeleteObject(m);
    return r;
}
/* On the window's thread, every picture: a new Windows pointer when the game's looks different (picture, palette, size, hidden). */
static void cursor_update(HWND hw, int bpp8, int own, int dw, int OW, int dh)
{
    enum { CMAX = 64, KEEP = 8 }; static uint32_t pic[CMAX * CMAX], last[CMAX * CMAX]; static int lk[7] = { -1 }; static DWORD seen;
    static HCURSOR ring[KEEP]; static int rn; int k[7] = { 0, 16, 16, 0, 0, 0, 0 };                       /* shown, size, tip, size on the screen */
    if (own || !g_ptr_patched) {                       /* the options panel: the plain arrow */
        memset(pic, 0, sizeof pic); k[0] = own;
        for (int y = 0; y < 16; y++) for (int x = 0; g_arrow[y][x]; x++) if (g_arrow[y][x] != '.') pic[y * 16 + x] = g_arrow[y][x] == 'o' ? 0xFFFFFFFF : 0xFF000000;
    } else if (bpp8) {
        static uint8_t raw[CMAX * CMAX * 2]; uint32_t o2 = g_obj[1].base, a[5], b[5], h0 = 1, h1 = 1;
        if (sread(o2 + 0x683c0, &h0, 4) && !h0 && sread(o2 + 0x683a8, a, 20) && a[4] && a[0] - 1 < CMAX && a[1] - 1 < CMAX && a[2] < a[0] && a[3] < a[1]
            && sread(a[4], raw, a[0] * a[1] * 2) && sread(o2 + 0x683a8, b, 20) && !memcmp(a, b, 20) && sread(o2 + 0x683c0, &h1, 4) && !h1) {
            seen = GetTickCount(); k[0] = 1; for (int i = 0; i < 4; i++) k[1 + i] = a[i];
            for (uint32_t i = 0; i < a[0] * a[1]; i++) { const uint8_t *c = g_pal[raw[2 * i + 1]];
                pic[i] = raw[2 * i] ? 0 : 0xFF000000u | (uint32_t)(c[0] * 255 / 63) << 16 | (uint32_t)(c[1] * 255 / 63) << 8 | (uint32_t)(c[2] * 255 / 63); }
        } else if (GetTickCount() - seen < 150) return;                 /* the game hides it for a moment while it changes it */
    }
    if (k[0]) { k[5] = k[1] * dw / OW; k[6] = k[2] * dh / 480; if (k[5] < 1 || k[6] < 1) return; }
    else for (int i = 1; i < 7; i++) k[i] = 0;
    size_t n = (size_t)k[1] * k[2] * 4; if (!memcmp(k, lk, sizeof k) && !memcmp(pic, last, n)) return;
    HCURSOR c = k[0] ? cursor_make(pic, k[1], k[2], k[3], k[4], k[5], k[6]) : NULL; if (k[0] && !c) return;
    if (k[0] != lk[0] || k[1] != lk[1] || k[5] != lk[5]) { static int nl; if (nl++ < 40) LOG("pointer: %s %dx%d tip %d,%d, %dx%d on the screen\n", k[0] ? "shown" : "hidden", k[1], k[2], k[3], k[4], k[5], k[6]); }
    memcpy(lk, k, sizeof k); memcpy(last, pic, n); g_cursor = c;
    POINT p; RECT r; if (GetCursorPos(&p) && WindowFromPoint(p) == hw && ScreenToClient(hw, &p) && GetClientRect(hw, &r) && PtInRect(&r, p)) SetCursor(c);
    if (c) { if (ring[rn] && ring[rn] != GetCursor()) DestroyCursor(ring[rn]); ring[rn] = c; rn = (rn + 1) % KEEP; }     /* the old ones a little later: one may still be up */
}
static const RECT g_pause_btn = { 146, 430, 286, 466 };
static int pause_panel_visible(const uint32_t *px)
{
    int ok = 0; for (int i = 0; i < 64; i++) ok += (px[g_pause_sig[i][1] * 640 + g_pause_sig[i][0]] & 0xFFFFFF) == g_pause_sig[i][2];
    return ok >= 52;                                      /* the pointer or a lit button may cover a few */
}
static void pause_button_draw(uint32_t *px, int hover)
{
    static HDC dc; static uint32_t *bits; static HFONT f; static int drawn = -1;
    enum { W = 140, H = 36 };
    if (!dc) {
        BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        dc = CreateCompatibleDC(NULL); SelectObject(dc, CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0));
        f = menu_font(21, FW_SEMIBOLD, 0);
    }
    if (drawn != hover) {
        RECT all = { 0, 0, W, H }; HBRUSH g = CreateSolidBrush(RGB(64, 64, 64)); FillRect(dc, &all, g); DeleteObject(g);
        int n = g_nob; menu_button(dc, f, 0, 0, 0, W, H, "OPTIONS", hover, 0); g_nob = n;   /* (don't add it to the panel's list) */
        GdiFlush(); drawn = hover;
    }
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) px[(g_pause_btn.top + y) * 640 + g_pause_btn.left + x] = bits[y * W + x] & 0xFFFFFF;
}
/* ---- AUTO-SAVE ([game] autosave = minutes of play, 0 off; autosave_slots = 1-4) ----
 * The game saves only from its Esc pause panel: SAVE, a slot, Enter calls save(slot) at obj1+0x265 (cdecl; slot 0-8 writes
 * savegame\savegame.<slot+1>; -1 writes savegame.0, the new-game copy made at start-up when it is missing) and that rewrites
 * savegame\savegame.idx with the nine slot names (31 bytes each, 30 characters at most; name pointers at obj2+0x99508).
 * The host calls the same function from the game's UI event loop (obj1+0xbe4d, one pass per event; the INT3 is on the call
 * at obj1+0xc13e at the top of a pass) when that loop is the outermost one: a main screen such as the bridge, where Esc would
 * open the pause panel (the bridge's Esc handler obj1+0x50fac opens it without conditions). Outermost = no return address
 * up the EBP chain inside the loop function. Not while tactical, the game's pause panel or the options panel is up.
 * Slots: the last autosave_slots of the nine (3: slots 7, 8, 9). A slot whose name the host did not write ("AUTO ...") is
 * left alone; empty slots are used first, then the oldest file. The save shows in the game's LOAD list by its name. */
#define AS_LOOP_LO 0xbe4du                    /* the UI loop function, obj1 offsets */
#define AS_LOOP_HI 0xc63au
#define AS_SITE    0xc13eu                    /* its call of obj1+0x2bc19 at the top of each pass */
static int g_as_patched; static uint32_t g_as_target;
static volatile DWORD g_as_toast_until; static volatile int g_as_toast_slot;
static volatile DWORD g_as_play;              /* ms of play since the last auto-save or start-up (presenter: time shown
                                                 with neither the game's pause panel nor the options panel up) */
static int autosave_outermost(uint32_t bp)
{
    uint32_t o1 = g_obj[0].base, lo = g_obj[1].base, hi = g_obj[1].base + g_obj[1].vsize;   /* the game's stack is in obj2 */
    for (int k = 0; k < 64; k++) {
        if (bp < lo || bp + 0x14 > hi) return k > 0;                   /* past the first frame: nothing above */
        uint32_t ret = *(uint32_t *)(uintptr_t)(bp + 0x10) - o1, up = *(uint32_t *)(uintptr_t)bp;
        if (ret >= AS_LOOP_LO && ret < AS_LOOP_HI) return 0;           /* inside another UI loop: a menu or dialog */
        if (ret >= g_obj[0].vsize || up <= bp) { static int told; if (!told++) LOG("autosave: EBP chain not followed at depth %d (ret obj1+%x)\n", k, ret); return 0; }
        bp = up;
    }
    return 0;
}
static char g_as_tab[9 * 31];                 /* the slot names save() writes to savegame.idx during an auto-save */
static uint32_t g_as_ptrs[9];                 /* the game's own name pointers, put back afterwards */
static void autosave_names(void)
{   /* save() writes the 279-byte name table (9 x 31) at the first of nine pointers (obj2+0x99508) to savegame.idx. That table
     * is the pause panel's: it is allocated and read from savegame.idx when the panel opens and freed when it closes, the
     * pointers left behind. So the host loads savegame.idx into a table of its own (the game's defaults when there is none),
     * points the game at it for the save and restores the pointers afterwards (autosave_restore). */
    uint32_t *pp = (uint32_t *)(uintptr_t)(g_obj[1].base + 0x99508);
    char hp[260]; size_t got = 0;
    if (!host_path("C:\\STTNG\\SAVEGAME\\savegame.idx", hp, sizeof hp)) { FILE *f = fopen(hp, "rb"); if (f) { got = fread(g_as_tab, 1, sizeof g_as_tab, f); fclose(f); } }
    if (got != sizeof g_as_tab) for (int i = 0; i < 9; i++) { memset(g_as_tab + 31 * i, 0, 31); snprintf(g_as_tab + 31 * i, 31, "Save Game %d", i + 1); }
    for (int i = 0; i < 9; i++) { g_as_tab[31 * i + 30] = 0; g_as_ptrs[i] = pp[i]; pp[i] = (uint32_t)(uintptr_t)(g_as_tab + 31 * i); }
}
static void autosave_restore(void) { memcpy((void *)(uintptr_t)(g_obj[1].base + 0x99508), g_as_ptrs, sizeof g_as_ptrs); }
static int autosave_pick(void)
{
    int best = -1; ULONGLONG bt = ~0ull;
    for (int s = 9 - g_opt.aslots; s < 9; s++) {
        const char *np = g_as_tab + 31 * s;
        char dp[48], hp[260]; snprintf(dp, sizeof dp, "C:\\STTNG\\SAVEGAME\\savegame.%d", s + 1);
        if (host_path(dp, hp, sizeof hp)) continue;
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (!GetFileAttributesExA(hp, GetFileExInfoStandard, &fa)) { if (bt) { best = s; bt = 0; } continue; }   /* empty */
        if (strncmp(np, "AUTO ", 5)) continue;                                         /* a player's */
        ULONGLONG t = ((ULONGLONG)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
        if (t < bt) { bt = t; best = s; }
    }
    return best;
}
static void autosave_toast_draw(uint32_t *px)
{
    static HDC dc; static uint32_t *bits; static HFONT f; static int drawn = -1;
    enum { W = 196, H = 26, X0 = 436, Y0 = 8 };
    if (!dc) {
        BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        dc = CreateCompatibleDC(NULL); SelectObject(dc, CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0));
        f = menu_font(18, FW_SEMIBOLD, 0);
    }
    if (drawn != g_as_toast_slot) {
        RECT all = { 0, 0, W, H }; HBRUSH b = CreateSolidBrush(RGB(0, 0, 0)), e = CreateSolidBrush(RGB(51, 102, 204));
        FillRect(dc, &all, b); FrameRect(dc, &all, e); DeleteObject(b); DeleteObject(e);
        char t[40]; snprintf(t, sizeof t, "AUTO-SAVED  SLOT %d", g_as_toast_slot);
        SelectObject(dc, f); SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 204, 102));
        DrawTextA(dc, t, -1, &all, DT_CENTER | DT_VCENTER | DT_SINGLELINE); GdiFlush(); drawn = g_as_toast_slot;
    }
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) px[(Y0 + y) * 640 + X0 + x] = bits[y * W + x] & 0xFFFFFF;
}
/* Tactical target list. Each ship object in the DPMI blocks points at its description at +0x14 ("USS Enterprise NCC-1701-D\n...",
 * "Garidian Warbird class ship.\n...") and at the ship it is aiming at at +0x548. The Enterprise's +0x548 is the target the
 * SENSORS panel shows and Worf fires at. The host finds the ships once a second while tactical is up, lists the others over the
 * top-left corner of the grid and, on a click, makes that ship the Enterprise's target. */
typedef struct { uint32_t obj, text; int dead; char name[40]; } TGT;   /* dead: the ship's +0x24 is set (destroyed) */
static TGT g_tl[10]; static volatile int g_tl_n; static uint32_t g_tl_ent, g_tl_ent_text; static volatile int g_tl_hover = -1;
/* over the top right corner of the game's view (game x 319-639, y 23-243); with the wide layout shown at TL_CX instead */
enum { TL_X0 = 639 - 4 - 168, TL_Y0 = 27, TL_W = 168, TL_HEAD = 20, TL_ROW = 17, TL_CX = 853 - 4 - 168 };
static const char g_ent_prefix[] = "USS Enterprise NCC-1701-D\\n";
static int tl_readable(uint32_t a, uint32_t len)
{
    MEMORY_BASIC_INFORMATION mi; if (!VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi)) return 0;
    return mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && a + len <= (uint32_t)(uintptr_t)mi.BaseAddress + (uint32_t)mi.RegionSize;
}
static int tl_rows(void) { return g_tl_n + 1; }          /* row 0: NO TARGET, then the ships */
static volatile DWORD g_doom_t;                         /* when Worf last flew from a ship about to blow itself up (the banner, doom_draw) */
static char g_worf_msg[64];                             /* what Worf is doing, for the target list (see worf_think) */
static int tl_h(void) { return TL_HEAD + tl_rows() * TL_ROW + 4; }
static int targets_hit(int x, int y)        /* -2 outside the list, -1 its header, else the row (0 NO TARGET, k ship k-1) */
{
    if (!g_tactical || g_paused || g_pause_shown || !g_tl_ent) return -2;
    if (x < TL_X0 || x >= TL_X0 + TL_W || y < TL_Y0 || y >= TL_Y0 + tl_h()) return -2;
    int r = (y - TL_Y0 - TL_HEAD) / TL_ROW; return y < TL_Y0 + TL_HEAD || r >= tl_rows() ? -1 : r;
}
/* ---- Worf's tactics (with DELEGATE on; [game] worf_tactics). The game runs Worf's AI (obj1+0x67324) for the Enterprise
 * from the ship update (call at obj1+0x84d71); on its own it fires torpedoes when the target is in an arc, phasers rarely
 * (one chance in three every ~5 s inside 6500), picks any ship as the target and in the fights tried never steered. The
 * host adds, on the game thread (the tactical frame's INT3 at obj1+0x729d3, twice a second):
 *   - who to fight: a ship counts as attacking once it aims at the Enterprise (+0x548) and fires (its weapons' charge
 *     drops) or our shields drop. Worf takes the nearest attacker; a target the captain picks in the list overrides him
 *     (picking it again hands back). With no one to fight his AI is not run (the INT3 at 0x84d71 skips the call).
 *   - how: ATTACK closes in (destination ship+0x1b8..+0x1c0, +0x1c4 = 1, speed +0x190) towards the side of the target
 *     whose shield is weakest (its heading from its movement), slows down inside phaser range and fires phasers (obj1+
 *     0x7743d(ship)) every ~1.5 s, torpedoes too (obj1+0x75e1a(ship, 0, 0)) when the target's shields are low. EVADE when
 *     our shields are low or a fore section is nearly gone: run from the target (the aft towards it, its tube firing)
 *     until the shields are back over 60%.
 * Positions are ship+0x12c..+0x134; a ship's systems: ship+0x564 -> records at +0x20 (0x9c each), count at +0x24. */
static volatile uint32_t g_capt_tgt;                    /* the captain's target (from the list), 0 = none: Worf takes the first ship that fires at us */
static volatile int g_capt_none;                        /* the captain picked NO TARGET himself: Worf stands by until he picks one or tactical is opened anew */
static uint32_t g_seen_tgt; static int g_seen_ok;       /* the Enterprise's target as last seen with DELEGATE on */
static uint32_t g_hostile[16]; static volatile int g_nhostile;
static uint32_t g_worf_tgt;                             /* the target Worf fights, 0 = none */
static volatile int g_worf_mode;           /* DELEGATE on; his tactic: 0 standing by, 1 attack, 2 evade */
static volatile int g_tactic_force;                     /* the captain's order (AUTO/EVADE/ATTACK buttons): 0 Worf decides, 1 attack, 2 evade */
static volatile int g_range_close;                      /* the range Worf keeps when attacking: 0 OPTIMAL (default), 1 CLOSE */
enum { RANGE_OPTIMAL = 5500, RANGE_CLOSE = 3000 };
static int gp_ok(uint32_t a) { return a >= 0x30000000u && a < g_dpmi_next; }
typedef struct { int tot, cur, des, nsec, weap, wcap, sec[8]; char secn[8][24]; } SHIPST;   /* weap: charge, wcap: capacity left */
static int ship_stat(uint32_t s, SHIPST *st)
{
    memset(st, 0, sizeof *st);
    if (!gp_ok(s)) return 0;
    uint32_t so = *(uint32_t *)(uintptr_t)(s + 0x564); if (!gp_ok(so)) return 0;
    uint32_t arr = *(uint32_t *)(uintptr_t)(so + 0x20); int n = *(int32_t *)(uintptr_t)(so + 0x24);
    if (!gp_ok(arr) || n <= 0 || n > 40 || !gp_ok(arr + n * 0x9c)) return 0;
    for (int i = 0; i < n; i++) {
        const uint8_t *r = (const uint8_t *)(uintptr_t)(arr + i * 0x9c); char lw[33];
        for (int k = 0; k < 32; k++) lw[k] = (char)tolower(r[k]); lw[32] = 0;
        int cu = *(const int32_t *)(r + 0x30), de = *(const int32_t *)(r + 0x38), cp = *(const int32_t *)(r + 0x34);
        if (strstr(lw, "shield")) {
            if (st->nsec < 8 && de > 0) { int k = st->nsec++; st->sec[k] = (cu < 0 ? 0 : cu) * 100 / de; snprintf(st->secn[k], sizeof st->secn[k], "%s", lw); }
            st->cur += cu > 0 ? cu : 0; st->des += de > 0 ? de : 0;
        } else if (strstr(lw, "phaser") || strstr(lw, "torpedo")) { st->weap += cu; st->wcap += cp > 0 ? cp : 0; }
    }
    st->tot = st->des ? st->cur * 100 / st->des : 0;
    return 1;
}
/* Charge (+0x30) and design value (+0x38) summed over a ship's records whose lower-case name holds a (and b, if given). */
static void sys_sum(uint32_t s, const char *a, const char *b, int *cur, int *des)
{
    *cur = *des = 0;
    if (!gp_ok(s)) return;
    uint32_t so = *(uint32_t *)(uintptr_t)(s + 0x564); if (!gp_ok(so)) return;
    uint32_t arr = *(uint32_t *)(uintptr_t)(so + 0x20); int n = *(int32_t *)(uintptr_t)(so + 0x24);
    if (!gp_ok(arr) || n <= 0 || n > 40 || !gp_ok(arr + n * 0x9c)) return;
    for (int i = 0; i < n; i++) {
        const uint8_t *r = (const uint8_t *)(uintptr_t)(arr + i * 0x9c); char lw[33];
        for (int k = 0; k < 32; k++) lw[k] = (char)tolower(r[k]);
        lw[32] = 0;
        if (!strstr(lw, a) || (b && !strstr(lw, b))) continue;
        int cu = *(const int32_t *)(r + 0x30), de = *(const int32_t *)(r + 0x38);
        *cur += cu > 0 ? cu : 0; *des += de > 0 ? de : 0;
    }
}
/* Torpedoes fly and hit what they meet: 0 when another ship (not us, not the target, not destroyed) is within 1500 of the
 * line from E to the target at P, or of the target itself. (A test fight: the Garidian Shuttle near the Warbird lost its
 * shields and weapons a couple of seconds after Worf's torpedoes at the Warbird, and died after the next one.) */
static uint32_t torp_block(uint32_t pan, int cnt, uint32_t ent, uint32_t T, const float *E, const float *P)
{
    float ab[3] = { P[0] - E[0], P[1] - E[1], P[2] - E[2] }, L2 = ab[0] * ab[0] + ab[1] * ab[1] + ab[2] * ab[2];
    for (int i = 0; i < cnt; i++) {
        uint32_t s = *(uint32_t *)(uintptr_t)(pan + 0x10 + 4 * i);
        if (!gp_ok(s) || s == ent || s == T || *(int32_t *)(uintptr_t)(s + 0x24)) continue;
        const float *Q = (const float *)(uintptr_t)(s + 0x12c);
        float aq[3] = { Q[0] - E[0], Q[1] - E[1], Q[2] - E[2] };
        float t = L2 > 1.0f ? (aq[0] * ab[0] + aq[1] * ab[1] + aq[2] * ab[2]) / L2 : 0; if (t < 0) t = 0; if (t > 1.2f) t = 1.2f;
        float dx = aq[0] - ab[0] * t, dy = aq[1] - ab[1] * t, dz = aq[2] - ab[2] * t;
        if (dx * dx + dy * dy + dz * dz < 1500.0f * 1500.0f) return s;
    }
    return 0;
}
static void v_norm(float *v) { float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); if (l > 1e-3f) { v[0] /= l; v[1] /= l; v[2] /= l; } }
/* Twice a second: choose the target and the tactic, set the destination; returns a game function to call (and its
 * arguments) when Worf should fire. */
/* Worf steers by writing the ship's destination (+0x1b8, flag +0x1c4) and speed (+0x190). When he stops (DELEGATE off, the
 * target gone, the fight won) they are put back as they were before he started: left at 400-999 with a destination set, the
 * game takes the ship to be under way to it and, leaving the tactical screen after the fight, goes into warp. */
static int g_warp_patched, g_jump_patched;
static int g_driven; static uint32_t g_driven_ent; static float g_o_dst[3], g_o_spd; static uint8_t g_o_flag;
static void worf_grab(uint32_t ent)
{
    if (g_driven) return;
    memcpy(g_o_dst, (void *)(uintptr_t)(ent + 0x1b8), 12); g_o_spd = *(float *)(uintptr_t)(ent + 0x190); g_o_flag = *(uint8_t *)(uintptr_t)(ent + 0x1c4);
    g_driven = 1; g_driven_ent = ent;
}
static void worf_release(uint32_t ent)
{
    if (!g_driven) return;
    memcpy((void *)(uintptr_t)(ent + 0x1b8), g_o_dst, 12); *(float *)(uintptr_t)(ent + 0x190) = g_o_spd; *(uint8_t *)(uintptr_t)(ent + 0x1c4) = g_o_flag;
    g_driven = 0; LOG("worf: ship released (speed %.0f, destination flag %d, as before)\n", g_o_spd, g_o_flag);
}
/* The game's explosions (four sprite sets, picked at random; table obj2+0x120d78, each: 'TRPS', +0xc frames, +0x14 width, +0x18 height,
 * +0x1c a pointer to each frame's pixels) are drawn in greys, one set in green, and the big one uses colour 245, which is magenta
 * in space. Once loaded and unpacked (+0x84 = 0) their colours are replaced by fire of the same brightness. The table maps
 * its own fire colours to themselves, so a set done twice is unchanged. */
static void boom_recolour(void)
{
    static const uint8_t fire[256] = {
            0,121,108,113,113,117,113,112,108,101,127,114,117,89,113,114,114,86,122,89,102,86,89,86,89,108,114,113,113,108,104,108,
            104,102,89,154,154,86,108,154,112,89,154,89,108,89,89,104,117,108,117,86,104,112,113,104,104,108,114,114,113,122,121,122,
            101,108,113,101,86,108,108,108,108,86,108,89,108,154,89,89,127,122,117,117,114,114,86,104,86,89,112,104,102,89,102,108,
            108,89,89,101,104,101,102,104,104,113,104,102,108,108,112,113,112,113,114,108,117,117,117,112,108,121,122,113,122,108,127,127,
            121,121,122,114,113,117,112,108,104,102,89,86,154,127,127,127,86,101,86,127,117,117,108,102,89,101,154,86,89,102,108,112,
            121,122,114,113,117,112,108,102,122,122,114,113,112,108,102,89,117,112,104,89,154,154,127,127,122,114,104,102,104,101,86,127,
            122,122,114,113,117,108,104,101,127,154,86,89,89,101,102,102,127,154,86,89,102,108,117,114,122,114,113,117,108,104,89,154,
            117,108,104,89,86,114,122,122,112,102,101,89,89,86,154,127,114,113,112,102,117,117,117,117,117,117,117,117,117,117,117,117 };
    static DWORD last; DWORD now = GetTickCount(); if (last && now - last < 500) return; last = now;
    for (int i = 0; i < 4; i++) {
        uint32_t s = *(uint32_t *)(uintptr_t)(g_obj[1].base + 0x120d78 + 4 * i); if (!gp_ok(s) || *(uint32_t *)(uintptr_t)s != 0x53505254 || *(uint8_t *)(uintptr_t)(s + 0x84)) continue;
        int n = *(int32_t *)(uintptr_t)(s + 0xc), sz = *(int32_t *)(uintptr_t)(s + 0x14) * *(int32_t *)(uintptr_t)(s + 0x18); if (n < 1 || n > 24 || sz < 1 || sz > 320 * 200) continue;
        for (int f = 0; f < n; f++) { uint32_t q = *(uint32_t *)(uintptr_t)(s + 0x1c + 4 * f); if (!gp_ok(q)) continue;
            uint8_t *b = (uint8_t *)(uintptr_t)q; for (int k = 0; k < sz; k++) b[k] = fire[b[k]]; }
    }
}
static uint32_t worf_think(uint32_t *args, int *nargs)
{
    uint32_t o2 = g_obj[1].base; int32_t tick = *(int32_t *)(uintptr_t)(o2 + 0x69554);
    static int32_t next, last_ph, last_tp; static int mode, our_last;
    static struct { uint32_t obj; int weap, sh, seen; float pos[3], vel[3]; } trk[16]; static int ntrk;
    *nargs = 0;
    if (!(tick - next >= 0 || next - tick > 3000)) return 0;
    next = tick + 150;
    uint32_t ui = *(uint32_t *)(uintptr_t)(o2 + 0x996a4), pan = *(uint32_t *)(uintptr_t)(o2 + 0x121380);
    if (!gp_ok(ui) || !gp_ok(pan)) { g_worf_tgt = 0; return 0; }
    uint32_t ent = *(uint32_t *)(uintptr_t)(pan + 0xc);
    int deleg = gp_ok(ent) && *(uint8_t *)(uintptr_t)(ui + 0x75) && *(uint8_t *)(uintptr_t)(o2 + 0x120d95);
    SHIPST me; ship_stat(ent, &me);
    {   /* diagnostics, every ~10 s: each weapon/shield record of the Enterprise (name, charge, capacity, design), so the
         * phaser banks and their arcs can be read off, and the game's frame count over that time (shield recharge per tick
         * against frames per tick: if the recharge follows the frames, the uncapped frame rate speeds it up) */
        static int32_t lt; static unsigned lf;
        if (tick - lt >= 3000 || lt - tick > 3000) {
            uint32_t so = *(uint32_t *)(uintptr_t)(ent + 0x564), arr = gp_ok(so) ? *(uint32_t *)(uintptr_t)(so + 0x20) : 0; int n = gp_ok(so) ? *(int32_t *)(uintptr_t)(so + 0x24) : 0;
            LOG("systems at tick %d (%u frames in %d ticks):", tick, g_wide_frames - lf, tick - lt);
            for (int i = 0; gp_ok(arr) && i < n && i < 40; i++) { const uint8_t *r = (const uint8_t *)(uintptr_t)(arr + i * 0x9c);
                LOG(" [%d %.24s %d/%d/%d]", i, (const char *)r, *(const int32_t *)(r + 0x30), *(const int32_t *)(r + 0x34), *(const int32_t *)(r + 0x38)); }
            LOG("\n"); lt = tick; lf = g_wide_frames;
        }
    }
    { static int our_w = -1; if (our_w >= 0 && me.weap < our_w - 2) LOG("fire: Enterprise fired (weapons %d -> %d) at %08x, tick %d\n", our_w, me.weap, *(uint32_t *)(uintptr_t)(ent + 0x548), tick); our_w = me.weap; }
    int hit = our_last && me.cur < our_last - 5; our_last = me.cur;
    /* the ships: who is attacking us */
    int cnt = *(int32_t *)(uintptr_t)pan; if (cnt < 0 || cnt > 16) cnt = 0;
    uint32_t hs[16]; int nh = 0; static uint32_t hostile_seen[16]; static int nseen; static uint32_t attacker; int att_ok = 0;   /* attacker: the first that fired at us */
    int naim = 0;                                               /* armed ships aiming at us: a hit is blamed only on a lone one */
    for (int i = 0; i < cnt; i++) { uint32_t s = *(uint32_t *)(uintptr_t)(pan + 0x10 + 4 * i);
        if (gp_ok(s) && s != ent && !*(int32_t *)(uintptr_t)(s + 0x24) && *(uint32_t *)(uintptr_t)(s + 0x548) == ent) naim++; }
    for (int i = 0; i < cnt; i++) {
        uint32_t s = *(uint32_t *)(uintptr_t)(pan + 0x10 + 4 * i);
        if (!gp_ok(s) || s == ent || *(int32_t *)(uintptr_t)(s + 0x24)) continue;
        SHIPST st; ship_stat(s, &st);
        int k = -1; for (int j = 0; j < ntrk; j++) if (trk[j].obj == s) k = j;
        const float *p = (const float *)(uintptr_t)(s + 0x12c);
        int fired = k >= 0 && st.weap < trk[k].weap - 2;
        if (fired) LOG("fire: ship %08x fired (weapons %d -> %d) at %08x%s, tick %d\n", s, trk[k].weap, st.weap,
                       *(uint32_t *)(uintptr_t)(s + 0x548), *(uint32_t *)(uintptr_t)(s + 0x548) == ent ? " (us)" : "", tick);
        float vel[3] = {0};
        if (k >= 0) for (int a = 0; a < 3; a++) vel[a] = p[a] - trk[k].pos[a];
        int was = 0; for (int j = 0; j < nseen; j++) was |= hostile_seen[j] == s;
        /* attacking: armed, aiming at us, and firing (or our shields dropping with no other ship aiming at us); a disarmed
         * ship drops out */
        /* A hit is blamed on a lone aimer only when it is close (phaser range): a shuttle drifting at us from far away while
         * someone else shoots is not hostile. A ship already flagged stays so only while it still aims at us. */
        int aims = *(uint32_t *)(uintptr_t)(s + 0x548) == ent;
        float dd[3] = { p[0] - ((const float *)(uintptr_t)(ent + 0x12c))[0], p[1] - ((const float *)(uintptr_t)(ent + 0x12c))[1], p[2] - ((const float *)(uintptr_t)(ent + 0x12c))[2] };
        int closeby = sqrtf(dd[0] * dd[0] + dd[1] * dd[1] + dd[2] * dd[2]) < 6500.0f;
        if (s == attacker && aims && st.wcap > 0) att_ok = 1;
        if (fired && aims && !attacker) { attacker = s; att_ok = 1; }
        if (st.wcap > 0 && ((was && aims) || (aims && (fired || (hit && naim == 1 && closeby))))) {
            if (!was) LOG("hostile: %08x flagged (%s)\n", s, fired ? "its weapons fired" : "blamed for a hit");
            hs[nh++] = s;
        }
        if (k < 0 && ntrk < 16) k = ntrk++;
        if (k >= 0) { trk[k].obj = s; if (trk[k].seen && st.cur < trk[k].sh - 5) LOG("damage: ship %08x shields %d -> %d, tick %d\n", s, trk[k].sh, st.cur, tick); trk[k].weap = st.weap; trk[k].sh = st.cur; trk[k].seen = 1; if (vel[0] || vel[1] || vel[2]) memcpy(trk[k].vel, vel, sizeof vel); memcpy(trk[k].pos, p, 12); }
    }
    if (!att_ok) attacker = 0;                                  /* gone, disarmed or after someone else: the next one to fire */
    memcpy(hostile_seen, hs, nh * 4); nseen = nh;               /* (a ship that left or was destroyed drops out) */
    memcpy(g_hostile, hs, nh * 4); g_nhostile = nh;
    g_worf_on = deleg;
    if (getenv("STTNG_HOST_ENTDUMP")) { static int once; if (!once++) { LOG("entdump:"); for (int o = 0x170; o < 0x1d0; o += 4) LOG(" %x=%g/%08x", o, *(float *)(uintptr_t)(ent + o), *(uint32_t *)(uintptr_t)(ent + o)); LOG("\n"); } }
    {   /* testing: STTNG_HOST_KILLAT=ms has the game destroy the first hostile ship (obj1+0x6b1c7(ship)) that long after the first call */
        static DWORD t0; static int done; const char *ka = getenv("STTNG_HOST_KILLAT");
        if (ka && !done) { if (!t0) t0 = GetTickCount(); if (GetTickCount() - t0 > (DWORD)atoi(ka) && g_nhostile) { done = 1; LOG("test: %d hostile ships, destroying %08x\n", g_nhostile, g_hostile[0]); args[0] = g_hostile[0]; *nargs = 1; return g_obj[0].base + 0x6b1c7; } } 
        static DWORD tw; static int wdone; const char *wa = getenv("STTNG_HOST_WARPAT");   /* the script's "engage warp" */
        if (wa && !wdone) { if (!tw) tw = GetTickCount(); if (GetTickCount() - tw > (DWORD)atoi(wa) && !*(int32_t *)(uintptr_t)(g_obj[1].base + 0x120dc0)) {
            uint32_t pn = *(uint32_t *)(uintptr_t)(g_obj[1].base + 0x121380); wdone = 1; LOG("test: engage warp\n");
            args[0] = *(uint32_t *)(uintptr_t)(pn + 0xc); *nargs = 1; return g_obj[0].base + 0x7ef28; } }
        static DWORD td; static int ddone; const char *da = getenv("STTNG_HOST_DOOMAT");   /* the first hostile ship starts its self-destruct (as obj1+0x65bdc) */
        if (da && !ddone) { if (!td) td = GetTickCount(); if (GetTickCount() - td > (DWORD)atoi(da) && g_nhostile) { ddone = 1; LOG("test: self-destruct of %08x started\n", g_hostile[0]); *(int32_t *)(uintptr_t)(g_hostile[0] + 0x7a8) = tick + (getenv("STTNG_HOST_DOOMLEFT") ? atoi(getenv("STTNG_HOST_DOOMLEFT")) : 0x16bc); } }
        static DWORD tb; static int bdone; const char *ba = getenv("STTNG_HOST_BOOMAT");   /* the same, but only the explosion (obj1+0x6a6e0(ship)) */
        if (ba && !bdone) { if (!tb) tb = GetTickCount(); if (GetTickCount() - tb > (DWORD)atoi(ba) && g_nhostile) { bdone = 1; LOG("test: exploding %08x\n", g_hostile[0]); args[0] = g_hostile[0]; *nargs = 1; return g_obj[0].base + 0x6a6e0; } } }
    if (!deleg) { worf_release(ent); g_worf_tgt = 0; g_worf_msg[0] = 0; mode = 0; g_seen_ok = 0; g_worf_mode = 0; return 0; }
    /* the target: the one the captain picks in the list. None picked: the first ship that fired at us (seen firing, not merely
     * blamed for a hit), unless the captain chose NO TARGET. Destroyed: back to none. */
    uint32_t T = 0, capt = g_capt_tgt; const float *E = (const float *)(uintptr_t)(ent + 0x12c);
    /* The Enterprise's target (+0x548, what the list highlights) is kept at the captain's: the game picks one by itself when
     * a fight starts, and that must not send Worf in. A change just after a click in the game's own screen is the captain's. */
    {   uint32_t cur = *(uint32_t *)(uintptr_t)(ent + 0x548);
        if (cur != capt) {
            int live = 0; for (int i = 0; i < cnt; i++) { uint32_t s = *(uint32_t *)(uintptr_t)(pan + 0x10 + 4 * i); if (s == cur && s != ent && !*(int32_t *)(uintptr_t)(s + 0x24)) live = 1; }
            if (live && g_seen_ok && cur != g_seen_tgt && GetTickCount() - g_game_click < 1500) { g_capt_tgt = capt = cur; LOG("worf: the captain picked %08x in the game's screen\n", cur); }
            else *(uint32_t *)(uintptr_t)(ent + 0x548) = capt;
        }
        g_seen_tgt = *(uint32_t *)(uintptr_t)(ent + 0x548); g_seen_ok = 1; }
    if (capt) { int alive = 0; for (int i = 0; i < cnt; i++) { uint32_t s = *(uint32_t *)(uintptr_t)(pan + 0x10 + 4 * i); if (s == capt && !*(int32_t *)(uintptr_t)(s + 0x24)) alive = 1; }
                if (alive) T = capt; else { g_capt_tgt = capt = 0; *(uint32_t *)(uintptr_t)(ent + 0x548) = 0; LOG("worf: the target is gone; standing by\n"); } }
    if (!T && attacker && !g_capt_none) { T = g_capt_tgt = attacker; LOG("worf: no target: taking %08x, the first to fire at us\n", T); }
    g_worf_tgt = T;
    {   /* A ship under 20% strength sets its self-destruct (+0x7a8 = the tick it goes off, 20 s on) and the blast does heavy damage to
         * the ship it was fighting, out to 22500. The game's captain AI only warps away in the last 5 s. Worf leaves at once, straight
         * away from it at full impulse, whatever his orders, and warps (obj1+0x7e8c1) 3 s before the end only if the speed
         * he is really making won't take him clear. (The AI's own jump is refused meanwhile, see veh.) */
        static int BLAST; if (!BLAST) { const char *b = getenv("STTNG_HOST_BLAST"); BLAST = b ? atoi(b) : 22500; }   /* (testing: another radius) */
        static uint32_t dm_was, jumped; static float dist_was; static int32_t t_was;
        uint32_t dm = 0; float dist = 0;
        for (int i = 0; i < cnt; i++) {
            uint32_t s = *(uint32_t *)(uintptr_t)(pan + 0x10 + 4 * i);
            if (!gp_ok(s) || s == ent || *(int32_t *)(uintptr_t)(s + 0x24) || !*(int32_t *)(uintptr_t)(s + 0x7a8) || (s != T && *(uint32_t *)(uintptr_t)(s + 0x548) != ent)) continue;
            const float *q = (const float *)(uintptr_t)(s + 0x12c); float v[3] = { q[0] - E[0], q[1] - E[1], q[2] - E[2] }, l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (!dm || l < dist) { dm = s; dist = l; } }
        if (dm) {
            const float *q = (const float *)(uintptr_t)(dm + 0x12c); float aw[3] = { E[0] - q[0], E[1] - q[1], E[2] - q[2] }; v_norm(aw);
            int left = *(int32_t *)(uintptr_t)(dm + 0x7a8) - tick; if (left < 0) left = 0;
            float top = *(float *)(uintptr_t)(ent + 0x1a8); if (!(top > 100.0f && top < 1040.0f)) top = 900.0f;
            float rate = dm == dm_was && tick > t_was && tick - t_was < 2000 ? (dist - dist_was) / (tick - t_was) : 0;    /* opening speed, per tick */
            if (dm != dm_was) { jumped = 0; LOG("worf: %08x has set its self-destruct, %d ticks left, range %.0f: flying clear\n", dm, left, dist); }
            dm_was = dm; dist_was = dist; t_was = tick;
            { static int32_t lg; if (tick - lg > 900 || lg > tick) { lg = tick; LOG("worf: flying clear, %d ticks left, range %.0f\n", left, dist); } }
            worf_grab(ent);
            for (int a = 0; a < 3; a++) ((float *)(uintptr_t)(ent + 0x1b8))[a] = E[a] + aw[a] * 8000.0f;
            *(uint8_t *)(uintptr_t)(ent + 0x1c4) = 1; *(float *)(uintptr_t)(ent + 0x190) = top * 0.9f;
            mode = 2; g_worf_mode = 2; g_doom_t = GetTickCount() | 1;
            snprintf(g_worf_msg, sizeof g_worf_msg, "TARGET HAS SET SELF DESTRUCT: TAKING EVASIVE ACTION");
            if (left < 900 && jumped != dm) {
                float at = dist + (rate > 0 ? rate * left : 0);
                if (at < BLAST + 200) { jumped = dm; LOG("worf: %d ticks left, range %.0f, %.0f at the blast: too close, warping clear\n", left, dist, at);
                    args[0] = ent; *nargs = 1; return g_obj[0].base + 0x7e8c1; }
                static uint32_t said; if (said != dm) { said = dm; LOG("worf: %d ticks left, range %.0f, %.0f at the blast: clear without warp\n", left, dist, at); } }
            return 0;
        }
        dm_was = 0; }
    if (!T) { worf_release(ent); mode = 0; g_worf_mode = 0; snprintf(g_worf_msg, sizeof g_worf_msg, "WORF: STANDING BY"); return 0; }
    *(uint32_t *)(uintptr_t)(ent + 0x548) = T;
    worf_grab(ent);
    SHIPST them; ship_stat(T, &them);
    /* A cloaked target (the game's own test, obj1+0x7ac6f: state +0x110 == 0x4000, kind (+0x15 >> 24) != 2, flag +0x29 & 0x20)
     * can't be fired at: the phaser routine obj1+0x7743d returns at once, and a torpedo goes off blind (one hit the shuttle).
     * Worf holds fire until it decloaks. */
    int cloaked = *(uint32_t *)(uintptr_t)(T + 0x110) == 0x4000 && (*(int32_t *)(uintptr_t)(T + 0x15) >> 24) != 2 &&
                  (*(uint8_t *)(uintptr_t)(T + 0x29) & 0x20);
    {   static int was_cloaked; if (cloaked != was_cloaked) { LOG("worf: target %08x %s\n", T, cloaked ? "CLOAKED: holding fire" : "decloaked"); was_cloaked = cloaked; } }
    const float *P = (const float *)(uintptr_t)(T + 0x12c);
    float to[3] = { P[0] - E[0], P[1] - E[1], P[2] - E[2] }; float d = sqrtf(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
    uint32_t blk = torp_block(pan, cnt, ent, T, E, P);
    {   static uint32_t was_blk; if (blk != was_blk) { if (blk) LOG("worf: ship %08x near the line of fire: holding torpedoes\n", blk); else LOG("worf: line of fire clear\n"); was_blk = blk; } }
    /* our weakest section, and whether it is a fore one */
    int weak = 100, weakfore = 100; for (int i = 0; i < me.nsec; i++) { if (me.sec[i] < weak) weak = me.sec[i]; if (strstr(me.secn[i], "fore") && me.sec[i] < weakfore) weakfore = me.sec[i]; }
    /* EVADE when the shields are under 30%, until they are back over 60%. (A nearly gone fore section used to start it too:
     * with the rest fine the way out came at once and he flipped between ATTACK and EVADE every half second, and waiting
     * for that section instead kept him running all fight, as a section does not recover.) */
    if (mode == 2 ? me.tot < 60 : me.tot < 30) mode = 2; else mode = 1;
    if (mode == 1) {   /* AUTO: a fore torpedo tube at 80% with a clear line: face the target and fire everything that is ready */
        int tc, td; sys_sum(ent, "fore torpedo", NULL, &tc, &td);
        if (td > 0 && tc * 100 >= td * 80 && !cloaked && !blk && d < 9000.0f) mode = 3;
    }
    if (g_tactic_force) mode = g_tactic_force;                 /* the captain's order */
    g_worf_mode = mode;
    (void)weakfore;
    float *dst = (float *)(uintptr_t)(ent + 0x1b8); float *spd = (float *)(uintptr_t)(ent + 0x190);
    /* the ship's own top impulse speed is at ent+0x1a8 (997 for the Enterprise; warp is above ~1050). 999 was past it. */
    float vmax = *(float *)(uintptr_t)(ent + 0x1a8); if (!(vmax > 100.0f && vmax < 1040.0f)) vmax = 900.0f; vmax *= 0.9f;
    const char *who = g_tactic_force ? " (ORDERED)" : "";
    uint32_t fn = 0;
    if (mode == 2) {                                            /* EVADE: away from the target */
        /* EVADE is for getting out of range: full speed straight away until the target is beyond its weapons (phaser range
         * 11250, plus a margin), then just hold the distance (a crawl away) instead of running on for ever */
        enum { EVADE_RANGE = 12500 };
        float aw[3] = { -to[0], -to[1], -to[2] }; v_norm(aw);
        int clear = d >= EVADE_RANGE;
        for (int a = 0; a < 3; a++) dst[a] = E[a] + aw[a] * (clear ? 1000.0f : 8000.0f);
        *(uint8_t *)(uintptr_t)(ent + 0x1c4) = 1; *spd = clear ? 40.0f : vmax;
        if (clear) snprintf(g_worf_msg, sizeof g_worf_msg, "WORF: EVADING, OUT OF RANGE, SHIELDS %d%%%s", me.tot, who);
        else snprintf(g_worf_msg, sizeof g_worf_msg, "WORF: EVADING, RANGE %.0f OF %d, SHIELDS %d%%%s", d, (int)EVADE_RANGE, me.tot, who);
        if (!cloaked && !blk && d < 7000 && tick - last_tp > 900) { last_tp = tick; fn = g_obj[0].base + 0x75e1a; args[0] = ent; args[1] = 0; args[2] = 0; *nargs = 3; }
        return fn;
    }
    if (mode == 3) {                                            /* FACE TARGET: bow to the target, then everything that is ready */
        float tu3[3] = { to[0], to[1], to[2] }; v_norm(tu3);
        int tc, td, pc, pd; sys_sum(ent, "fore torpedo", NULL, &tc, &td); sys_sum(ent, "fore phaser", NULL, &pc, &pd);
        int tube = td > 0 && tc * 100 >= td * 80 && !cloaked && !blk;
        int fore_ok = pd > 0 && pc * 100 >= pd * 80;
        float rr = tube ? 2000.0f : g_range_close ? RANGE_CLOSE : RANGE_OPTIMAL;   /* a torpedo flies about 0.9 of its range: close in */
        for (int a = 0; a < 3; a++) dst[a] = E[a] + tu3[a] * 3000.0f;
        *(uint8_t *)(uintptr_t)(ent + 0x1c4) = 1; *spd = d > rr + 2500 ? 600.0f : d < rr - 1500 ? 30.0f : 120.0f;
        const float *om = (const float *)(uintptr_t)(ent + 0x64);       /* orientation: row 1 is the bow */
        int aligned = om[3] * tu3[0] + om[4] * tu3[1] + om[5] * tu3[2] > 0.97f;
        if (cloaked) snprintf(g_worf_msg, sizeof g_worf_msg, "WORF: TARGET CLOAKED, FACING%s", who);
        else snprintf(g_worf_msg, sizeof g_worf_msg, aligned ? "WORF: FACING TARGET, FIRING%s" : "WORF: TURNING TO FACE TARGET%s", who);
        if (aligned && !cloaked) {
            if (tube && d < 2800.0f && tick - last_tp > 300) {
                LOG("worf: facing the target, firing a torpedo, range %.0f, target shields %d%%\n", d, them.tot);
                last_tp = tick; fn = g_obj[0].base + 0x75e1a; args[0] = ent; args[1] = 0; args[2] = 0; *nargs = 3; }
            else if (fore_ok && d < 9000.0f && tick - last_ph > 300) {
                LOG("worf: facing the target, firing phasers, range %.0f, target shields %d%%\n", d, them.tot);
                last_ph = tick; fn = g_obj[0].base + 0x7743d; args[0] = ent; *nargs = 1; }
        }
        return fn;
    }
    /* ATTACK, turning to bring each side to bear in turn. The Enterprise's phaser arrays are Fore (125), Dorsal and Ventral
     * (90 each), Aft, Port and Starboard (50 each); its shields are in eight sections. Steering straight at the target kept
     * the same side towards it the whole fight: in the log only the Fore and Ventral arrays ever fired (Dorsal never) and
     * the Warbird's hits all landed on the Ventral fore shield (800 to 0, then through to the systems) while the other seven
     * sections stayed full. So each half second Worf scores the four sides (FORE, PORT, STARBOARD, AFT; with the target above
     * or below, the Dorsal or Ventral array and shields count for every side): the charge of the arrays that bear from that
     * side and the strength of the shields on it, sticks with his side for a while, and leaves it at once when its shields
     * fail. He steers so that side faces the target (the heading at right angles to it for PORT/STARBOARD, away for AFT)
     * while holding the chosen range, and fires when the side is round and its arrays are charged. */
    enum { F_FORE, F_PORT, F_STBD, F_AFT };
    static const char *fname[4] = { "FORE", "PORT", "STARBOARD", "AFT" };
    static int face = F_FORE, face_since; static float Eprev[3]; static int have_prev;
    float rng = g_range_close ? RANGE_CLOSE : RANGE_OPTIMAL;
    float tu[3] = { to[0], to[1], to[2] }; v_norm(tu);
    int up = tu[2] > 0.15f, down = tu[2] < -0.15f;                     /* target above / below us */
    const char *vert = up ? "dorsal" : down ? "ventral" : NULL;
    int bank_c[4], bank_d[4], sh_c[4], sh_d[4];
    for (int f = 0; f < 4; f++) {
        int c, dd; bank_c[f] = bank_d[f] = sh_c[f] = sh_d[f] = 0;
        static const char *bank_w[4] = { "fore phaser", "port phaser", "starboard phaser", "aft phaser" };
        sys_sum(ent, bank_w[f], NULL, &c, &dd); bank_c[f] += c; bank_d[f] += dd;
        if (vert) { char w[32]; snprintf(w, sizeof w, "%s phaser", vert); sys_sum(ent, w, NULL, &c, &dd); bank_c[f] += c; bank_d[f] += dd; }
        if (f == F_FORE) { sys_sum(ent, vert ? vert : "fore", vert ? "fore shield" : "shield", &c, &dd); sh_c[f] += c; sh_d[f] += dd; }
        if (f == F_AFT) { sys_sum(ent, vert ? vert : "aft", vert ? "aft shield" : "shield", &c, &dd); sh_c[f] += c; sh_d[f] += dd;
                          sys_sum(ent, "engineering hull shield", NULL, &c, &dd); sh_c[f] += c; sh_d[f] += dd; }
        if (f == F_PORT || f == F_STBD) { sys_sum(ent, f == F_PORT ? "nacelle port shield" : "nacelle starboard shield", NULL, &c, &dd); sh_c[f] += c; sh_d[f] += dd;
                                          sys_sum(ent, "lateral shield", NULL, &c, &dd); sh_c[f] += c; sh_d[f] += dd; }
    }
    /* Strafing runs. Tried first: any side with charged arrays turned to the target and fired. But the game only ever
     * fired with the bow towards the target (a test fight: dozens of calls broadside or stern-on with those arrays full,
     * none used any charge), so: FORE to fire, once the Fore array is charged and the fore shields hold; between volleys,
     * while it recharges, the side whose shields are strongest is turned to the target instead. */
    /* Torpedoes come first: a tube at 80% or more with a clear line turns the ship to bring that tube to bear (Fore, or
     * Aft with the stern to the target) before anything else is considered. Phasers fire meanwhile, in any facing, from any
     * array that is charged to 80%: the game itself picks the mounts whose arc holds the target (a call with none in arc
     * uses no charge), so this costs nothing but a call. */
    int tf_c, tf_d, ta_c, ta_d;
    sys_sum(ent, "fore torpedo", NULL, &tf_c, &tf_d); sys_sum(ent, "aft torpedo", NULL, &ta_c, &ta_d);
    int fore_torp = tf_d > 0 && tf_c * 100 >= tf_d * 80 && !cloaked && !blk && d < 9000;
    int aft_torp = ta_d > 0 && ta_c * 100 >= ta_d * 80 && !cloaked && !blk && d < 9000;
    /* Why torpedoes miss: the launch (obj1+0x75e1a) gives the torpedo a life of range*0.5 game ticks (+0x14, at launch) and a
     * speed of about 525 (ship speed - 525 if over 1050); with 291.3 ticks to the second it flies 525 * range * 0.5 / 291.3 =
     * 0.9 * range, so it dies about 10% short of a target that holds still (500 short at 5000, 780 at 7800) and a target that
     * moves away is out of reach. In the log every torpedo fired from 5400-7800 did nothing. So with a tube ready Worf closes
     * to 2000 and fires inside 2800. */
    if ((fore_torp || aft_torp) && rng > 2000.0f) rng = 2000.0f;
    /* Phasers: the game's routine fires every array whose arc holds the target, whatever its charge (the log: calls made
     * because one array was ready drained the others to a few points and sent weak shots). So Worf calls it only when
     * nothing in range of firing can be weak: every array at 80% or more, or the array he is facing with (Fore, or Aft with
     * the stern round) at 80% while the ship is round to it. */
    int arr_ready = 0, arr_part = 0, arr_all = 1, fore_arr = 0, aft_arr = 0;
    {   static const char *an[6] = { "fore phaser", "aft phaser", "port phaser", "starboard phaser", "dorsal phaser", "ventral phaser" };
        for (int i = 0; i < 6; i++) { int c, dd; sys_sum(ent, an[i], NULL, &c, &dd);
            int ok = dd > 0 && c * 100 >= dd * 80;
            if (ok) arr_ready++; else if (dd > 0 && c * 100 >= dd * 30) arr_part++;
            if (dd > 0 && !ok) arr_all = 0;
            if (i == 0) fore_arr = ok; if (i == 1) aft_arr = ok; } }
    int score[4], best = face;
    int fore_ready = bank_d[F_FORE] > 0 && bank_c[F_FORE] * 100 >= bank_d[F_FORE] * 75;
    for (int f = 0; f < 4; f++) {
        int shp = sh_d[f] ? sh_c[f] * 100 / sh_d[f] : 0;
        score[f] = shp;
        if (f == F_FORE) score[f] = (fore_ready || them.tot < 10) && shp >= 30 && !cloaked ? 1000 : shp - 40;
    }
    /* (no turn to stern-on for the aft tube: with the stern to the target Worf flies away from it, and that looks like evading) */
    { int fsh = sh_d[F_FORE] ? sh_c[F_FORE] * 100 / sh_d[F_FORE] : 0; if (fsh >= 30) score[F_AFT] = 0; }   /* AFT only as a refuge from a failing fore shield */
    if (fore_torp) score[F_FORE] = 3000;
    {   int cur_sh = sh_d[face] ? sh_c[face] * 100 / sh_d[face] : 0;
        for (int f = 0; f < 4; f++) if (score[f] > score[best]) best = f;
        int held = tick - face_since;
        if (best != face && (score[best] >= 2500 || best == F_FORE || face == F_FORE && last_ph > face_since || cur_sh < 30 || (held > 1500 && score[best] > score[face] + 15))) {
            LOG("worf: turning %s -> %s (scores fore %d port %d stbd %d aft %d; %s shields %d%%)\n", fname[face], fname[best],
                score[0], score[1], score[2], score[3], fname[face], cur_sh);
            face = best; face_since = tick;
        }
    }
    /* the heading that puts the chosen side towards the target, bent in or out to hold the range */
    float h[3];
    if (face == F_FORE) { h[0] = tu[0]; h[1] = tu[1]; h[2] = tu[2]; }
    else if (face == F_AFT) { h[0] = -tu[0]; h[1] = -tu[1]; h[2] = -tu[2]; }
    else if (face == F_STBD) { h[0] = -tu[1]; h[1] = tu[0]; h[2] = 0; }   /* starboard of h is (h1, -h0): the target */
    else { h[0] = tu[1]; h[1] = -tu[0]; h[2] = 0; }
    v_norm(h);
    float bend = (d - rng) / 2500.0f; if (bend > 0.8f) bend = 0.8f; if (bend < -0.8f) bend = -0.8f;
    if (face != F_FORE && face != F_AFT) for (int a = 0; a < 3; a++) h[a] += tu[a] * bend;
    else if (face == F_AFT && d > rng + 1500) for (int a = 0; a < 3; a++) h[a] += tu[a] * 1.5f;   /* AFT but too far: close in first */
    v_norm(h);
    for (int a = 0; a < 3; a++) dst[a] = E[a] + h[a] * 3000.0f;
    *(uint8_t *)(uintptr_t)(ent + 0x1c4) = 1;
    *spd = d > rng + 3000 ? vmax : 400.0f;
    /* round yet? our own movement over the last half second against the heading wanted */
    int round = 0;
    if (have_prev) { float mv[3] = { E[0] - Eprev[0], E[1] - Eprev[1], E[2] - Eprev[2] };
                     if (mv[0] * mv[0] + mv[1] * mv[1] + mv[2] * mv[2] > 1.0f) { v_norm(mv); round = mv[0] * h[0] + mv[1] * h[1] + mv[2] * h[2] > 0.8f; } }
    memcpy(Eprev, E, 12); have_prev = 1;
    snprintf(g_worf_msg, sizeof g_worf_msg, "WORF: ATTACKING, %s TO TARGET%s", fname[face], who);
    if (cloaked) snprintf(g_worf_msg, sizeof g_worf_msg, "WORF: TARGET CLOAKED%s", who);
    /* fire when round and the arrays on this side are charged (75%), or to finish a target whose shields are nearly gone */
    int torp_go = round && d < 2800.0f && tick - last_tp > 300 && ((face == F_FORE && fore_torp) || (face == F_AFT && aft_torp));
    if (torp_go) {
        LOG("worf: firing a torpedo, %s tube (%d/%d), range %.0f, target shields %d%%\n", fname[face], face == F_FORE ? tf_c : ta_c, face == F_FORE ? tf_d : ta_d, d, them.tot);
        last_tp = tick; fn = g_obj[0].base + 0x75e1a; args[0] = ent; args[1] = 0; args[2] = 0; *nargs = 3; }
    else if (!cloaked && (arr_all || (round && ((face == F_FORE && fore_arr) || (face == F_AFT && aft_arr))) || (them.tot < 10 && arr_part && round)) &&
             d < 9000 && tick - last_ph > 300) {
        LOG("worf: firing phasers, %s to target (%d arrays charged), range %.0f, target shields %d%%\n", fname[face], arr_ready, d, them.tot);
        last_ph = tick; fn = g_obj[0].base + 0x7743d; args[0] = ent; *nargs = 1; }
    return fn;
}
/* Reads from the game's memory by the display thread: the game may free or move a DPMI block at any moment, so these go
 * through ReadProcessMemory, which fails instead of faulting. */
static int sread(uint32_t a, void *dst, uint32_t n)
{
    SIZE_T got = 0; return ReadProcessMemory(GetCurrentProcess(), (const void *)(uintptr_t)a, dst, n, &got) && got == n;
}
static uint32_t sread32(uint32_t a) { uint32_t v = 0; return sread(a, &v, 4) ? v : 0; }
static uint32_t targets_current(void)
{
    if (!g_tl_ent || sread32(g_tl_ent + 0x14) != g_tl_ent_text) return 0;
    return sread32(g_tl_ent + 0x548);
}
static void targets_select(int r)         /* row r of the list: 0 NO TARGET, k ship k-1; the captain's target, Worf fights it */
{
    if (r < 0 || r > g_tl_n || !g_tl_ent || sread32(g_tl_ent + 0x14) != g_tl_ent_text) return;
    uint32_t v = 0;
    if (r > 0) { const TGT *t = &g_tl[r - 1]; if (sread32(t->obj + 0x14) != t->text || t->dead) return; v = t->obj; }
    LOG("target list: Enterprise target %08x -> %08x (%s)\n", targets_current(), v, r ? g_tl[r - 1].name : "NO TARGET");
    g_capt_tgt = v; g_capt_none = !v;
    SIZE_T put; WriteProcessMemory(GetCurrentProcess(), (void *)(uintptr_t)(g_tl_ent + 0x548), &v, 4, &put);
}
static void targets_scan(void)
{
    uint32_t cand[48], ctext[48], ctg[48]; char cstr[48][48]; int nc = 0, ent = -1;
    static uint8_t win[0x1000 + 0x550];
    for (uint32_t pg = 0x30000000u; pg < g_dpmi_next && nc < 48; pg += 0x1000) {
        uint32_t len = sizeof win;                                  /* the page and what objects starting in it reach */
        if (!sread(pg, win, len)) { len = 0x1000; if (!sread(pg, win, len)) continue; }
        for (uint32_t o = 0; o + 0x54c <= len && nc < 48; o += 4) {
            uint32_t a = pg + o, t = *(uint32_t *)(win + o + 0x14);
            if (t < 0x30000001u || t >= g_dpmi_next - 64 || (t >= a && t < a + 0x54c)) continue;
            char sb[49]; if (!sread(t - 1, sb, 48)) continue; sb[48] = 0;
            const char *s = sb + 1;
            if (sb[0] != 0 || s[0] < 'A' || s[0] > 'Z') continue;
            int isent = !strncmp(s, g_ent_prefix, sizeof g_ent_prefix - 1);
            if (!isent && !strstr(s, "\\n")) continue;
            if (isent && ent < 0) ent = nc;
            ctext[nc] = t; ctg[nc] = *(uint32_t *)(win + o + 0x548); memcpy(cstr[nc], s, 47); cstr[nc][47] = 0; cand[nc++] = a;
        }
    }
    TGT tl[10]; int n = 0;
    if (ent >= 0) for (int i = 0; i < nc && n < 10; i++) {
        if (i == ent) continue;
        uint32_t tg = ctg[i]; int ok = tg == 0;
        for (int j = 0; j < nc && !ok; j++) ok = tg == cand[j];
        if (!ok) continue;
        if (!strncmp(cstr[i], g_ent_prefix, sizeof g_ent_prefix - 1)) continue;
        TGT *e = &tl[n++]; e->obj = cand[i]; e->text = ctext[i]; e->dead = sread32(cand[i] + 0x24) != 0;
        const char *s = cstr[i]; int k = 0;
        while (k < 39 && s[k] && s[k] != '\\' && s[k] != '.' && s[k] != '\n') { e->name[k] = s[k]; k++; }
        e->name[k] = 0; char *c = strstr(e->name, " class ship"); if (c) *c = 0;
    }
    for (int i = 0; i < n; i++) {                       /* number ships of the same kind */
        int same = 0, idx = 0; for (int j = 0; j < n; j++) if (!strcmp(tl[i].name, tl[j].name)) { same++; if (j < i) idx++; }
        if (same > 1 && strlen(tl[i].name) < 34) { char b[8]; snprintf(b, sizeof b, " %d", idx + 1); strcat(tl[i].name, b); }
    }
    int changed = n != g_tl_n || (ent >= 0 ? cand[ent] : 0) != g_tl_ent;
    for (int i = 0; i < n && !changed; i++) changed = tl[i].obj != g_tl[i].obj;
    for (int i = 0; i < n; i++) for (int j = 0; j < g_tl_n; j++)
        if (tl[i].obj == g_tl[j].obj && tl[i].dead != g_tl[j].dead) LOG("target list: %s (%08x) %s, +0x24 = %08x\n", tl[i].name, tl[i].obj, tl[i].dead ? "destroyed" : "back", sread32(tl[i].obj + 0x24));
    memcpy(g_tl, tl, sizeof tl); g_tl_ent = ent >= 0 ? cand[ent] : 0; g_tl_ent_text = ent >= 0 ? ctext[ent] : 0; g_tl_n = n;
    if (changed) { LOG("target list: Enterprise %08x, %d other ships", g_tl_ent, n); for (int i = 0; i < n; i++) LOG(", %08x %s", tl[i].obj, tl[i].name); LOG("\n"); }
}
static void targets_draw(uint32_t *px)
{
    static HDC dc; static uint32_t *bits; static HFONT fh, fr;
    enum { H = 20 + 11 * 17 + 4 };
    if (!dc) {
        BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = TL_W; bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        dc = CreateCompatibleDC(NULL); SelectObject(dc, CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0));
        fh = menu_font(17, FW_SEMIBOLD, 0); fr = menu_font(15, FW_NORMAL, 0);
    }
    int h = tl_h(); uint32_t cur = targets_current(); static HFONT fw; if (!fw) fw = menu_font(12, FW_SEMIBOLD, 0);
    COLORREF blue = RGB(28, 117, 186), lit = RGB(150, 210, 255);
    { RECT all = { 0, 0, TL_W, h }; HBRUSH k = CreateSolidBrush(RGB(0, 0, 0)); FillRect(dc, &all, k); DeleteObject(k); }
    menu_round(dc, 0, 0, TL_W, h, 12, RGB(0, 0, 0), blue);
    menu_round(dc, 0, 0, TL_W, TL_HEAD, 12, blue, blue);
    { RECT q = { 0, TL_HEAD - 8, TL_W, TL_HEAD }; HBRUSH b = CreateSolidBrush(blue); FillRect(dc, &q, b); DeleteObject(b); }
    { RECT t = { 10, 0, TL_W - 8, TL_HEAD }; menu_text(dc, fh, "TARGETS", t, RGB(0, 0, 0), DT_LEFT); }
    {   int y = TL_HEAD + 2, sel = !cur, hov = g_tl_hover == 0;              /* row 0: NO TARGET */
        if (sel) menu_round(dc, 4, y, TL_W - 4, y + TL_ROW - 1, 10, hov ? lit : RGB(110, 180, 240), RGB(0, 0, 0));
        RECT t = { 12, y - 1, TL_W - 8, y + TL_ROW }; menu_text(dc, fr, "NO TARGET", t, sel ? RGB(0, 0, 0) : hov ? lit : blue, DT_LEFT); }
    for (int i = 0; i < g_tl_n; i++) {
        int y = TL_HEAD + 2 + (i + 1) * TL_ROW, sel = g_tl[i].obj == cur, hov = i + 1 == g_tl_hover;
        if (sel && !g_tl[i].dead) menu_round(dc, 4, y, TL_W - 4, y + TL_ROW - 1, 10, hov ? lit : RGB(110, 180, 240), RGB(0, 0, 0));
        int hos = 0; for (int k = 0; k < g_nhostile; k++) hos |= g_hostile[k] == g_tl[i].obj;      /* attacking us: red */
        if (g_tl[i].dead) {                                     /* destroyed: grey, tagged, not pickable */
            RECT t = { 12, y - 1, TL_W - 70, y + TL_ROW }, d = { TL_W - 72, y, TL_W - 8, y + TL_ROW };
            menu_text(dc, fr, g_tl[i].name, t, RGB(90, 90, 90), DT_LEFT | DT_END_ELLIPSIS);
            menu_text(dc, fw, "DESTROYED", d, RGB(120, 120, 120), DT_RIGHT);
            continue;
        }
        RECT t = { 12, y - 1, TL_W - 8, y + TL_ROW }; menu_text(dc, fr, g_tl[i].name, t, sel ? (hos ? RGB(150, 0, 0) : RGB(0, 0, 0)) : hov ? lit : hos ? RGB(240, 70, 50) : blue, DT_LEFT | DT_END_ELLIPSIS);
        if (g_worf_tgt && g_worf_tgt == g_tl[i].obj) {          /* Worf's target: a gold marker (hollow while he evades) */
            int ev = strstr(g_worf_msg, "EVADING") != NULL, cy = y + TL_ROW / 2 - 1;
            POINT tri[3] = { { 2, cy - 5 }, { 10, cy }, { 2, cy + 5 } };
            HBRUSH gb = CreateSolidBrush(RGB(255, 200, 40)); HPEN gp = CreatePen(PS_SOLID, 1, sel ? RGB(0, 0, 0) : RGB(255, 200, 40));
            HGDIOBJ ob = SelectObject(dc, ev ? GetStockObject(NULL_BRUSH) : (HGDIOBJ)gb), op = SelectObject(dc, gp);
            Polygon(dc, tri, 3); SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(gb); DeleteObject(gp);
        }
    }
    GdiFlush();
    for (int y = 0; y < h; y++) for (int x = 0; x < TL_W; x++) px[(TL_Y0 + y) * 640 + TL_X0 + x] = bits[y * TL_W + x] & 0xFFFFFF;
}
/* Tactics buttons, in the wide tactical layout left of the game's PHASERS / BOTH / TORPEDOES buttons (picture x 320-419,
 * y 249-294, empty there), while DELEGATE is on. Top row: AUTO (Worf decides, blue), EVADE, ATTACK (the captain's order,
 * gold). Bottom row: the range Worf keeps from his target while attacking: OPTIMAL (the default) or CLOSE. The mode he is
 * actually in shows in the target list's message line. */
enum { TB_X = 316, TB_Y = 249, TB_W = 112, TB_H = 46, TB_RH = 21 };
static const struct { int x0, x1, row; } g_tb[6] = {    /* AUTO, EVADE, FACE, ATTACK, OPTIMAL, CLOSE */
    { 0, 30, 0 }, { 32, 72, 0 }, { 74, 112, 0 }, { 0, 38, 1 }, { 40, 80, 1 }, { 82, 112, 1 } };
static int tactic_shown(void) { return g_layout == 2 && g_tactical && g_worf_on && g_tl_ent; }
static int tactic_hit(int x, int y)                     /* which of the five buttons is at the picture position, -1 none */
{
    if (x < TB_X || x >= TB_X + TB_W || y < TB_Y || y >= TB_Y + TB_H) return -1;
    int lx = x - TB_X, ly = y - TB_Y, row = ly >= TB_H - TB_RH ? 1 : ly < TB_RH ? 0 : -1;
    for (int i = 0; row >= 0 && i < 6; i++) if (g_tb[i].row == row && lx >= g_tb[i].x0 && lx < g_tb[i].x1) return i;
    return -1;
}
static int tactic_click(int x, int y, uint32_t buttons)
{
    static uint32_t last; int edge = (buttons & 1) && !(last & 1); last = buttons;
    if (!tactic_shown() || x < TB_X || x >= TB_X + TB_W || y < TB_Y || y >= TB_Y + TB_H) return 0;
    int b = tactic_hit(x, y);
    if (edge && b >= 0) {
        if (b == 0) g_tactic_force = 0; else if (b == 1) g_tactic_force = 2; else if (b == 2) g_tactic_force = 3; else if (b == 3) g_tactic_force = 1;
        else g_range_close = b == 5;
        LOG("tactics: %s, range %s\n", g_tactic_force == 1 ? "ATTACK (ordered)" : g_tactic_force == 2 ? "EVADE (ordered)" : g_tactic_force == 3 ? "FACE TARGET (ordered)" : "AUTO", g_range_close ? "CLOSE" : "OPTIMAL");
    }
    return 1;
}

/* ---- Tactical camera. The game cuts the 3D view to whatever is happening: obj1+0x7f45c queues a shot of a ship (a firing
 * ship, a hit, ...) and obj1+0x7f3d6(ship, preset) starts one, the fall-back after a shot being the Enterprise. The CAMERA
 * buttons (right of the weapons row) choose: AUTO = the game's own cuts, SHIP = always the Enterprise, TARGET = the
 * Enterprise's target (the Enterprise while none). The game's VIEW button and camera key (obj1+0x7f924, return address
 * obj1+0x7fa3a) still pick any ship by hand. Two INT3s on the functions' first bytes do it (see veh_inner). */
enum { CB_X = 752, CB_Y = 249, CB_W = 100, CB_H = 46, CB_RH = 21 };
static const struct { int x0, x1; } g_cb[3] = { { 0, 30 }, { 32, 62 }, { 64, 100 } };
static int camera_shown(void) { return g_layout == 2 && g_tactical && g_tl_ent; }
static int camera_hit(int x, int y)
{
    if (x < CB_X || x >= CB_X + CB_W || y < CB_Y || y >= CB_Y + CB_RH) return -1;
    for (int i = 0; i < 3; i++) if (x - CB_X >= g_cb[i].x0 && x - CB_X < g_cb[i].x1) return i;
    return -1;
}
static int camera_click(int x, int y, uint32_t buttons)
{
    static uint32_t last; int edge = (buttons & 1) && !(last & 1); last = buttons;
    if (!camera_shown() || x < CB_X || x >= CB_X + CB_W || y < CB_Y || y >= CB_Y + CB_H) return 0;
    int b = camera_hit(x, y);
    if (edge && b >= 0) { g_opt.cam = b; opt_save(); LOG("camera: %s\n", b == 0 ? "AUTO" : b == 1 ? "ENTERPRISE" : "TARGET"); }
    return 1;
}
static void camera_draw(uint32_t *cv)
{
    static HDC dc; static uint32_t *bits; static HFONT fs;
    if (!camera_shown()) return;
    if (!dc) {
        BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = CB_W; bi.bmiHeader.biHeight = -CB_H;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        dc = CreateCompatibleDC(NULL); SelectObject(dc, CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0));
        fs = menu_font(13, FW_SEMIBOLD, 0);
    }
    static const char *label[3] = { "AUTO", "SHIP", "TARGET" };
    int hov = camera_hit(g_cv_x, g_cv_y);
    { RECT all = { 0, 0, CB_W, CB_H }; HBRUSH k = CreateSolidBrush(RGB(0, 0, 0)); FillRect(dc, &all, k); DeleteObject(k); }
    for (int i = 0; i < 3; i++) {
        int on = g_opt.cam == i;
        COLORREF col = on ? RGB(28, 117, 186) : RGB(40, 44, 56);
        if (hov == i) col = on ? RGB(255, 205, 110) : RGB(70, 80, 105);
        menu_round(dc, g_cb[i].x0, 0, g_cb[i].x1, CB_RH, 8, col, col);
        RECT t = { g_cb[i].x0, 0, g_cb[i].x1, CB_RH };
        menu_text(dc, fs, label[i], t, on ? RGB(0, 0, 0) : RGB(170, 180, 200), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    { RECT t = { 0, CB_H - CB_RH, CB_W, CB_H }; menu_text(dc, fs, "CAMERA", t, RGB(110, 130, 170), DT_CENTER | DT_VCENTER | DT_SINGLELINE); }
    GdiFlush();
    for (int y = 0; y < CB_H; y++) for (int x = 0; x < CB_W; x++) cv[(CB_Y + y) * 854 + CB_X + x] = bits[y * CB_W + x] & 0xFFFFFF;
}
/* The banner over the top of the 3D view, left of the target list, while Worf flies from a ship that has set its self-destruct.
 * Returns its pixels (DB_W x DB_H), NULL when there is nothing to show. */
enum { DB_X = 332, DB_Y = 28, DB_W = 340, DB_H = 46 };
static uint32_t *doom_draw(void)
{
    static HDC dc; static uint32_t *bits; static HFONT f;
    if (!g_doom_t || GetTickCount() - g_doom_t > 1200 || !g_worf_on) return NULL;
    if (!dc) {
        BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = DB_W; bi.bmiHeader.biHeight = -DB_H;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        dc = CreateCompatibleDC(NULL); SelectObject(dc, CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0));
        f = menu_font(20, FW_SEMIBOLD, 0);
        RECT all = { 0, 0, DB_W, DB_H }; FillRect(dc, &all, (HBRUSH)GetStockObject(BLACK_BRUSH));
        menu_round(dc, 0, 0, DB_W, DB_H, 12, RGB(60, 0, 0), RGB(255, 60, 40));
        RECT a = { 4, 2, DB_W - 4, DB_H / 2 + 1 }, b = { 4, DB_H / 2 - 1, DB_W - 4, DB_H - 2 };
        menu_text(dc, f, "TARGET HAS SET SELF DESTRUCT:", a, RGB(255, 220, 90), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        menu_text(dc, f, "TAKING EVASIVE ACTION", b, RGB(255, 220, 90), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        GdiFlush();
    }
    return bits;
}
static void tactic_draw(uint32_t *cv)
{
    static HDC dc; static uint32_t *bits; static HFONT fs;
    if (!tactic_shown()) return;
    if (!dc) {
        BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = TB_W; bi.bmiHeader.biHeight = -TB_H;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        dc = CreateCompatibleDC(NULL); SelectObject(dc, CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0));
        fs = menu_font(11, FW_SEMIBOLD, 0);
    }
    static const char *label[6] = { "AUTO", "EVADE", "FACE", "ATTACK", "OPTIMAL", "CLOSE" };
    int hov = tactic_hit(g_cv_x, g_cv_y), f = g_tactic_force;
    /* with AUTO on, a white frame round the button of what Worf is actually doing: EVADE or ATTACK; none while he stands by
     * or holds fire for a cloaked target */
    int act = -1;
    if (f == 0 && !strstr(g_worf_msg, "CLOAKED") && !strstr(g_worf_msg, "STANDING")) act = g_worf_mode == 2 ? 1 : g_worf_mode == 3 ? 2 : g_worf_mode == 1 ? 3 : -1;
    { RECT all = { 0, 0, TB_W, TB_H }; HBRUSH k = CreateSolidBrush(RGB(0, 0, 0)); FillRect(dc, &all, k); DeleteObject(k); }
    for (int i = 0; i < 6; i++) {
        int on = i == 0 ? f == 0 : i == 1 ? f == 2 : i == 2 ? f == 3 : i == 3 ? f == 1 : i == 4 ? !g_range_close : g_range_close;
        COLORREF col = on ? (i >= 1 && i <= 3 ? RGB(255, 170, 40) : RGB(28, 117, 186)) : RGB(40, 44, 56);
        if (hov == i) col = on ? RGB(255, 205, 110) : RGB(70, 80, 105);
        if (i == act && !on) col = RGB(200, 140, 40);
        int y0 = g_tb[i].row ? TB_H - TB_RH : 0, y1 = y0 + TB_RH;
        menu_round(dc, g_tb[i].x0, y0, g_tb[i].x1, y1, 8, col, i == act ? RGB(255, 255, 255) : col);
        if (i == act) menu_round(dc, g_tb[i].x0 + 1, y0 + 1, g_tb[i].x1 - 1, y1 - 1, 8, col, RGB(255, 255, 255));
        RECT t = { g_tb[i].x0, y0, g_tb[i].x1, y1 };
        menu_text(dc, fs, label[i], t, (on || i == act) ? RGB(0, 0, 0) : RGB(170, 180, 200), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    GdiFlush();
    for (int y = 0; y < TB_H; y++) for (int x = 0; x < TB_W; x++) cv[(TB_Y + y) * 854 + TB_X + x] = bits[y * TB_W + x] & 0xFFFFFF;
}
/* ---- WIDESCREEN layout (854x480 picture). Other screens: the 640x480 picture in the middle. Tactical, while the game draws
 * its view into the host's buffer: the game's screen rearranged around a wider 3D view:
 *   top bar: game x 0-599 as is, the bar's end (game x 600-639) at 814-853, plain bar between;
 *   left of x 318 (grid, arrows, view frame) and the bottom strip left of x 640: as is;
 *   3D view: x 319-852, y 23-242 (534x220) with the frame lines extended;
 *   weapons row (game x 316-639, y 247-295): moved 107 right, under the middle of the view;
 *   x 640-853, y 296-479: the Enterprise panel (shields, systems). ---- */
/* the game's HAIL (or BRIDGE) and ENGINEERING buttons (game x 488-611, y 390-423 and 424-457), side by side, smaller, on the
 * right end of the top bar; the two panels below the view, each PANEL_W wide */
enum { BTN_GX = 488, BTN_GY = 390, BTN_GW = 124, BTN_GH = 34, BTN_W = 70, BTN_H = 19, BTN_CX = 853 - 2 * 70, BTN_CY = 0, PANEL_W = 185 };
static int wide_map(int x, int y, int *gx, int *gy)     /* picture position -> game position, and who draws the pointer there */
{
    int L = g_layout;
    if (L == 0) { *gx = x; *gy = y; return MAP_GAME; }
    if (L == 1) { *gx = x - CV_PILLAR; *gy = y; return x >= CV_PILLAR && x < CV_PILLAR + 640 ? MAP_GAME : MAP_HOST; }
    *gy = y;
    if (g_tl_ent && g_tactical && x >= TL_CX && x < TL_CX + TL_W && y >= TL_Y0 && y < TL_Y0 + tl_h()) {   /* the target list */
        *gx = x - TL_CX + TL_X0; return MAP_BTN; }
    if (y >= BTN_CY && y < BTN_CY + BTN_H && x >= BTN_CX && x < BTN_CX + 2 * BTN_W) {
        int i = (x - BTN_CX) / BTN_W; *gx = BTN_GX + (x - BTN_CX - i * BTN_W) * BTN_GW / BTN_W; *gy = BTN_GY + i * BTN_GH + (y - BTN_CY) * BTN_GH / BTN_H; return MAP_BTN; }
    if (y < 21) { if (x >= 600 && x < 814) { *gx = 479; *gy = 133; return MAP_HOST; }   /* the plain stretch of the bar: nobody's */
                  *gx = x < 600 ? x : x - 214; return MAP_GAME; }
    if (y < 296 && x < 318) { *gx = x; return MAP_GAME; }
    if (y < 247) { int g = 479 + x - (WV_X + WV_W / 2); *gx = g < 319 ? 319 : g > 638 ? 638 : g; return MAP_VIEW; }
    if (y < 296) { if (x >= 423 && x < 747) { *gx = x - 107; return MAP_GAME; } *gx = 479; *gy = 133; return MAP_HOST; }
    if (x < 484) { *gx = x; return MAP_GAME; }
    *gx = 479; *gy = 133; return MAP_HOST;
}
/* Part (sx, sy, sw, sh) of a captured panel picture, scaled (averaged) into dw x dh at (dx, dy) of the picture. */
static void doll_blit(uint32_t *cv, int dx, int dy, int dw, int dh, int which, int sx, int sy, int sw, int sh)
{
    if (!g_doll_ok[which]) return;
    AcquireSRWLockShared(&g_doll_lock);
    for (int y = 0; y < dh; y++) {
        int y0 = sy + y * sh / dh, y1 = sy + (y + 1) * sh / dh; if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < dw; x++) {
            int x0 = sx + x * sw / dw, x1 = sx + (x + 1) * sw / dw; if (x1 <= x0) x1 = x0 + 1;
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int yy = y0; yy < y1 && yy < DOLL_H; yy++) for (int xx = x0; xx < x1 && xx < DOLL_W; xx++) {
                uint8_t ix = g_doll[which][yy * DOLL_W + xx];          /* 245-255: this ship's shield colours */
                const uint8_t *p = ix >= 245 && g_shcol_ok[which] ? &g_shcol[which][(ix - 245) * 3] : g_dpal[which][ix]; r += p[0]; g += p[1]; b += p[2]; n++; }
            if (n) cv[(dy + y) * CV_WIDE + dx + x] = ((r * 255 / 63 / n) << 16) | ((g * 255 / 63 / n) << 8) | (b * 255 / 63 / n);
        }
    }
    ReleaseSRWLockShared(&g_doll_lock);
}
static void panel_hint(uint32_t *cv, int x0, int y0, int w, int h, const char *t)   /* a line of dim text, centred in the box */
{
    static HDC dc; static uint32_t *bits; static HFONT f; static char last[40];
    enum { HW = PANEL_W, HH = 20 };
    if (!dc) {
        BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = HW; bi.bmiHeader.biHeight = -HH;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        dc = CreateCompatibleDC(NULL); SelectObject(dc, CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0)); f = menu_font(14, FW_NORMAL, 0);
    }
    if (strcmp(last, t)) { RECT r = { 0, 0, HW, HH }; HBRUSH k = CreateSolidBrush(RGB(0, 0, 0)); FillRect(dc, &r, k); DeleteObject(k);
        menu_text(dc, f, t, r, RGB(18, 90, 170), DT_CENTER); GdiFlush(); snprintf(last, sizeof last, "%s", t); }
    int ox = x0 + (w - HW) / 2, oy = y0 + (h - HH) / 2;
    for (int y = 0; y < HH; y++) for (int x = 0; x < HW && x < w; x++) cv[(oy + y) * CV_WIDE + ox + x] = bits[y * HW + x] & 0xFFFFFF;
}
/* A ship panel, PANEL_W x 184 at (x0, y0) of the picture: 0 the Enterprise, 1 the target. Every ship's systems object
 * (ship+0x564; the Enterprise's also at [obj2+0x996a8]) holds its system records at +0x20 (0x9c bytes each, name first,
 * +0x30 current, +0x34 capacity after damage, +0x38 design) and their count at +0x24. Shown: the game's picture of the
 * ship, every shield section (charge against capacity), the main systems grouped by name (capacity against design, only
 * the groups the ship has), and the shields' total in the title bar. */
static void ship_panel_draw(uint32_t *cv, int x0, int y0, int which)
{
    enum { PW = PANEL_W, PH = 184, MAXR = 40 };
    static HDC dc[2]; static uint32_t *bits[2]; static HFONT ft, fs, fh; static DWORD last[2]; static int drawn[2];
    if (!dc[which]) {
        BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = PW; bi.bmiHeader.biHeight = -PH;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        dc[which] = CreateCompatibleDC(NULL); SelectObject(dc[which], CreateDIBSection(dc[which], &bi, DIB_RGB_COLORS, (void **)&bits[which], NULL, 0));
        if (!ft) { ft = menu_font(15, FW_SEMIBOLD, 0); fs = menu_font(11, FW_NORMAL, 0); fh = menu_font(12, FW_SEMIBOLD, 0); }
    }
    uint32_t o2 = g_obj[1].base, ship = 0, so = 0;
    char title[48] = "NO TARGET";
    if (which == 0) { so = *(uint32_t *)(uintptr_t)(o2 + 0x996a8); snprintf(title, sizeof title, "USS ENTERPRISE"); }
    else if ((ship = targets_current()) != 0) {
        so = sread32(ship + 0x564); snprintf(title, sizeof title, "TARGET");
        for (int i = 0; i < g_tl_n; i++) if (g_tl[i].obj == ship) { snprintf(title, sizeof title, "%s", g_tl[i].name); break; }
    }
    HDC d = dc[which];
    if (!drawn[which] || GetTickCount() - last[which] > 200) {
        last[which] = GetTickCount(); drawn[which] = 1;
        static uint8_t sys[MAXR * 0x9c]; int n = 0;
        if (so >= 0x30000000u && so < g_dpmi_next) {
            uint32_t arr = sread32(so + 0x20); n = (int)sread32(so + 0x24); if (n > MAXR) n = MAXR;
            if (n <= 0 || arr < 0x30000000u || !sread(arr, sys, n * 0x9c)) n = 0;
        }
        COLORREF blue = RGB(28, 117, 186), dim = RGB(18, 70, 130), grey = RGB(70, 70, 70);
        { RECT all = { 0, 0, PW, PH }; HBRUSH k = CreateSolidBrush(RGB(0, 0, 0)); FillRect(d, &all, k); DeleteObject(k); }
        menu_round(d, 1, 1, PW - 1, PH - 1, 16, RGB(0, 0, 0), RGB(70, 160, 230));
        menu_round(d, 5, 5, PW - 5, 22, 14, blue, blue);
        /* shields */
        char snm[8][16]; int scur[8], scap[8], sdes[8], ns = 0, tot = 0, totdes = 0;
        for (int i = 0; i < n && ns < 8; i++) {
            const uint8_t *r = sys + i * 0x9c; char nm[33]; memcpy(nm, r, 32); nm[32] = 0;
            char low[33]; for (int k = 0; k < 33; k++) low[k] = (char)tolower((unsigned char)nm[k]);
            char *sh = strstr(low, " shield"); if (!sh) continue;
            nm[sh - low] = 0;
            char *hull = strstr(nm, " hull"); if (hull) *hull = 0;              /* "Engineering hull" */
            char *stb = strstr(nm, "starboard"); if (!stb) stb = strstr(nm, "Starboard");
            if (stb) { if (stb == nm) snprintf(nm, sizeof nm, "Stb"); else strcpy(stb, "stb"); }
            for (char *p = nm; *p; p++) *p = (char)toupper((unsigned char)*p);
            snprintf(snm[ns], sizeof snm[ns], "%.13s", nm);
            scur[ns] = *(const int32_t *)(r + 0x30); scap[ns] = *(const int32_t *)(r + 0x34); sdes[ns] = *(const int32_t *)(r + 0x38);
            tot += scur[ns] > 0 ? scur[ns] : 0; totdes += sdes[ns] > 0 ? sdes[ns] : 0; ns++;
        }
        { RECT t = { 12, 5, PW - 52, 22 }; menu_text(d, ft, title, t, RGB(0, 0, 0), DT_LEFT | DT_END_ELLIPSIS); }
        if (ns && totdes) { char b[16]; snprintf(b, sizeof b, "%d%%", tot * 100 / totdes); RECT t = { PW - 52, 5, PW - 11, 22 }; menu_text(d, ft, b, t, RGB(0, 0, 0), DT_RIGHT); }
        int y = 84;
        for (int j = 0; j < ns; j++) {
            int X = j & 1 ? 95 : 8, yy = y + (j / 2) * 11; char b[8];
            int pct = scap[j] > 0 ? scur[j] * 100 / scap[j] : 0; if (pct > 100) pct = 100; if (pct < 0) pct = 0;
            COLORREF c = scap[j] <= 0 ? grey : pct > 66 ? RGB(60, 220, 90) : pct > 33 ? RGB(240, 210, 40) : RGB(240, 60, 40);
            RECT t = { X, yy - 2, X + 66, yy + 9 }; menu_text(d, fs, snm[j], t, blue, DT_LEFT);
            snprintf(b, sizeof b, scap[j] > 0 ? "%d%%" : "--", pct);
            RECT tp = { X + 50, yy - 2, X + 82, yy + 9 }; menu_text(d, fs, b, tp, c, DT_RIGHT);
            RECT bg = { X, yy + 8, X + 82, yy + 9 }; HBRUSH k = CreateSolidBrush(dim); FillRect(d, &bg, k); DeleteObject(k);
            RECT fg = { X, yy + 8, X + 82 * pct / 100, yy + 9 }; HBRUSH k2 = CreateSolidBrush(c); FillRect(d, &fg, k2); DeleteObject(k2);
        }
        y += ((ns + 1) / 2) * 11 + 3;
        /* the main systems, grouped */
        static const char *const gkey[] = { "sensor", "phaser", "torpedo", "tractor", "life", "computer", "warp", "impulse", "reactor" };
        static const char *const gname[] = { "SENSORS", "PHASERS", "TORPEDOES", "TRACTOR", "LIFE SUPPORT", "COMPUTER", "WARP", "IMPULSE", "REACTOR" };
        enum { NG = sizeof gkey / sizeof gkey[0] };
        double gcap[NG] = {0}, gdes[NG] = {0};
        for (int i = 0; i < n; i++) {
            const uint8_t *r = sys + i * 0x9c; char low[33]; for (int k = 0; k < 32; k++) low[k] = (char)tolower(r[k]); low[32] = 0;
            int dsg = *(const int32_t *)(r + 0x38), cp = *(const int32_t *)(r + 0x34);
            if (dsg <= 0) continue;
            for (int g = 0; g < NG; g++) if (strstr(low, gkey[g])) { gcap[g] += cp > dsg ? dsg : cp < 0 ? 0 : cp; gdes[g] += dsg; break; }
        }
        int j = 0;
        for (int g = 0; g < NG; g++) {
            if (gdes[g] <= 0) continue;
            int X = j & 1 ? 95 : 8, yy = y + (j / 2) * 10; if (yy > PH - 12) break;
            int pct = (int)(gcap[g] * 100 / gdes[g] + 0.5); char b[8]; snprintf(b, sizeof b, "%d%%", pct);
            COLORREF c = pct > 66 ? RGB(60, 220, 90) : pct > 33 ? RGB(240, 210, 40) : pct > 0 ? RGB(240, 60, 40) : grey;
            RECT t = { X, yy - 2, X + 70, yy + 9 }; menu_text(d, fs, gname[g], t, RGB(150, 210, 255), DT_LEFT);
            RECT tp = { X + 50, yy - 2, X + 82, yy + 9 }; menu_text(d, fs, b, tp, c, DT_RIGHT);
            j++;
        }
        if (!n && which) { RECT t = { 0, 90, PW, 110 }; menu_text(d, fh, ship ? "NO SENSOR DATA" : "", t, dim, DT_CENTER); }
        GdiFlush();
    }
    for (int yy = 0; yy < PH; yy++) memcpy(cv + (y0 + yy) * CV_WIDE + x0, bits[which] + yy * PW, PW * 4);
    if (which == 1 && !ship) return;
    /* the game's picture: both views of the panel area (244x108), keeping their shape */
    if (g_doll_ok[which]) doll_blit(cv, x0 + (PW - 130) / 2, y0 + 25, 130, 57, which, 0, 0, DOLL_W, 108);
    else panel_hint(cv, x0, y0 + 25, PW, 57, which ? "OPEN SENSORS ONCE" : "OPEN DAMAGE ONCE");
}
/* 2D the game draws into its own small view after the stars (such as "SCANNING SECTOR" before the ships are known): the wide
 * view would cover it, so it is drawn on top of the wide view, which has the same scale (offset (WV_W - 320) / 2). Taken from
 * the shown picture: lit pixels of the game's view area with a lit neighbour (the stars, single pixels, are left out) that
 * differ from the stars the game drew at the frame start (g_vstar). */
enum { VO_MAX = 24000 };
static uint8_t g_vstar[320 * 220]; static volatile int g_vstar_ok;
static uint16_t g_vo_x[VO_MAX], g_vo_y[VO_MAX]; static uint32_t g_vo_c[VO_MAX]; static int g_vo_n;
static void view_overlay_find(const uint8_t *fb, const uint32_t *px)
{
    g_vo_n = 0;
    for (int y = 1; y < 219; y++) for (int x = 1; x < 319; x++) {
        const uint8_t *p = fb + (WV_Y + y) * 640 + WV_X + x; if (!*p) continue;
        if (!p[-1] && !p[1] && !p[-640] && !p[640]) continue;
        if (g_vstar_ok && g_vstar[y * 320 + x] == *p) continue;
        if (g_tl_ent && WV_X + x >= TL_X0 && y + WV_Y >= TL_Y0 && y + WV_Y < TL_Y0 + tl_h()) continue;   /* (under our list) */
        if (g_vo_n < VO_MAX) { g_vo_x[g_vo_n] = (uint16_t)x; g_vo_y[g_vo_n] = (uint16_t)y; g_vo_c[g_vo_n] = px[(WV_Y + y) * 640 + WV_X + x]; g_vo_n++; }
    }
    if (g_vo_n >= VO_MAX / 2) g_vo_n = 0;      /* most of the view: not an overlay (a screen change or a flash) */
}
/* The wide tactical picture from the game's 640x480 picture px (the game's own small view in it is replaced). */
/* Q / E: slide the Enterprise sideways along its own right-hand axis (orientation matrix at ship+0x64; the ship's own
 * heading and target are untouched). Called once per displayed frame. */
#define STRAFE_SPEED 220.0f
static void strafe_step(void)
{
    static DWORD last; DWORD now = GetTickCount(); float dt = (now - last) / 1000.0f; last = now;
    if (g_tactical && getenv("STTNG_HOST_CAMLOG")) { static DWORD lcl; if (now - lcl > 500) { lcl = now;
        uint32_t o2 = g_obj[1].base, cam = sread32(o2 + 0x121344), pan = sread32(o2 + 0x121380), ent = g_tl_ent;
        float cf[16] = {0}; if (gp_ok(cam)) sread(cam, cf, sizeof cf);
        int32_t ang[3] = {0}; if (gp_ok(cam)) sread(cam + 0x10, ang, sizeof ang);
        { uint32_t raw[24] = {0}; if (gp_ok(cam)) sread(cam, raw, sizeof raw); LOG("camraw"); for (int i = 0; i < 24; i++) LOG(" %x", raw[i]); LOG("\n"); }
        LOG("cam %08x ent %08x tgt %08x last-shown %08x pos %.0f %.0f %.0f ang %d %d %d | ", cam, ent, gp_ok(ent) ? sread32(ent + 0x548) : 0, sread32(o2 + 0x121348), cf[1], cf[2], cf[3], ang[0], ang[1], ang[2]);
        uint32_t n = sread32(pan); for (uint32_t i = 0; i < n && i < 8; i++) { uint32_t sp = sread32(pan + 0x10 + 4 * i); float q[3] = {0}; if (gp_ok(sp)) sread(sp + 0x12c, q, sizeof q); LOG("%08x(%.0f,%.0f,%.0f) ", sp, q[0], q[1], q[2]); }
        LOG("\n"); } }
    int d = g_strafe;
    if (!d || !g_tactical || g_worf_on || g_paused || g_pause_shown || dt <= 0 || dt > 0.25f) return;
    uint32_t ent = g_tl_ent; if (!gp_ok(ent)) { static DWORD le; if (now - le > 1000) { le = now; LOG("strafe: no Enterprise yet (%08x)\n", ent); } return; }
    float m[9], pos[3];
    if (!sread(ent + 0x64, m, sizeof m) || !sread(ent + 0x12c, pos, sizeof pos)) return;
    float r[3] = { m[0], m[1], m[2] };                    /* row 0 of the orientation = the ship's right (forward is row 1: at the identity the ship flies along +Y) */
    float l = sqrtf(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]); if (l < 0.5f || l > 1.5f) { static DWORD lb; if (now - lb > 1000) { lb = now; LOG("strafe: odd matrix %.2f %.2f %.2f / %.2f %.2f %.2f / %.2f %.2f %.2f\n", m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8]); } return; }
    for (int i = 0; i < 3; i++) pos[i] += d * r[i] / l * STRAFE_SPEED * dt;
    memcpy((void *)(uintptr_t)(ent + 0x12c), pos, sizeof pos);
    static DWORD lg; if (now - lg > 500) { lg = now; LOG("strafe %d: right (%.2f %.2f %.2f), now at %.0f %.0f %.0f\n", d, r[0], r[1], r[2], pos[0], pos[1], pos[2]); }
}

/* The bridge in widescreen: the game draws it 640 wide, so the two side bars are filled with an AI outpaint of the room
 * (bridge_sides.bin, and viewscreen_sides.bin for the viewscreen scene, next to the exe: 107 x height BGRX for the left, then the
 * right). Each is shown only while the 640 picture is that scene, recognised by static pixels (bridge_sig.h, vs_sig.h). */
#include "bridge_sig.h"
#include "vs_sig.h"
static struct bs_scene {
    const char *file; const uint16_t (*sig)[5]; int nsig;
    uint32_t *px; int w, h, tried;
} g_bs[2] = {
    { "bridge_sides.bin",     g_bridge_sig, (int)(sizeof g_bridge_sig / sizeof g_bridge_sig[0]) },
    { "viewscreen_sides.bin", g_vs_sig,     (int)(sizeof g_vs_sig / sizeof g_vs_sig[0]) },
};
static int bridge_scene_try(struct bs_scene *sc, uint32_t *cv, const uint32_t *px)
{
    if (!sc->tried) {
        sc->tried = 1;
        char fn[MAX_PATH]; GetModuleFileNameA(NULL, fn, sizeof fn);
        char *sl = strrchr(fn, '\\'); if (sl) sl[1] = 0;
        strncat(fn, sc->file, sizeof fn - strlen(fn) - 1);
        FILE *f = fopen(fn, "rb"); uint32_t hd[2];
        if (f && fread(hd, 4, 2, f) == 2 && hd[0] == CV_PILLAR && hd[1] > 0 && hd[1] <= 480) {
            sc->px = malloc((size_t)hd[0] * hd[1] * 8);
            if (sc->px && fread(sc->px, 4, (size_t)hd[0] * hd[1] * 2, f) == (size_t)hd[0] * hd[1] * 2) { sc->w = hd[0]; sc->h = hd[1]; LOG("%s loaded\n", sc->file); }
            else { free(sc->px); sc->px = NULL; }
        }
        if (f) fclose(f);
    }
    if (!sc->px) return 0;
    /* the game fades a screen in and out through the palette: the picture is the same scene at a fraction k of its
     * brightness. k is fitted over the signature points, each must then match k * its colour; the sides are drawn at k
     * too, so they appear with the scene instead of after the fade. */
    float k = 1.0f; int ok = 0, tol = 12;
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {   /* not at full brightness: fit k as the median of the per-point ratios (static points only agree) */
            float rs[512]; int nr = 0;
            for (int i = 0; i < sc->nsig && nr < 512; i++) {
                uint32_t p = px[sc->sig[i][1] * 640 + sc->sig[i][0]];
                float a1 = (float)((p >> 16 & 255) + (p >> 8 & 255) + (p & 255)), b1 = (float)(sc->sig[i][2] + sc->sig[i][3] + sc->sig[i][4]);
                if (b1 > 0) rs[nr++] = a1 / b1;
            }
            if (nr < 8) return 0;
            for (int i = 1; i < nr; i++) { float v = rs[i]; int j = i - 1; while (j >= 0 && rs[j] > v) { rs[j + 1] = rs[j]; j--; } rs[j + 1] = v; }
            k = rs[nr / 2]; if (k < 0.08f || k > 0.97f) return 0;
            tol = 12 + (int)(12 * (1.0f - k));
        }
        ok = 0;
        for (int i = 0; i < sc->nsig; i++) {
            uint32_t p = px[sc->sig[i][1] * 640 + sc->sig[i][0]];
            int dr = (int)(p >> 16 & 255) - (int)(sc->sig[i][2] * k), dg = (int)(p >> 8 & 255) - (int)(sc->sig[i][3] * k), db = (int)(p & 255) - (int)(sc->sig[i][4] * k);
            if (dr >= -tol && dr <= tol && dg >= -tol && dg <= tol && db >= -tol && db <= tol) ok++;
        }
        if (getenv("STTNG_HOST_SIGLOG")) { static DWORD d2; DWORD t2 = GetTickCount(); if (t2 - d2 > 700) { d2 = t2; LOG("pass %d %s k %.2f ok %d/%d\n", pass, sc->file, k, ok, sc->nsig); } }
        if (ok * 10 >= sc->nsig * 8) break;
    }
    {   static DWORD dl_; DWORD t_ = GetTickCount(); if (getenv("STTNG_HOST_SIGLOG") && t_ - dl_ > 500) { dl_ = t_; LOG("sig %s: k %.2f, %d of %d\n", sc->file, k, ok, sc->nsig); } }
    if (ok * 10 < sc->nsig * 8) return 0;
    int kk = (int)(k * 256.0f);
    for (int y = 0; y < sc->h; y++) {
        const uint32_t *l = sc->px + y * sc->w, *r = sc->px + (sc->h + y) * sc->w;
        uint32_t *dl = cv + y * CV_WIDE, *dr2 = cv + y * CV_WIDE + CV_PILLAR + 640;
        for (int x = 0; x < sc->w; x++) {
            uint32_t a2 = l[x], b2 = r[x];
            dl[x] = kk >= 256 ? a2 : ((((a2 >> 16 & 255) * kk >> 8) << 16) | (((a2 >> 8 & 255) * kk >> 8) << 8) | ((a2 & 255) * kk >> 8));
            dr2[x] = kk >= 256 ? b2 : ((((b2 >> 16 & 255) * kk >> 8) << 16) | (((b2 >> 8 & 255) * kk >> 8) << 8) | ((b2 & 255) * kk >> 8));
        }
    }
    return 1;
}
static void bridge_sides_draw(uint32_t *cv, const uint32_t *px)
{
    for (int i = 0; i < 2; i++) if (bridge_scene_try(&g_bs[i], cv, px)) return;
}

static void wide_compose(uint32_t *cv, const uint32_t *px)
{
    for (int y = 0; y < 480; y++) {
        uint32_t *d = cv + y * CV_WIDE; const uint32_t *s = px + y * 640;
        if (y < 21) { memcpy(d, s, 600 * 4); for (int x = 600; x < 814; x++) d[x] = s[605]; memcpy(d + 814, s + 600, 40 * 4); continue; }
        if (y < 296) {
            memcpy(d, s, (y < 247 ? 318 : 316) * 4);
            if (y < 23 || (y >= 243 && y < 247)) { for (int x = 318; x < 853; x++) d[x] = s[400]; d[853] = s[639]; }
            else if (y < 247) { for (int x = 318; x < 853; x++) d[x] = 0; d[853] = s[639]; }
            else { for (int x = 316; x < 854; x++) d[x] = 0; memcpy(d + 423, s + 316, 324 * 4); }
            continue;
        }
        memcpy(d, s, 484 * 4);
    }
    ship_panel_draw(cv, 484, 296, 1);
    for (int i = 0; i < 2; i++)                                 /* the two buttons, scaled down (averaged) onto the top bar */
        for (int y = 0; y < BTN_H; y++) for (int x = 0; x < BTN_W; x++) {
            int sy0 = BTN_GY + i * BTN_GH + y * BTN_GH / BTN_H, sy1 = BTN_GY + i * BTN_GH + (y + 1) * BTN_GH / BTN_H;
            int sx0 = BTN_GX + x * BTN_GW / BTN_W, sx1 = BTN_GX + (x + 1) * BTN_GW / BTN_W; unsigned r = 0, g = 0, b = 0, n = 0;
            for (int yy = sy0; yy < sy1; yy++) for (int xx = sx0; xx < sx1; xx++) { uint32_t p = px[yy * 640 + xx]; r += p >> 16 & 255; g += p >> 8 & 255; b += p & 255; n++; }
            if (n) cv[(BTN_CY + y) * CV_WIDE + BTN_CX + i * BTN_W + x] = (r / n) << 16 | (g / n) << 8 | b / n;
        }
    /* the view, scaled to the picture (the window gets the full-resolution one on top) */
    int W = g_wide_w, H = g_wide_h;
    if (W > 0 && H > 0) {
        AcquireSRWLockShared(&g_wide_lock);
        for (int y = 0; y < WV_H; y++) view_row(cv + (WV_Y + y) * CV_WIDE + WV_X, y * H / WV_H, WV_W, ((uint32_t)W << 16) / WV_W);
        ReleaseSRWLockShared(&g_wide_lock);
    }
    for (int i = 0; i < g_vo_n; i++) cv[(WV_Y + g_vo_y[i]) * CV_WIDE + WV_X + (WV_W - 320) / 2 + g_vo_x[i]] = g_vo_c[i];
    if (g_tl_ent)                                               /* the target list (drawn in the game's picture) over the view */
        for (int y = 0; y < tl_h(); y++) memcpy(cv + (TL_Y0 + y) * CV_WIDE + TL_CX, px + (TL_Y0 + y) * 640 + TL_X0, TL_W * 4);
    ship_panel_draw(cv, 484 + PANEL_W, 296, 0);
}
static void menu_open(int on)
{
    if (on == g_paused) return;
    if (on && g_mb) input_mouse(g_mx / 8, g_my / 8, 0);    /* release held buttons first: the game must not see a drag */
    g_paused = on; g_menu_hover = 0; g_ovl_dirty = 1; g_disp_dirty = 1;
    LOG("options panel %s\n", on ? "opened" : "closed");
}
static void menu_action(int id)
{
    HWND h = g_menu_hwnd;
    switch (id) {
    case OB_FULL: g_opt.fullscreen ^= 1; if (h) disp_apply_fullscreen(h); break;
    case OB_SCALE: g_opt.aspect = g_opt.aspect == 1 ? 2 : g_opt.aspect == 2 ? 0 : 1; break;
    case OB_SMOOTH: g_opt.smooth ^= 1; break;
    case OB_WIN: { static int k = 2; RECT cr; if (h && GetClientRect(h, &cr)) k = cr.right / canvas_w() >= 3 ? 1 : cr.right / canvas_w() + 1; if (h) disp_window_scale(h, k); break; }
    case OB_WIDE: g_opt.wide ^= 1; if (h) { RECT cr; GetClientRect(h, &cr);   /* keep the height, fit the width */
        if (!g_opt.fullscreen && !IsZoomed(h)) { RECT r = { 0, 0, cr.bottom * canvas_w() / 480, cr.bottom }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
            SetWindowPos(h, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER); } }
        LOG("widescreen %s\n", g_opt.wide ? "on" : "off"); break;
    case OB_VOL: g_opt.volume = g_opt.volume >= 100 ? 25 : g_opt.volume + 25; g_opt.mute = 0; break;
    case OB_MUTE: g_opt.mute ^= 1; break;
    case OB_INTRO: g_opt.intro ^= 1; break;
    case OB_ASAVE: g_opt.asave = g_opt.asave == 0 ? 5 : g_opt.asave < 10 ? 10 : g_opt.asave < 15 ? 15 : g_opt.asave < 30 ? 30 : 0; break;
    case OB_COMBAT: g_opt.turn = g_opt.turn < 50 ? 50 : g_opt.turn < 75 ? 75 : g_opt.turn < 100 ? 100 : g_opt.turn < 150 ? 150 : g_opt.turn < 200 ? 200 : 25; break;
    case OB_QUIT: LOG("quit from the options panel\n"); ExitProcess(0);
    case OB_RESUME: menu_open(0); return;          /* back to the game's own pause panel */
    default: return;
    }
    opt_save(); g_ovl_dirty = 1; g_disp_dirty = 1;
}
/* Pointer input while the panel is open; returns 1 if the panel took it. */
static int menu_pointer(int px, int py, uint32_t buttons)
{
    static uint32_t last, swallow;
    g_ptr_x = px < 0 ? 0 : px > 639 ? 639 : px; g_ptr_y = py < 0 ? 0 : py > 479 ? 479 : py;   /* clamped like input_mouse */
    if (!g_paused) {
        int in = g_pause_shown && px >= g_pause_btn.left && px < g_pause_btn.right && py >= g_pause_btn.top && py < g_pause_btn.bottom;
        g_pause_hover = in;
        if (in && (buttons & 1) && !(last & 1)) { last = buttons; swallow = 1; menu_open(1); return 1; }
        int tr = targets_hit(px, py); g_tl_hover = tr >= 0 ? tr : -1;               /* the tactical target list takes its clicks */
        if (tr > -2 && (buttons & 1) && !(last & 1)) { last = buttons; swallow = 1; targets_select(tr); return 1; }
        if (swallow) { if (!(buttons & 1)) swallow = 0; last = buttons; return 1; }   /* keep the click's release from the game too */
        last = buttons; return 0;
    }
    int hov = 0; for (int i = 0; i < g_nob; i++) if (px >= g_ob[i].r.left && px < g_ob[i].r.right && py >= g_ob[i].r.top && py < g_ob[i].r.bottom) hov = g_ob[i].id;
    if (hov != g_menu_hover) { g_menu_hover = hov; g_ovl_dirty = 1; }
    if ((buttons & 1) && !(last & 1) && hov) menu_action(hov);
    last = buttons; return 1;
}
static LRESULT CALLBACK disp_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    g_menu_hwnd = h;
    if (m == WM_SIZE) g_disp_dirty = 1;
    if (m == WM_SETCURSOR && LOWORD(l) == HTCLIENT) { SetCursor(g_cursor); return TRUE; }   /* see cursor_update */
    if ((m == WM_SYSKEYDOWN || m == WM_KEYDOWN) && !(l & 0x40000000)) {   /* host keys: never passed to the game */
        if (g_paused && w == VK_ESCAPE) { menu_open(0); return 0; }
        if (w == VK_RETURN && (l & 0x20000000)) { g_opt.fullscreen ^= 1; disp_apply_fullscreen(h); opt_save(); return 0; }
        if (w == 'M' && (GetKeyState(VK_CONTROL) & 0x8000)) { g_opt.mute ^= 1; opt_save(); return 0; }
    }
    if ((m == WM_SYSKEYUP || m == WM_KEYUP) && g_paused && w == VK_ESCAPE) return 0;
    if ((m == WM_SYSKEYUP || m == WM_KEYUP) && w == VK_RETURN && (l & 0x20000000)) return 0;
    if (m == WM_CLOSE || m == WM_DESTROY) { LOG("window closed\n"); ExitProcess(0); }
    if (m == WM_KEYDOWN || m == WM_KEYUP || m == WM_SYSKEYDOWN || m == WM_SYSKEYUP) {
        unsigned sc = (l >> 16) & 0xFF, up = (m == WM_KEYUP || m == WM_SYSKEYUP);
        if (!up && (l & 0x40000000)) return 0;                          /* auto-repeat: the game does its own */
        if (g_paused && !up) return 0;                                  /* the panel is open: keys don't reach the game */
        if (w == VK_PAUSE) return 0;
        if (key_remap(sc, up, (l & 0x01000000) != 0)) return 0;
        if (l & 0x01000000) key_push(0xE0);                             /* extended key prefix */
        key_push((uint8_t)(sc | (up ? 0x80 : 0)));
        return 0;                                                       /* swallow, incl. Alt (no menu activation) */
    }
    if (m == WM_MOUSEWHEEL) {                                           /* over the tactical map: zoom it (see obj1+0x729d3) */
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) }; ScreenToClient(h, &p);
        RECT dr = disp_dest(h); int dw = dr.right - dr.left, dh = dr.bottom - dr.top, W = g_layout ? CV_WIDE : 640;
        int cx = (p.x - dr.left) * W / (dw ? dw : 1), cy = (p.y - dr.top) * 480 / (dh ? dh : 1), gx, gy;
        static int acc;
        if (g_tactical && !g_paused && !g_pause_shown && cx >= 0 && cx < W && cy >= 0 && cy < 480 &&
            wide_map(cx, cy, &gx, &gy) == MAP_GAME && gx < 300 && gy >= 20 && gy < 270) {
            acc += GET_WHEEL_DELTA_WPARAM(w); int n = acc / WHEEL_DELTA; acc -= n * WHEEL_DELTA;
            if (n) InterlockedExchangeAdd(&g_zoom_notch, n);
        }
        return 0;
    }
    if (m == WM_MOUSEMOVE || (m >= WM_LBUTTONDOWN && m <= WM_RBUTTONUP)) {
        RECT dr = disp_dest(h); int dw = dr.right - dr.left, dh = dr.bottom - dr.top, W = g_layout ? CV_WIDE : 640;
        int cx = ((int)(short)LOWORD(l) - dr.left) * W / (dw ? dw : 1), cy = ((int)(short)HIWORD(l) - dr.top) * 480 / (dh ? dh : 1);
        g_cv_x = cx < 0 ? 0 : cx >= W ? W - 1 : cx; g_cv_y = cy < 0 ? 0 : cy > 479 ? 479 : cy;
        int px, py, reg = wide_map(g_cv_x, g_cv_y, &px, &py);
        static uint32_t hostb, b = 0;                    /* buttons pressed over the host's own parts don't reach the game */
        if (m == WM_LBUTTONDOWN) { b |= 1; if (reg == MAP_HOST) hostb |= 1; } else if (m == WM_LBUTTONUP) { b &= ~1u; hostb &= ~1u; }
        else if (m == WM_RBUTTONDOWN) { b |= 2; if (reg == MAP_HOST) hostb |= 2; } else if (m == WM_RBUTTONUP) { b &= ~2u; hostb &= ~2u; }
        uint32_t bg = b & ~hostb;
        if (tactic_click(g_cv_x, g_cv_y, b) || camera_click(g_cv_x, g_cv_y, b)) return 0;
        if (!menu_pointer(px, py, bg)) input_mouse(px, py, bg);
        return 0;
    }
    return DefWindowProcA(h, m, w, l);
}
static DWORD WINAPI disp_thread(LPVOID unused)
{
    (void)unused;
    WNDCLASSA wc = {0}; wc.lpfnWndProc = disp_wndproc; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "sttng_host"; wc.hCursor = NULL; wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassA(&wc);
    RECT r = {0, 0, canvas_w() * 2, 960}; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    int headless = getenv("STTNG_HOST_HEADLESS") != NULL;           /* testing: window is never shown, frames can still be captured */
    HWND hw = CreateWindowA("sttng_host", "Star Trek: The Next Generation - A Final Unity (native host)", WS_OVERLAPPEDWINDOW | (headless ? 0 : WS_VISIBLE),
                            CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    LOG("display window %p (error %lu, %s)\n", (void *)hw, hw ? 0UL : GetLastError(), headless ? "hidden" : "visible");
    if (!hw) return 1;
    if (g_opt.fullscreen && !headless) disp_apply_fullscreen(hw);
    static uint32_t px[640 * 480]; static uint8_t snap[FB_SIZE];
    BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = 640; bi.bmiHeader.biHeight = -480;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    HDC wdc = GetDC(hw), dc = CreateCompatibleDC(wdc); HBITMAP back = NULL; int bw = 0, bh = 0;   /* drawn into a bitmap (dc), then shown in one go */
    for (;;) {
        MSG msg; while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
        input_script();
        const VMODE *vm = find_mode(g_cur_mode);
        if (vm) {
            /* The game switches banks all the time (the mouse pointer, movie frames): a snapshot taken across a switch pastes one
             * bank's window over another's (a strip of the picture repeated lower down). The lock keeps switches out meanwhile. */
            /* A movie frame or a screen update is written bank after bank: wait (up to 12 ms) until the game has not switched
             * banks for 2 ms, so the picture shown is a finished one rather than half old, half new. */
            { LARGE_INTEGER fq, q0, q; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&q0);
              for (;;) { QueryPerformanceCounter(&q);
                  if (q.QuadPart - g_bank_time > fq.QuadPart / 500 || q.QuadPart - q0.QuadPart > fq.QuadPart * 12 / 1000) break;
                  Sleep(0); } }
            AcquireSRWLockShared(&g_bank_lock);
            memcpy(snap, g_fb, sizeof snap);
            memcpy(snap + g_bank * 0x10000, (void *)(uintptr_t)VIDEO_BASE, 0x10000);    /* the live window is the current bank */
            ReleaseSRWLockShared(&g_bank_lock);
            if (vm->bpp == 8) {
                for (int i = 0; i < 640 * 480; i++) { const uint8_t *p = g_pal[snap[i]]; px[i] = ((p[0] * 255 / 63) << 16) | ((p[1] * 255 / 63) << 8) | (p[2] * 255 / 63); }
            } else {
                const uint16_t *s = (const uint16_t *)snap;
                for (int i = 0; i < 640 * 480; i++) { unsigned v = s[i]; unsigned rr = (v >> 11) & 31, gg = (v >> 5) & 63, bb = v & 31;
                    px[i] = ((rr << 3 | rr >> 2) << 16) | ((gg << 2 | gg >> 4) << 8) | (bb << 3 | bb >> 2); }
            }
            g_pause_shown = vm->bpp == 8 && pause_panel_visible(px);
            {   /* Tactical by colour (and then its palette indices are learnt), else by index (a palette flash). A few frames'
                 * grace when most points still match (the pointer may cover the label); another screen (a hail, the bridge)
                 * matches few of them and ends the wide layout at once, or the 3D view would be drawn over that screen. */
                static int miss; int tv = vm->bpp == 8 && tactical_visible(px), im = -1;
                if (tv) tactical_index_match(snap, 1); else if (vm->bpp == 8) { im = tactical_index_match(snap, 0); if (im >= 44) tv = 1; }
                int was = g_tactical;
                if (tv) { miss = 0; if (!g_tactical) g_capt_none = 0; g_tactical = 1; }
                else if (++miss > 30 || (im >= 0 && im < 30)) { g_tactical = 0; g_zoom_init = 0; }
                if (was && !g_tactical && g_driven) worf_release(g_driven_ent);
                {   /* what the game goes by when it leaves a screen for a warp: ordered course (pending, speed), warp now, red alert, tactical exit, course laid in */
                    static int32_t lv[8]; int32_t v[8] = {0}; uint32_t o2 = g_obj[1].base, nv = 0;
                    static const uint32_t off[7] = { 0x120350, 0x120354, 0x120358, 0x120dc0, 0x120df8, 0x120ae8, 0x12025c };
                    for (int i = 0; i < 7; i++) sread(o2 + off[i], &v[i], i == 2 ? 1 : 4);
                    if (sread(o2 + 0x120764, &nv, 4) && nv) sread(nv + 0xc, &v[7], 1);
                    if (memcmp(v, lv, sizeof v)) { memcpy(lv, v, sizeof v); LOG("course: ordered %d (speed %d), warp now %d, alert %d, tactical over %d (code %x), speed %d, laid in %d\n", v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]); } }
                if (was != g_tactical) LOG("tactical screen %s (combat fps cap %d)\n", g_tactical ? "on" : "off", g_opt.combat); }
            if (g_pause_shown && !g_paused) pause_button_draw(px, g_pause_hover);
            if (g_sndwalk_cut) { static uint32_t lc; uint32_t cc = *g_sndwalk_cut; if (cc != lc) { lc = cc; LOG("sound list: %u passes ended at a freed node\n", cc); } }
            {   static DWORD aslast; DWORD now = GetTickCount();
                if (aslast && !g_paused && !g_pause_shown) g_as_play += now - aslast > 250 ? 250 : now - aslast;
                aslast = now;
                if (vm->bpp == 8 && !g_paused && (LONG)(g_as_toast_until - now) > 0) autosave_toast_draw(px); }
            if (g_tactical && !g_paused && !g_pause_shown && vm->bpp == 8) {
                static DWORD lastscan; DWORD now = GetTickCount();
                if (now - lastscan > 1000) { lastscan = now; targets_scan(); }
                if (g_tl_ent) { targets_draw(px); }
            }
            if (g_paused) {
                if (g_ovl_dirty) menu_render();
                for (int i = 0; i < 640 * 480; i++) { uint32_t o = g_ovl[i]; px[i] = o == 0xFF00FF ? (px[i] >> 2) & 0x3F3F3F : o; }
            }
            /* WIDESCREEN: the 854-wide picture (the game in the middle, or the wide tactical layout) */
            int L = !g_opt.wide ? 0 : g_tactical && g_wide_on && !g_paused && !g_pause_shown && vm->bpp == 8 ? 2 : 1;
            if (getenv("STTNG_HOST_SIGLOG")) { static int lt; int t = g_tactical | g_wide_on << 1 | g_paused << 2 | g_pause_shown << 3 | (vm->bpp == 8) << 4; if (t != lt) { lt = t; LOG("Lterms tactical %d wide_on %d paused %d pause_shown %d bpp8 %d\n", g_tactical, g_wide_on, g_paused, g_pause_shown, vm->bpp == 8); } }
            if (L != g_layout) { g_layout = L; g_disp_dirty = 1; LOG("picture layout %d\n", L); }
            static uint32_t cv[CV_WIDE * 480]; const uint32_t *out = px; int OW = 640;
            uint32_t *doom = L == 2 ? doom_draw() : NULL;
            if (L) {
                if (L == 2) { view_overlay_find(snap, px); wide_compose(cv, px); tactic_draw(cv); camera_draw(cv);
                              if (doom) for (int y = 0; y < DB_H; y++) memcpy(cv + (DB_Y + y) * CV_WIDE + DB_X, doom + y * DB_W, DB_W * 4); }
                else { memset(cv, 0, sizeof cv); for (int y = 0; y < 480; y++) memcpy(cv + y * CV_WIDE + CV_PILLAR, px + y * 640, 640 * 4);
                       bridge_sides_draw(cv, px); }
                out = cv; OW = CV_WIDE;
            }
            RECT cr, dr = disp_dest(hw); GetClientRect(hw, &cr);
            /* The picture is put together from several blits (the whole at 480 lines, the sharp 3D view over it, the target list, the
             * pointer). Done on the window itself, the compositor now and then caught the coarse view without the sharp one: the
             * ship seemed to vibrate. */
            if (cr.right > 0 && cr.bottom > 0 && (cr.right != bw || cr.bottom != bh || !back)) {
                BITMAPINFO bb = bi; bb.bmiHeader.biWidth = cr.right; bb.bmiHeader.biHeight = -cr.bottom; void *bits;
                HBITMAP nb = CreateDIBSection(wdc, &bb, DIB_RGB_COLORS, &bits, NULL, 0);
                if (nb) { SelectObject(dc, nb); if (back) DeleteObject(back); back = nb; bw = cr.right; bh = cr.bottom; g_disp_dirty = 1; } }
            if (InterlockedExchange(&g_disp_dirty, 0)) FillRect(dc, &cr, (HBRUSH)GetStockObject(BLACK_BRUSH));
            int dw = dr.right - dr.left, dh = dr.bottom - dr.top;
            g_out_k = dh / 480.0f;
            int sharp = !g_opt.smooth || (dw % OW == 0 && dh % 480 == 0 && dw / OW == dh / 480);   /* exact multiples need no filtering */
            SetStretchBltMode(dc, sharp ? COLORONCOLOR : HALFTONE); if (!sharp) SetBrushOrgEx(dc, 0, 0, NULL);
            BITMAPINFO bo = bi; bo.bmiHeader.biWidth = OW;
            StretchDIBits(dc, dr.left, dr.top, dw, dh, 0, 0, OW, 480, out, &bo, DIB_RGB_COLORS, SRCCOPY);
            if (L == 2) {                                         /* the 3D view at the game's full drawing resolution on top */
                static uint32_t vb[WBUF_P * WBUF_H]; int W = g_wide_w, H = g_wide_h;
                if (W > 0 && H > 0) {
                    AcquireSRWLockShared(&g_wide_lock);
                    for (int y = 0; y < H; y++) view_row(vb + y * W, y, W, 0x10000);
                    ReleaseSRWLockShared(&g_wide_lock);
                    for (int i = 0; i < g_vo_n; i++) {            /* the game's own 2D in its view, scaled up (see view_overlay_find) */
                        int X0 = ((WV_W - 320) / 2 + g_vo_x[i]) * W / WV_W, X1 = ((WV_W - 320) / 2 + g_vo_x[i] + 1) * W / WV_W;
                        int Y0 = g_vo_y[i] * H / WV_H, Y1 = (g_vo_y[i] + 1) * H / WV_H;
                        for (int y = Y0; y < Y1 && y < H; y++) for (int x = X0; x < X1 && x < W; x++) vb[y * W + x] = g_vo_c[i];
                    }
                    int vx0 = dr.left + WV_X * dw / OW, vy0 = dr.top + WV_Y * dh / 480, vx1 = dr.left + (WV_X + WV_W) * dw / OW, vy1 = dr.top + (WV_Y + WV_H) * dh / 480;
                    BITMAPINFO bv = bi; bv.bmiHeader.biWidth = W; bv.bmiHeader.biHeight = -H;
                    SetStretchBltMode(dc, g_opt.smooth && (vx1 - vx0 != W) ? HALFTONE : COLORONCOLOR); SetBrushOrgEx(dc, 0, 0, NULL);
                    StretchDIBits(dc, vx0, vy0, vx1 - vx0, vy1 - vy0, 0, 0, W, H, vb, &bv, DIB_RGB_COLORS, SRCCOPY);
                }
                if (doom) {
                    BITMAPINFO bl = bi; bl.bmiHeader.biWidth = DB_W; bl.bmiHeader.biHeight = -DB_H; int bx = dr.left + DB_X * dw / OW, by = dr.top + DB_Y * dh / 480;
                    SetStretchBltMode(dc, sharp ? COLORONCOLOR : HALFTONE); SetBrushOrgEx(dc, 0, 0, NULL);
                    StretchDIBits(dc, bx, by, DB_W * dw / OW, DB_H * dh / 480, 0, 0, DB_W, DB_H, doom, &bl, DIB_RGB_COLORS, SRCCOPY); }
                if (g_tl_ent) {                                   /* the target list over the view's top right corner, on top */
                    enum { LH = TL_HEAD + 11 * TL_ROW + 4 }; static uint32_t lb[TL_W * LH]; int lh = tl_h();
                    for (int y = 0; y < lh; y++) memcpy(lb + y * TL_W, out + (TL_Y0 + y) * OW + TL_CX, TL_W * 4);
                    int lx0 = dr.left + TL_CX * dw / OW, ly0 = dr.top + TL_Y0 * dh / 480, lx1 = dr.left + (TL_CX + TL_W) * dw / OW, ly1 = dr.top + (TL_Y0 + lh) * dh / 480;
                    BITMAPINFO bl = bi; bl.bmiHeader.biWidth = TL_W; bl.bmiHeader.biHeight = -lh;
                    SetStretchBltMode(dc, sharp ? COLORONCOLOR : HALFTONE); SetBrushOrgEx(dc, 0, 0, NULL);
                    StretchDIBits(dc, lx0, ly0, lx1 - lx0, ly1 - ly0, 0, 0, TL_W, lh, lb, &bl, DIB_RGB_COLORS, SRCCOPY);
                }
            }
            cursor_update(hw, vm->bpp == 8, g_paused, dw, OW, dh);
            BitBlt(wdc, 0, 0, bw, bh, dc, 0, 0, SRCCOPY);
            strafe_step();
            g_frames_shown++;
            if (L == 2 && g_fire_shots > 0 && g_frames_shown % 2 == 0) {   /* testing (STTNG_HOST_SHOTFIRE=<prefix>): after Worf fires */
                g_fire_shots--; char fn[300]; snprintf(fn, sizeof fn, "%sfire%u.bmp", getenv("STTNG_HOST_SHOTFIRE"), g_frames_shown); FILE *f = fopen(fn, "wb");
                if (f) { BITMAPFILEHEADER fh = {0x4D42, 54 + OW * 480 * 4, 0, 0, 54}; BITMAPINFOHEADER ih = bi.bmiHeader; ih.biWidth = OW; ih.biHeight = -480;
                         fwrite(&fh, 1, 14, f); fwrite(&ih, 1, 40, f); fwrite(out, 1, OW * 480 * 4, f); fclose(f); }
                int W = g_wide_w, H = g_wide_h; static uint32_t wpx[WBUF_P * WBUF_H];
                AcquireSRWLockShared(&g_wide_lock); for (int y = 0; y < H; y++) view_row(wpx + y * W, y, W, 0x10000); ReleaseSRWLockShared(&g_wide_lock);
                snprintf(fn, sizeof fn, "%sfire%uw.bmp", getenv("STTNG_HOST_SHOTFIRE"), g_frames_shown); f = fopen(fn, "wb");
                if (f) { BITMAPFILEHEADER fh = {0x4D42, 54 + W * H * 4, 0, 0, 54}; BITMAPINFOHEADER ih = bi.bmiHeader; ih.biWidth = W; ih.biHeight = -H;
                         fwrite(&fh, 1, 14, f); fwrite(&ih, 1, 40, f); fwrite(wpx, 1, W * H * 4, f); fclose(f); }
            }
            if (L == 2 && getenv("STTNG_HOST_VIEWDIFF")) {     /* testing: the game drew more than stars into its own view area */
                static DWORD lastsave; int lit = 0;
                for (int y = 24; y < 242; y++) for (int x = 320; x < 638; x++) {
                    if (g_tl_ent && x >= TL_X0 && x < TL_X0 + TL_W && y >= TL_Y0 && y < TL_Y0 + tl_h()) continue;
                    uint32_t p = px[y * 640 + x]; lit += ((p >> 16 & 255) + (p >> 8 & 255) + (p & 255)) > 200; }
                if (lit > 40 && GetTickCount() - lastsave > 700) {
                    lastsave = GetTickCount(); char fn[300]; snprintf(fn, sizeof fn, "%sdiff%u", getenv("STTNG_HOST_VIEWDIFF"), g_frames_shown);
                    LOG("viewdiff: %d lit pixels in the game's view area, frame %u\n", lit, g_frames_shown);
                    for (int k = 0; k < 2; k++) { char f2[320]; snprintf(f2, sizeof f2, "%s%s.bmp", fn, k ? "c" : "r"); FILE *f = fopen(f2, "wb");
                        const uint32_t *src = k ? out : px; int w = k ? OW : 640;
                        if (f) { BITMAPFILEHEADER fh = {0x4D42, 54 + w * 480 * 4, 0, 0, 54}; BITMAPINFOHEADER ih = bi.bmiHeader; ih.biWidth = w; ih.biHeight = -480;
                                 fwrite(&fh, 1, 14, f); fwrite(&ih, 1, 40, f); fwrite(src, 1, w * 480 * 4, f); fclose(f); } }
                }
            }
            if (getenv("STTNG_HOST_PRESENTSTATS")) {             /* testing: log the time of every present whose picture changed */
                static uint32_t lasth; uint32_t h = 2166136261u; for (int i = 0; i < 640 * 480; i += 7) h = (h ^ px[i]) * 16777619u;
                static unsigned loops; loops++;
                if (h != lasth) { LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
                    lasth = h; LOG("present changed t=%.1f mode %x loops %u\n", q.QuadPart * 1000.0 / f.QuadPart, g_cur_mode, loops); loops = 0; }
            }
            const char *shot = getenv("STTNG_HOST_SHOT");     /* STTNG_HOST_SHOT=<prefix>: save frames 120, 360 and 720 as BMPs (no screen capture needed) */
            static int every = -1; if (every < 0) { const char *e = getenv("STTNG_HOST_SHOTEVERY"); every = e ? atoi(e) : 120; if (every < 1) every = 120; }
            static int from = -1; if (from < 0) { const char *e = getenv("STTNG_HOST_SHOTFROM"); from = e ? atoi(e) : 0; }   /* first frame to save */
            static int taconly = -1; if (taconly < 0) taconly = getenv("STTNG_HOST_SHOTTAC") != NULL;   /* only while tactical is up */
            static unsigned nsaved;
            if (shot && (!taconly || g_tactical) && g_frames_shown % every == 0 && g_frames_shown >= (unsigned)from && nsaved++ < (taconly ? 3000u : every == 120 ? 60u : 400u)) {
                char fn[300]; snprintf(fn, sizeof fn, "%s%u.bmp", shot, g_frames_shown);
                FILE *f = fopen(fn, "wb");
                if (f) { BITMAPFILEHEADER fh = {0x4D42, 54 + OW * 480 * 4, 0, 0, 54}; BITMAPINFOHEADER ih = bi.bmiHeader; ih.biWidth = OW; ih.biHeight = -480;
                         fwrite(&fh, 1, 14, f); fwrite(&ih, 1, 40, f); fwrite(out, 1, OW * 480 * 4, f); fclose(f); LOG("saved %s (mode %x) tick %u\n", fn, g_cur_mode, *(volatile uint32_t *)(uintptr_t)0x04149554u); }
                if (L == 2 && getenv("STTNG_HOST_SHOTVIEW")) {  /* testing: also the 3D view at its drawing resolution */
                    int W = g_wide_w, H = g_wide_h; static uint32_t wpx[WBUF_P * WBUF_H];
                    AcquireSRWLockShared(&g_wide_lock); for (int y = 0; y < H; y++) view_row(wpx + y * W, y, W, 0x10000); ReleaseSRWLockShared(&g_wide_lock);
                    snprintf(fn, sizeof fn, "%s%uw.bmp", shot, g_frames_shown); f = fopen(fn, "wb");
                    if (f) { BITMAPFILEHEADER fh = {0x4D42, 54 + W * H * 4, 0, 0, 54}; BITMAPINFOHEADER ih = bi.bmiHeader; ih.biWidth = W; ih.biHeight = -H;
                             fwrite(&fh, 1, 14, f); fwrite(&ih, 1, 40, f); fwrite(wpx, 1, W * H * 4, f); fclose(f); }
                }
            }
        }
        DwmFlush();                                     /* wait for the compositor: one frame per monitor refresh */
    }
    return 0;
}
static void disp_set_mode(unsigned mode, int clear)
{
    if (clear) { memset(g_fb, 0, sizeof g_fb); memset((void *)(uintptr_t)VIDEO_BASE, 0, 0x10000); g_bank = 0; }
    g_cur_mode = mode;
    if (!g_disp_started && find_mode(mode) && !getenv("STTNG_HOST_NODISP")) { g_disp_started = 1; CreateThread(NULL, 0, disp_thread, NULL, 0, NULL); }
}

/* DPMI 0300: simulate a real-mode interrupt. Only the video BIOS is answered. */
static int dpmi_rm_int(CONTEXT *c)
{
    uint8_t *rm = (uint8_t *)(uintptr_t)c->Edi;
    uint8_t intno = (uint8_t)c->Ebx;
    uint32_t *eax = (uint32_t *)(rm + 0x1C), *ecx = (uint32_t *)(rm + 0x18);
    uint16_t es = *(uint16_t *)(rm + 0x22), di = (uint16_t)*(uint32_t *)(rm + 0x00);
    uint8_t *buf = (uint8_t *)(uintptr_t)(((uint32_t)es << 4) + di);
    if (intno == 0x10 && ((*eax >> 8) & 0xFF) == 0x4F) {
        unsigned fn = *eax & 0xFF;
        if (fn == 0) { vbe_info(buf, es, di); *eax = 0x004F; LOG("  VBE 4F00 info -> buffer %04x:%04x\n", es, di); CF_CLEAR(c); return 1; }
        if (fn == 1) { int ok = vbe_modeinfo(buf, *ecx & 0xFFFF); *eax = ok ? 0x004F : 0x014F; LOG("  VBE 4F01 mode %lx -> %s\n", (unsigned long)(*ecx & 0xFFFF), ok ? "ok" : "unsupported"); CF_CLEAR(c); return 1; }
    }
    LOG("  DPMI 0300: unhandled real-mode INT %02Xh AX=%04lX\n", intno, (unsigned long)(*eax & 0xFFFF));
    return 0;
}

/* ---- PIT / port I/O ---- */
static volatile uint32_t g_pit_div = 65536;            /* PIT channel 0 divisor (65536 = 18.2 Hz default) */
static int g_pit_lohi, g_pit_mode_lohi = 1;            /* byte pairing state for channel 0 writes */
static uint32_t io_in(unsigned port, int size)
{
    static unsigned retrace;
    (void)size;
    if (port == 0x3DA) {
        static int plog = -1; static DWORD t0; static unsigned n;
        if (plog < 0) plog = getenv("STTNG_HOST_PORTLOG") != NULL;
        if (plog) { n++; DWORD t = GetTickCount(); if (t - t0 >= 1000) { LOG("  3DA reads/s %u\n", n); n = 0; t0 = t; } }
        retrace++; return ((retrace & 4) ? 8 : 0) | ((retrace & 2) ? 1 : 0);   /* toggling retrace bits */
    }
    if (port == 0x60) return g_key_port;
    { static int plog = -1; static unsigned seen[1024];
      if (plog < 0) plog = getenv("STTNG_HOST_PORTLOG") != NULL;
      if (plog && port < 1024 && ++seen[port] && (seen[port] & (seen[port] - 1)) == 0) LOG("  IN port %03x read %u times\n", port, seen[port]); }
    return 0;
}
static void io_out(unsigned port, int size, uint32_t v)
{
    static unsigned logged;
    (void)size;
    if (port == 0x43) { g_pit_mode_lohi = ((v >> 4) & 3) == 3; if (((v >> 6) & 3) == 0) g_pit_lohi = 0; return; }
    if (port == 0x40) {
        if (!g_pit_lohi) { g_pit_div = (g_pit_div & 0xFF00) | (v & 0xFF); if (g_pit_mode_lohi) g_pit_lohi = 1; else g_pit_div = v & 0xFF ? v & 0xFF : 256; }
        else { g_pit_div = (g_pit_div & 0xFF) | ((v & 0xFF) << 8); g_pit_lohi = 0; if (g_pit_div == 0) g_pit_div = 65536;
               LOG("  PIT channel 0 divisor = %u (%.3f Hz)\n", (unsigned)g_pit_div, 1193182.0 / g_pit_div); }
        return;
    }
    if (port == 0x20 || port == 0xA0 || port == 0x21 || port == 0xA1) return;   /* PIC EOI / mask */
    if (port == 0x3C8 || port == 0x3C9) { disp_pal_write(port, v); return; }
    if (logged++ < 40) LOG("  OUT port %03Xh = %02lX\n", port, (unsigned long)v);
}

/* ---- Timer thread: delivers the game's INT 08h handler at the PIT rate ---- */
static HANDLE g_main_thread;
static uint8_t *g_iret_stub;                           /* default vector target: a single IRETD */
static uint32_t g_isr_vseg[6];                         /* g_vseg as it was when the tick interrupted the game */
static volatile LONG g_isr_active;
static volatile uint32_t g_isr_ret;                    /* where the trampoline resumes the interrupted code */
static uint8_t *g_isr_tramp;
static uint8_t *g_isr_entry;                           /* stub the interrupted thread is sent to first */
static volatile uint8_t g_isr_started;                 /* set by that stub: proves the tick reached the game */
static volatile uint32_t g_isr_handler;                /* the game's INT 08h handler for the current tick */
static volatile unsigned g_ticks_lost;
static volatile unsigned g_ticks_delivered, g_ticks_skipped;

/* ---- Interrupt delivery ----
 * The game's interrupt handlers (INT 08h timer, INT 09h keyboard, the INT 33h mouse callback) must run on the game's own thread.
 * Injecting them from another thread with SetThreadContext is unsafe: if the thread is in the middle of a trap (INT, IN, OUT, a
 * fault) Windows mixes the new context with the old exception and eventually fast-fails the process. So the timer thread only
 * marks events as pending. They are delivered from inside the vectored exception handler, where the context is valid and
 * ours to edit: the game executes a trapping instruction every few microseconds (INT 33h polls, port I/O, ...). If it has
 * not trapped for a while, the timer thread sets the trap flag; the next instruction then raises a single-step exception
 * and the handler delivers. */
static volatile uint32_t g_cb_ax, g_cb_bx, g_cb_cx, g_cb_dx;
static uint8_t *g_cb_entry;                            /* stub: save regs, load callback registers, call [g_isr_handler], restore, iretd */
static volatile LONG g_pend_tick;                      /* a PIT tick is waiting */
static volatile LONGLONG g_pend_since;                 /* QPC when something started waiting */
static volatile LONG g_step_req;                       /* the timer thread has set the trap flag */
static LONGLONG g_qpf;

static int pending_any(void)
{
    return g_pend_tick || (g_kq_head != g_kq_tail && g_vec[9] && g_vec[9] != (uint32_t)(uintptr_t)g_iret_stub) || (g_mpend && g_mcb) || g_sq_head != g_sq_tail || g_call_pend;
}
/* Called with the exception context of the game thread: if an interrupt is due, set the context up to run its handler. */
static void deliver_pending(CONTEXT *c)
{
    if (g_isr_active || !IN_GAME_CODE(c->Eip)) return;
    uint8_t *entry = NULL; uint32_t handler = 0;
    if (g_kq_head != g_kq_tail && g_vec[9] && g_vec[9] != (uint32_t)(uintptr_t)g_iret_stub) {
        g_key_port = g_kq[g_kq_head]; g_kq_head = (g_kq_head + 1) & 127; entry = g_isr_entry; handler = g_vec[9];
    } else if (g_mpend && g_mcb) {
        uint32_t m = g_mpend & g_mcb_mask; g_mpend = 0;
        if (m) { g_cb_ax = m; g_cb_bx = g_mb; g_cb_cx = g_mx; g_cb_dx = g_my; entry = g_cb_entry; handler = g_mcb;
                 static int nlog; if (nlog++ < 10) LOG("mouse callback: mask %x buttons %x at %u,%u -> %08x\n", m, g_mb, g_mx, g_my, handler); }
    }
    if (!entry && g_call_pend) { g_call_pend = 0; entry = g_call_entry; handler = g_call_fn;
        { uint32_t mi = g_call_arg - (uint32_t)g_obj[1].base - 0x7fff0000u;   /* arg 7fff0000+i = name of movie table entry i */
          if (mi < 64) g_call_arg = *(uint32_t *)(uintptr_t)(*(uint32_t *)(uintptr_t)(g_obj[1].base + 0x9a630) + mi * 16 + 4); }
        LOG("test hook: calling game function %08x(%08x)\n", g_call_fn, g_call_arg);
        { uint32_t cnt = *(uint32_t *)(uintptr_t)(g_obj[1].base + 0x9a62c), tab = *(uint32_t *)(uintptr_t)(g_obj[1].base + 0x9a630);
          LOG("  movies flag [9955b]=%u, table:  %u entries at %08x\n", *(uint8_t *)(uintptr_t)(g_obj[1].base + 0x9955b), cnt, tab); LOG("  pack handle [996e0]=%u flag [996c8]=%u ctx [997a4]=%08x\n", *(uint32_t *)(uintptr_t)(g_obj[1].base + 0x996e0), *(uint8_t *)(uintptr_t)(g_obj[1].base + 0x996c8), *(uint32_t *)(uintptr_t)(g_obj[1].base + 0x997a4));
          for (uint32_t i = 0; i < cnt && i < 8 && tab > 0x10000; i++) { uint32_t np = *(uint32_t *)(uintptr_t)(tab + i * 16 + 4); LOG("   [%u] name %08x \"%.20s\" flag %u\n", i, np, np > 0x10000 ? (const char *)(uintptr_t)np : "", ((uint8_t *)(uintptr_t)tab)[i * 16 + 12]); } } }
    if (!entry && g_sq_head != g_sq_tail) {                                  /* streaming-buffer refill callback of the sound driver */
        unsigned h = g_sq_head; uint32_t slot = g_sq[h][0], src = g_sq[h][1]; g_sq_head = (h + 1) & 63;
        if (slot < SND_VOICES && g_voice[slot].cb) { g_sc_a0 = 0; g_sc_a1 = src; g_sc_a2 = slot; entry = g_snd_entry; handler = g_voice[slot].cb; }
    }
    if (!entry && g_pend_tick) {
        LARGE_INTEGER q; QueryPerformanceCounter(&q);
        int masked = !g_vif && (q.QuadPart - g_cli_qpc) < g_qpf / 1000;     /* CLI is only honoured for 1 ms (POPFD can't be seen) */
        uint32_t h8 = g_vec[8];
        if (h8 && h8 != (uint32_t)(uintptr_t)g_iret_stub && !masked) { g_pend_tick = 0; entry = g_isr_entry; handler = h8; g_ticks_delivered++;
            if (g_ticks_delivered <= 8) LOG("timer: tick %u delivered\n", g_ticks_delivered);
            if ((g_ticks_delivered % 200) == 0) LOG("timer: %u ticks delivered, %u skipped\n", g_ticks_delivered, g_ticks_skipped); }
    }
    if (!entry) return;
    uint32_t *sp = (uint32_t *)(uintptr_t)c->Esp;
    g_isr_ret = c->Eip; g_isr_active = 1; memcpy(g_isr_vseg, g_vseg, sizeof g_vseg);
    *--sp = c->EFlags & ~0x100u; *--sp = c->SegCs; *--sp = (uint32_t)(uintptr_t)g_isr_tramp;   /* IRETD frame back to the HLT trampoline */
    c->Esp = (DWORD)(uintptr_t)sp; c->Eip = (DWORD)(uintptr_t)entry; g_isr_handler = handler; g_isr_started = 1;
    if (entry == g_call_entry && handler == g_obj[0].base + 0xa1c6 && getenv("STTNG_HOST_TRACE")) { g_trace_left = 8000000; c->EFlags |= 0x100; }
    g_pend_since = 0;
}
/* For an INT3 handled early in veh (returning without veh_inner): take the timer thread's trap request and deliver what is due,
 * as the end of veh does. */
static void sstep_settle(CONTEXT *c)
{
    if (g_step_req && (c->EFlags & 0x100) && !g_watch_rearm) { c->EFlags &= ~0x100u; g_step_req = 0; }
    deliver_pending(c);
}

/* An instruction that traps to the host by itself (INT, port I/O, CLI/STI/HLT, a segment override or sreg load the host
 * emulates). With the game thread stopped on one, it may already be on its way into the exception (Windows still reports
 * the instruction's address): a trap flag set then fires inside the system's 64-bit exception dispatch, where no handler of
 * ours can take it, and the process dies (0x80000004 at an "unknown" address). No trap is needed there anyway: the
 * instruction's own exception reaches the host, which delivers what is pending. */
static int traps_by_itself(uint32_t eip)
{
    const uint8_t *ip = (const uint8_t *)(uintptr_t)eip; int j = 0;
    while (j < 4 && (ip[j] == 0x66 || ip[j] == 0x67 || ip[j] == 0xF2 || ip[j] == 0xF3 || ip[j] == 0x26 || ip[j] == 0x64 || ip[j] == 0x65)) {
        if (ip[j] == 0x26 || ip[j] == 0x64 || ip[j] == 0x65) return 1;
        j++; }
    uint8_t o = ip[j];
    return o == 0xCD || o == 0xCC || o == 0xCE || (o >= 0xE4 && o <= 0xE7) || (o >= 0xEC && o <= 0xEF) || (o >= 0x6C && o <= 0x6F) ||
           o == 0xFA || o == 0xFB || o == 0xF4 || o == 0x8E || o == 0x9D || o == 0xCF;
}
static DWORD WINAPI timer_thread(LPVOID unused)
{
    LARGE_INTEGER f, now, next; (void)unused;
    QueryPerformanceFrequency(&f); g_qpf = f.QuadPart; QueryPerformanceCounter(&next);
    for (;;) {
        double period = (double)g_pit_div / 1193182.0;
        next.QuadPart += (LONGLONG)(period * (double)f.QuadPart);
        for (;;) {
            QueryPerformanceCounter(&now);
            LONGLONG left = next.QuadPart - now.QuadPart;
            /* Anything waiting for more than 1 ms because the game isn't trapping: make it trap (single-step the next instruction). */
            if (pending_any() && !g_isr_active) {
                if (!g_pend_since) g_pend_since = now.QuadPart;
                else if (now.QuadPart - g_pend_since > f.QuadPart / 1000 && (!g_step_req || now.QuadPart - g_pend_since > f.QuadPart / 100)) {
                    SuspendThread(g_main_thread);
                    CONTEXT cx; cx.ContextFlags = CONTEXT_CONTROL;
                    if (GetThreadContext(g_main_thread, &cx) && IN_GAME_CODE(cx.Eip) && !traps_by_itself(cx.Eip)) {
                        cx.EFlags |= 0x100; SetThreadContext(g_main_thread, &cx); g_step_req = 1; g_pend_since = now.QuadPart;
                    }
                    ResumeThread(g_main_thread);
                }
            }
            if (left <= 0) break;
            if (left > f.QuadPart / 500) Sleep(1); else YieldProcessor();
        }
        QueryPerformanceCounter(&now);
        if (now.QuadPart - next.QuadPart > f.QuadPart / 5) next = now;           /* fell far behind: resync */
        {   static LONGLONG last; static int smp = -1; if (smp < 0) { const char *e = getenv("STTNG_HOST_SAMPLE"); smp = e ? (atoi(e) > 0 ? atoi(e) : 500) : 0; }
            if (smp && now.QuadPart - last > f.QuadPart * smp / 1000) {   /* debugging: where is the game thread? (every N ms) */
                last = now.QuadPart; CONTEXT sx; sx.ContextFlags = CONTEXT_CONTROL;
                SuspendThread(g_main_thread);                           /* no LOG while suspended: the game thread may hold the log lock */
                BOOL got = GetThreadContext(g_main_thread, &sx);
                ResumeThread(g_main_thread);
                if (got) { uint32_t so; const char *sr = region_of(sx.Eip, &so); LOG("  sample: %s+%x isr=%ld\n", sr, so, (long)g_isr_active); }
            } }
        uint32_t handler = g_vec[8];
        if (!handler || handler == (uint32_t)(uintptr_t)g_iret_stub) continue;   /* the game has not hooked INT 08h yet */
        if (g_paused) continue;                                                  /* options panel open: the game's clock stands still */
        if (g_pend_tick) g_ticks_skipped++;                                      /* the previous tick was never taken: coalesce, like a masked PIC */
        g_pend_tick = 1;
    }
    return 0;
}

static void start_timer(void)
{
    uint8_t *page = VirtualAlloc(NULL, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    g_iret_stub = page; page[0] = 0xCF;                                  /* iretd */
    g_isr_tramp = page + 16;                                             /* HLT: faults into the VEH, which resumes the interrupted code */
    g_isr_tramp[0] = 0xF4;
    g_isr_entry = page + 32;                                             /* mov byte [g_isr_started],1 ; jmp [g_isr_handler] (neither changes flags) */
    g_isr_entry[0] = 0xC6; g_isr_entry[1] = 0x05; *(uint32_t *)(g_isr_entry + 2) = (uint32_t)(uintptr_t)&g_isr_started; g_isr_entry[6] = 1;
    g_isr_entry[7] = 0xFF; g_isr_entry[8] = 0x25; *(uint32_t *)(g_isr_entry + 9) = (uint32_t)(uintptr_t)&g_isr_handler;
    {   /* mouse callback stub */
        uint8_t *s = g_cb_entry = page + 64; int n = 0;
        s[n++] = 0xC6; s[n++] = 0x05; *(uint32_t *)(s + n) = (uint32_t)(uintptr_t)&g_isr_started; n += 4; s[n++] = 1;
        s[n++] = 0x60;                                                                   /* pushad */
        s[n++] = 0xA1; *(uint32_t *)(s + n) = (uint32_t)(uintptr_t)&g_cb_ax; n += 4;   /* mov eax,[..] */
        s[n++] = 0x8B; s[n++] = 0x1D; *(uint32_t *)(s + n) = (uint32_t)(uintptr_t)&g_cb_bx; n += 4;
        s[n++] = 0x8B; s[n++] = 0x0D; *(uint32_t *)(s + n) = (uint32_t)(uintptr_t)&g_cb_cx; n += 4;
        s[n++] = 0x8B; s[n++] = 0x15; *(uint32_t *)(s + n) = (uint32_t)(uintptr_t)&g_cb_dx; n += 4;
        s[n++] = 0x0E;                                                                   /* push cs (the callback ends in RETF) */
        s[n++] = 0xFF; s[n++] = 0x15; *(uint32_t *)(s + n) = (uint32_t)(uintptr_t)&g_isr_handler; n += 4;
        s[n++] = 0x61; s[n++] = 0xCF;                                                    /* popad ; iretd -> HLT trampoline */
    }
    {   /* sound callback stub: callback(driver, source, sample) is a far function that ends in RETF */
        uint8_t *s = g_snd_entry = page + 128; int n = 0;
        s[n++] = 0xC6; s[n++] = 0x05; *(uint32_t *)(s + n) = (uint32_t)(uintptr_t)&g_isr_started; n += 4; s[n++] = 1;
        s[n++] = 0x60;                                                                   /* pushad */
        const volatile uint32_t *args[3] = { &g_sc_a2, &g_sc_a1, &g_sc_a0 };
        for (int i = 0; i < 3; i++) { s[n++] = 0xFF; s[n++] = 0x35; *(uint32_t *)(s + n) = (uint32_t)(uintptr_t)args[i]; n += 4; }   /* push dword [..] */
        s[n++] = 0x0E;                                                                   /* push cs */
        s[n++] = 0xFF; s[n++] = 0x15; *(uint32_t *)(s + n) = (uint32_t)(uintptr_t)&g_isr_handler; n += 4;
        s[n++] = 0x83; s[n++] = 0xC4; s[n++] = 0x0C;                                     /* add esp,12 */
        s[n++] = 0x61; s[n++] = 0xCF;                                                    /* popad ; iretd */
    }
    {   /* test hook stub: fn(arg) with a cdecl stack argument and a near return */
        uint8_t *s = g_call_entry = page + 192; int n = 0;
        s[n++] = 0xC6; s[n++] = 0x05; *(uint32_t *)(s + n) = (uint32_t)(uintptr_t)&g_isr_started; n += 4; s[n++] = 1;
        s[n++] = 0x60;
        s[n++] = 0xFF; s[n++] = 0x35; *(uint32_t *)(s + n) = (uint32_t)(uintptr_t)&g_call_arg; n += 4;
        s[n++] = 0xFF; s[n++] = 0x15; *(uint32_t *)(s + n) = (uint32_t)(uintptr_t)&g_isr_handler; n += 4;
        s[n++] = 0x83; s[n++] = 0xC4; s[n++] = 0x04;
        s[n++] = 0x61; s[n++] = 0xCF;
    }
    for (int i = 0; i < 256; i++) g_vec[i] = (uint32_t)(uintptr_t)g_iret_stub;
    if (getenv("STTNG_HOST_NOTIMER")) { LOG("timer thread disabled (STTNG_HOST_NOTIMER)\n"); return; }
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
    CreateThread(NULL, 0, timer_thread, NULL, 0, NULL);
}

/* ---- decoding helpers for emulating faulting instructions ---- */
static DWORD *reg32(CONTEXT *c, int r)
{
    switch (r) { case 0: return &c->Eax; case 1: return &c->Ecx; case 2: return &c->Edx; case 3: return &c->Ebx;
                 case 4: return &c->Esp; case 5: return &c->Ebp; case 6: return &c->Esi; default: return &c->Edi; }
}
/* effective address of a modrm operand at m (modrm byte); returns the number of bytes used by modrm+sib+disp, or -1 for a register operand */
static int modrm_ea(const uint8_t *m, CONTEXT *c, uint32_t *ea)
{
    int mod = m[0] >> 6, rm = m[0] & 7, n = 1; uint32_t a = 0;
    if (mod == 3) return -1;
    if (rm == 4) {
        uint8_t sib = m[n++]; int scale = sib >> 6, idx = (sib >> 3) & 7, base = sib & 7;
        if (idx != 4) a += *reg32(c, idx) << scale;
        if (base == 5 && mod == 0) { a += *(const uint32_t *)(m + n); n += 4; } else a += *reg32(c, base);
    } else if (rm == 5 && mod == 0) { a = *(const uint32_t *)(m + n); n += 4; }
    else a = *reg32(c, rm);
    if (mod == 1) { a += (int8_t)m[n]; n += 1; } else if (mod == 2) { a += *(const uint32_t *)(m + n); n += 4; }
    *ea = a; return n;
}

/* ---- FVF movie decoder: run with segment bases folded in ----
 * The decoder (hand-written asm, obj1 XL_START..XL_END) reaches its frame buffer and tables through ES:, FS: and GS: with
 * selectors from DPMI 0000. Windows gives a 32-bit process no LDT, and emulating each access in the fault handler costs
 * minutes per frame. Instead the range is translated, once per set of segment bases (ES, FS, GS), into a copy where every
 * segment access has the base added to a 32-bit displacement, string instructions get EDI/ESI offset around them, branches
 * are re-targeted and segment loads become UD2 traps. The fault handler switches execution between the original and the
 * translations whenever a segment load changes the bases. Instruction metadata comes from tools/gen_fvf_xlat.py. */
#include "fvf_xlat.h"
struct XlTr { uint32_t es, fs, gs; uint8_t *code; uint32_t size, used; uint32_t map[XL_N + 1]; };
static uint32_t g_xl_clock;
static struct XlTr *g_xl[XL_SLOTS];
static int g_nxl;
static int g_noxlat_v = -1;                                           /* STTNG_HOST_NOXLAT=1: emulate each access instead (slow) */
#define g_noxlat (g_noxlat_v < 0 ? (g_noxlat_v = getenv("STTNG_HOST_NOXLAT") != NULL) : g_noxlat_v)
static int xl_index(uint32_t off)                                     /* index of the instruction starting at obj1 offset, or -1 */
{
    int lo = 0, hi = XL_N - 1;
    while (lo <= hi) { int m = (lo + hi) / 2; if (xl_ins[m].off == off) return m; if (xl_ins[m].off < off) lo = m + 1; else hi = m - 1; }
    return -1;
}
static uint32_t xl_segbase(int seg, uint32_t es, uint32_t fs, uint32_t gs) { return seg == 1 ? es : seg == 4 ? fs : seg == 5 ? gs : 0; }
static int xl_prefixes(const uint8_t *p, int *nseg)                    /* number of prefix bytes; *nseg = ES/FS/GS overrides among them */
{
    int k = 0; *nseg = 0;
    while (p[k] == 0x26 || p[k] == 0x2E || p[k] == 0x36 || p[k] == 0x3E || p[k] == 0x64 || p[k] == 0x65 || p[k] == 0x66 || p[k] == 0x67 ||
           p[k] == 0xF2 || p[k] == 0xF3) { if (p[k] == 0x26 || p[k] == 0x64 || p[k] == 0x65) (*nseg)++; k++; }
    return k;
}
/* emit instruction i of the range (original bytes at src) for the given bases into out (NULL = only measure); returns its size */
static int xl_emit(int i, const uint8_t *src, uint8_t *out, uint32_t outaddr, const struct XlTr *t, uint32_t obase)
{
    uint8_t b[32]; int n = 0, len = xl_ins[i].len, kind = xl_ins[i].kind, nseg;
    uint32_t base = xl_segbase(xl_ins[i].seg, t->es, t->fs, t->gs);
    int npre = xl_prefixes(src, &nseg);
#define TGT_ABS(o) ((o) >= XL_START && (o) < XL_END && xl_index(o) >= 0 ? (uint32_t)(uintptr_t)t->code + t->map[xl_index(o)] : obase + (o))
    if (kind == K_SEGMEM && !(xl_ins[i].seg == 4 && !base)) {
        int a = xl_ins[i].a, mod = src[a] >> 6, rm = src[a] & 7, sib = (rm == 4), dpos = xl_ins[i].b, dsz = xl_ins[i].c;
        int32_t disp = dsz == 1 ? (int8_t)src[dpos] : dsz == 4 ? *(const int32_t *)(src + dpos) : 0;
        int after = dsz ? dpos + dsz : a + 1 + sib;
        for (int q = 0; q < a; q++) if (q >= npre || !(src[q] == 0x26 || src[q] == 0x64 || src[q] == 0x65)) b[n++] = src[q];
        int nobase = (mod == 0 && rm == 5) || (mod == 0 && sib && (src[a + 1] & 7) == 5);
        b[n++] = nobase ? src[a] : (uint8_t)((src[a] & 0x3F) | 0x80);              /* mod 10: [base + disp32] */
        if (sib) b[n++] = src[a + 1];
        *(uint32_t *)(b + n) = (uint32_t)disp + base; n += 4;
        for (int q = after; q < len; q++) b[n++] = src[q];
    } else if (kind == K_MOFFS) {
        for (int q = 0; q < len; q++) if (q >= npre || !(src[q] == 0x26 || src[q] == 0x64 || src[q] == 0x65)) b[n++] = src[q];
        *(uint32_t *)(b + xl_ins[i].a - nseg) += base;
    } else if (kind == K_JCC || kind == K_JMP || kind == K_CALL) {
        int sz = kind == K_JCC ? 6 : 5;
        if (kind == K_JCC) { b[n++] = 0x0F; b[n++] = 0x80 + xl_ins[i].a; } else b[n++] = kind == K_JMP ? 0xE9 : 0xE8;
        *(uint32_t *)(b + n) = out ? TGT_ABS(xl_ins[i].tgt) - (outaddr + sz) : 0; n += 4;
    } else if (kind == K_LOOP) {                                        /* loop/jecxz rel8: "op +2; jmp +5; jmp rel32" */
        b[n++] = xl_ins[i].a; b[n++] = 2; b[n++] = 0xEB; b[n++] = 5; b[n++] = 0xE9;
        *(uint32_t *)(b + n) = out ? TGT_ABS(xl_ins[i].tgt) - (outaddr + 9) : 0; n += 4;
    } else if (kind == K_SREG) {                                        /* segment load: trap so the handler can switch bases */
        b[n++] = 0x0F; b[n++] = 0x0B; while (n < len) b[n++] = 0x90;
    } else if (kind == K_STR) {
        uint32_t db = xl_ins[i].a ? t->es : 0, sb = xl_ins[i].b ? xl_segbase(xl_ins[i].seg, t->es, t->fs, t->gs) : 0;
        if (db) { b[n++] = 0x8D; b[n++] = 0xBF; *(uint32_t *)(b + n) = db; n += 4; }    /* lea edi, [edi + base] (keeps flags) */
        if (sb) { b[n++] = 0x8D; b[n++] = 0xB6; *(uint32_t *)(b + n) = sb; n += 4; }
        for (int q = 0; q < len; q++) if (q >= npre || !(src[q] == 0x26 || src[q] == 0x64 || src[q] == 0x65)) b[n++] = src[q];
        if (db) { b[n++] = 0x8D; b[n++] = 0xBF; *(uint32_t *)(b + n) = (uint32_t)-(int32_t)db; n += 4; }
        if (sb) { b[n++] = 0x8D; b[n++] = 0xB6; *(uint32_t *)(b + n) = (uint32_t)-(int32_t)sb; n += 4; }
    } else {                                                            /* K_COPY, K_JTAB (table fixed up by the caller), FS with base 0 */
        memcpy(b, src, len); n = len;
    }
#undef TGT_ABS
    if (out) memcpy(out, b, n);
    return n;
}
static struct XlTr *xl_get(uint32_t es, uint32_t fs, uint32_t gs)
{
    for (int i = 0; i < g_nxl; i++) if (g_xl[i] && g_xl[i]->es == es && g_xl[i]->fs == fs && g_xl[i]->gs == gs) { g_xl[i]->used = ++g_xl_clock; return g_xl[i]; }
    int slot = g_nxl;
    if (g_nxl >= XL_SLOTS) {
        /* every movie allocates new buffers, so new base sets keep coming: reuse the least recently used slot (an old movie's;
         * the recent ones may still have return addresses on the stack) */
        slot = 0; for (int i = 1; i < g_nxl && g_xl[slot]; i++) if (!g_xl[i] || g_xl[i]->used < g_xl[slot]->used) slot = i;
        if (g_xl[slot] && g_xl_clock - g_xl[slot]->used < 64) return NULL;
        free(g_xl[slot]); g_xl[slot] = NULL;
    }
    uint32_t obase = (uint32_t)g_obj[0].base;
    struct XlTr *t = calloc(1, sizeof *t); t->es = es; t->fs = fs; t->gs = gs;
    uint32_t size = 0;
    for (int i = 0; i < XL_N; i++) { t->map[i] = size; size += xl_emit(i, (const uint8_t *)(uintptr_t)(obase + xl_ins[i].off), NULL, 0, t, obase); }
    t->map[XL_N] = size;
    uint32_t tabs = (size + 15) & ~15u, tabsize = 0;
    for (int i = 0; i < XL_N; i++) if (xl_ins[i].kind == K_JTAB) tabsize += 1024 * 4;
    t->size = tabs + tabsize;
    if (!g_xl_region) g_xl_region = VirtualAlloc(NULL, XL_SLOT * XL_SLOTS, MEM_RESERVE, PAGE_NOACCESS);
    t->code = (g_xl_region && t->size <= XL_SLOT) ? VirtualAlloc(g_xl_region + XL_SLOT * slot, XL_SLOT, MEM_COMMIT, PAGE_EXECUTE_READWRITE) : NULL;
    if (!t->code) { LOG("  movie decoder: no room for another translation\n"); free(t); return NULL; }
    for (int i = 0; i < XL_N; i++)
        xl_emit(i, (const uint8_t *)(uintptr_t)(obase + xl_ins[i].off), t->code + t->map[i], (uint32_t)(uintptr_t)t->code + t->map[i], t, obase);
    for (int i = 0, tn = 0; i < XL_N; i++) {                           /* jump tables: copy with entries re-targeted */
        if (xl_ins[i].kind != K_JTAB) continue;
        uint32_t *dp = (uint32_t *)(t->code + t->map[i] + xl_ins[i].b);
        const uint32_t *old = (const uint32_t *)(uintptr_t)*dp; uint32_t *nt = (uint32_t *)(t->code + tabs) + 1024 * tn++; int cnt = 0;
        /* The table's size is not known (some are indexed by a byte offset, and neighbouring tables run together, with unused
         * zero entries in between): entries into the range are re-targeted, zeros and other code pointers kept, and the copy
         * stops at the first value that is neither. */
        for (; cnt < 256; cnt++) {
            uint32_t e = old[cnt], o = e - obase; int ix = (o >= XL_START && o < XL_END) ? xl_index(o) : -1;
            if (ix >= 0) nt[cnt] = (uint32_t)(uintptr_t)t->code + t->map[ix];
            else if (!e || (o < g_obj[0].vsize && !(o >= XL_START && o < XL_END))) nt[cnt] = e;
            else break;
        }
        *dp = (uint32_t)(uintptr_t)nt;
        LOG("  movie decoder: jump table at obj1+%x has %d entries\n", xl_ins[i].off, cnt);
    }
    FlushInstructionCache(GetCurrentProcess(), t->code, t->size);
    if (getenv("STTNG_HOST_XLDUMP")) {                                /* debugging: code + map, for offline disassembly */
        char fn[64]; snprintf(fn, sizeof fn, "xl%02d_%08x.bin", g_nxl, (uint32_t)(uintptr_t)t->code);
        FILE *f = fopen(fn, "wb"); if (f) { fwrite(t->code, 1, t->size, f); fclose(f); }
        snprintf(fn, sizeof fn, "xl%02d.map", g_nxl);
        f = fopen(fn, "wb"); if (f) { fwrite(t->map, 4, XL_N + 1, f); fclose(f); }
    }
    LOG("  movie decoder translated for ES=%08x FS=%08x GS=%08x: %u bytes at %p\n", es, fs, gs, size, (void *)t->code);
    t->used = ++g_xl_clock;
    g_xl[slot] = t; if (slot == g_nxl) g_nxl++;
    return t;
}
/* continue at original obj1 offset o (an instruction start in the range) under the current segment bases; 0 if not possible */
static int xl_go(CONTEXT *c, uint32_t o)
{
    int ix = xl_index(o);
    if (ix < 0) return 0;
    struct XlTr *t = xl_get(g_vseg[0], g_vseg[4], g_vseg[5]);
    if (!t) return 0;
    c->Eip = (uint32_t)(uintptr_t)t->code + t->map[ix];
    return 1;
}
static struct XlTr *xl_find(uint32_t eip, int *ix)                    /* translation containing eip, and the instruction index */
{
    for (int i = 0; i < g_nxl; i++) {
        struct XlTr *t = g_xl[i]; if (!t) continue; uint32_t b = (uint32_t)(uintptr_t)t->code;
        if (eip < b || eip >= b + t->map[XL_N]) continue;
        uint32_t o = eip - b; int lo = 0, hi = XL_N - 1;
        while (lo < hi) { int m = (lo + hi + 1) / 2; if (t->map[m] <= o) lo = m; else hi = m - 1; }
        *ix = lo; return t;
    }
    return NULL;
}
static void xl_framedump(uint32_t site)                               /* STTNG_HOST_FRAMEDUMP=N: write the previous decoded frame (FS buffer) at each decoder entry */
{
    static int n, max = -1; if (max < 0) { const char *e = getenv("STTNG_HOST_FRAMEDUMP"); max = e ? atoi(e) : 0; }
    if (site != 0xd57c6 || n >= max || !g_vseg[4]) return;
    char fn[64]; snprintf(fn, sizeof fn, "fd%04d.bin", n++);
    FILE *f = fopen(fn, "wb");                                        /* 64 KB of the previous frame (FS), then 64 KB of the GS table */
    if (f) { fwrite((void *)(uintptr_t)g_vseg[4], 1, 0xFFC0, f); if (g_vseg[5]) fwrite((void *)(uintptr_t)g_vseg[5], 1, 0xFFC0, f); fclose(f); }
}
static void xl_set_sreg(int sreg, uint32_t v)
{
    if (sreg >= 6) return;
    g_vseg[sreg] = (v >= FAKE_SEL_BASE && v < FAKE_SEL_BASE + 8 * 64) ? g_fake_base[(v - FAKE_SEL_BASE) / 8] : 0;
}

/* ---- Sound: host replacements for the HMI SOS library functions compiled into the game ----
 * The game's own code (sounds.cpp) decodes ADPCM and calls the SOS library, which would talk to a 16-bit .386 driver. Each library
 * entry point is overwritten with "INT 2Bh; RET" and answered here. Arguments are cdecl-style on the stack ([esp] = return). */
static const struct { uint32_t off; const char *name; } g_hmi[] = {
    { 0xa5d81, "InitSystem" }, { 0xa5ded, "a5ded" }, { 0xa5e19, "InitDriver" }, { 0xa6b9f, "a6b9f" }, { 0xa5a2d, "a5a2d" },
    { 0xa5bd7, "a5bd7" }, { 0xa66d2, "a66d2" }, { 0xa5167, "GetPosition" }, { 0xa5231, "SetVolume" }, { 0xa6c6f, "SampleDone" },
    { 0xa3dc0, "StopSample" }, { 0xa37ac, "StartSample" }, { 0xa5577, "a5577" }, { 0xa3e6d, "ContinueSample" },
};
static int hmi_call(CONTEXT *c)
{
    uint32_t site = c->Eip - (uint32_t)g_obj[0].base; const char *nm = "?";
    for (unsigned i = 0; i < sizeof g_hmi / sizeof *g_hmi; i++) if (g_hmi[i].off == site) nm = g_hmi[i].name;
    const uint32_t *a = (const uint32_t *)(uintptr_t)c->Esp;
    static int n; if (n++ < 60) LOG("HMI %s(%x, %x, %x, %x, %x, %x)\n", nm, a[1], a[2], a[3], a[4], a[5], a[6]);
    if (!strcmp(nm, "StartSample")) {                 /* a[2] -> sample struct: +0 data, +8 length in bytes, +0x14 volume, +0x1c refill callback */
        const uint8_t *st = (const uint8_t *)(uintptr_t)a[2];
        uint32_t data = *(const uint32_t *)st, len = *(const uint32_t *)(st + 8), vol = *(const uint32_t *)(st + 0x14), cb = *(const uint32_t *)(st + 0x1c);
        int slot = -1; for (int i = 0; i < SND_VOICES; i++) if (!g_voice[i].active) { slot = i; break; }
        static int nl; nl++;
        {   static uint32_t seenf[32]; static int nsf; uint32_t fl = *(const uint32_t *)(st + 0x28); int f = 0;
            for (int q = 0; q < nsf; q++) if (seenf[q] == fl) f = 1;
            if (!f && nsf < 32) { seenf[nsf++] = fl; if (nl > 40) nl = 40; }           /* always show the first sample of each flag value */ }
        if (*(const uint32_t *)(st + 0x28) == 0x100) { LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
            LOG("  movie sound starts, %u bytes per frame, t=%.1f\n", *(const uint32_t *)(uintptr_t)(g_obj[1].base + 0x9974c), q.QuadPart * 1000.0 / f.QuadPart); }
        if (getenv("STTNG_HOST_SNDDUMP") && !cb && len > 64) {      /* debugging: save one-shot samples as raw files */
            static int nd; char fn[64]; snprintf(fn, sizeof fn, "snd%02d_%x.raw", nd++, *(const uint32_t *)(st + 0x28));
            FILE *f = fopen(fn, "wb"); if (f) { fwrite((const void *)(uintptr_t)data, 1, len, f); fclose(f); } }
        if (nl <= 40) { LOG("  StartSample: data %08x len %u vol %x cb %08x flags %x -> slot %d  st:", data, len, vol, cb, *(const uint32_t *)(st + 0x28), slot);
            for (int q = 0; q < 0x40; q += 4) LOG(" %x", *(const uint32_t *)(st + q)); LOG("\n"); }
        if (nl <= 40) { const uint8_t *dd = (const uint8_t *)(uintptr_t)data; char hx[100]; int hn = 0;
            for (int q = 0; q < 24 && len > (uint32_t)q; q++) hn += snprintf(hx + hn, sizeof hx - hn, "%02x", dd[q]);
            LOG("    data: %s  (+0x10 %08x +0x18 %08x +0x20 %08x +0x24 %08x +0x2c %08x)\n", hx, *(const uint32_t *)(st + 0x10), *(const uint32_t *)(st + 0x18),
                *(const uint32_t *)(st + 0x20), *(const uint32_t *)(st + 0x24), *(const uint32_t *)(st + 0x2c)); }
        if (slot < 0 || len < 4) { c->Eax = slot < 0 ? 0xFFFFFFFFu : 0; return 1; }
        struct Voice *v = &g_voice[slot]; v->active = 0; v->data = (const int16_t *)(uintptr_t)data; v->len = len; v->pos = 0;
        v->vol = vol > 0x7fff ? 0x7fff : (int)vol; v->cb = cb; v->nn = 0; v->toggle = 0; v->starved = 0; v->done = 0; v->lastpos = 0; v->early = 0;
        /* Start flags seen: 0x100 movie sound (8-bit mono), 0x300 music (16-bit mono), 0x110 streamed sounds such as doors
         * (16-bit stereo; it was taken for 8-bit and played as raw noise), 0x4110 one-shot effects (16-bit stereo). */
        v->bits8 = !(*(const uint32_t *)(st + 0x28) & 0x4210);
        v->stereo = !v->bits8 && (*(const uint32_t *)(st + 0x28) & 0x10); /* effects (0x4110) are stereo: checked on a door sound, each
                                                                          * channel smooth on its own; played as mono they came out at
                                                                          * double speed with a loud high-pitched tone */
        v->active = 1;
        c->Eax = slot; return 1;
    }
    if (!strcmp(nm, "ContinueSample")) {              /* a[2] = slot, a[3] -> new sample struct: replace the buffer that is playing */
        const uint8_t *st = (const uint8_t *)(uintptr_t)a[3]; uint32_t slot = a[2];
        if (slot < SND_VOICES) { struct Voice *v = &g_voice[slot]; uint32_t len = *(const uint32_t *)(st + 8);
            static int nl2; if (nl2++ < 20) LOG("  ContinueSample slot %u: data %08x len %u\n", slot, *(const uint32_t *)st, len);
            const int16_t *d = (const int16_t *)(uintptr_t)*(const uint32_t *)st;
            if (v->nn < 2) { v->ndata[v->nn] = d; v->nlen[v->nn] = len; v->nn++; } }
        c->Eax = 0; return 1; }
    if (!strcmp(nm, "StopSample"))  { if (a[2] < SND_VOICES) g_voice[a[2]].active = 0; c->Eax = 0; return 1; }
    if (!strcmp(nm, "SampleDone"))  { c->Eax = a[2] >= SND_VOICES ? 0xA : !g_voice[a[2]].active; return 1; }
    if (!strcmp(nm, "GetPosition")) { /* bytes played since StartSample: the movie player derives its frame clock from it */
        struct Voice *v = a[2] < SND_VOICES ? &g_voice[a[2]] : NULL;
        c->Eax = v && v->active ? v->done + (v->starved ? 0 : (uint32_t)((v->pos >> 16) * (v->bits8 ? 1 : v->stereo ? 4 : 2))) : 0;
        static int posall = -1; if (posall < 0) posall = getenv("STTNG_HOST_POSALL") != NULL;
        if (v && v->active && (v->bits8 || posall)) {   /* movies only: they pace frames by it */
            /* The mixer runs ahead of the speaker by the queued buffers and moves in 23 ms steps, and waveOut's play position moves
             * in coarse, uneven steps: report the voice's position at the moment that is being heard now, from a clock that runs
             * smoothly on the performance counter and is pulled gently towards the device. Never go backwards. */
            double heard = snd_heard_frames(); uint32_t mixed = g_mixed_frames;
            double behind = (double)mixed - heard; if (behind < 0) behind = 0; if (behind > 44100) behind = 44100;
            double bpf = (v->bits8 ? 1 : 2) / 2.0;                         /* source bytes per 44.1 kHz output frame */
            double pd = (double)c->Eax - behind * bpf; uint32_t p = pd > 0 ? (uint32_t)pd : 0;
            { static DWORD tl; static int pl = -1; if (pl < 0) pl = getenv("STTNG_HOST_POSLOG") != NULL;
              if (pl && GetTickCount() - tl > 250) { tl = GetTickCount(); LOG("  pos: raw %lu behind %.0f frames -> %u (last %u)\n", c->Eax, behind, p, v->lastpos); } }
            if (p < v->lastpos) p = v->lastpos;
            v->lastpos = p; c->Eax = p;
        }
        { static int fk = -1; static uint32_t fpos; if (fk < 0) { const char *e = getenv("STTNG_HOST_FAKEPOS"); fk = e ? atoi(e) : 0; }
          if (fk) c->Eax = fpos += fk; }                               /* debugging: a clock that advances per call, not in real time */
        return 1; }
    if (!strcmp(nm, "SetVolume"))   { if (a[2] < SND_VOICES) g_voice[a[2]].vol = a[3] > 0x7fff ? 0x7fff : (int)a[3]; c->Eax = 0; return 1; }
    if (!strcmp(nm, "InitDriver")) {      /* the game keeps a far "service" entry from the driver and calls it every frame: give it a RETF */
        static uint8_t *stub; if (!stub) { stub = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE); stub[0] = 0xCB; }
        uint8_t *S = (uint8_t *)(uintptr_t)a[4]; *(uint32_t *)(S + 0x1c) = (uint32_t)(uintptr_t)stub; *(uint16_t *)(S + 0x20) = (uint16_t)c->SegCs;
        c->Eax = 0; return 1;
    }
    c->Eax = 0; return 1;
}

/* Software interrupts the game makes. Return 1 when handled (the caller steps over the INT). */
static int dos_int(uint8_t n, CONTEXT *c)
{
    unsigned ax = c->Eax & 0xFFFF, ah = ax >> 8;
    if (n == 0x21) {
        switch (ah) {
        case 0x30: SET_AX(c, 0x0005); return 1;                         /* DOS version 5.0 */
        case 0xFF: SET_AX(c, 0x0001); return 1;                         /* DOS/4G identify (AL != 0 = present) */
        case 0x4C: LOG("program exit, code %lu\n", c->Eax & 0xFF); ExitProcess(c->Eax & 0xFF);
        default: return dos21(c);
        }
    } else if (n == 0x2B) {                                              /* HMI library replacement */
        return hmi_call(c);
    } else if (n == 0x2A) {                                              /* (was INT 29h) print the character in AL */
        static char line[256]; static int len;
        char ch = (char)(c->Eax & 0xFF);
        if (ch == '\n' || len == (int)sizeof line - 1) { line[len] = 0; LOG("  console: %s\n", line); len = 0; } else if (ch != '\r') line[len++] = ch;
        return 1;
    } else if (n == 0x33) {                                              /* mouse driver */
        if (ax == 0x0000) { SET_AX(c, 0xFFFF); c->Ebx = (c->Ebx & ~0xFFFFu) | 2; return 1; }   /* installed, 2 buttons */
        if (ax == 0x0003) { c->Ebx = g_mb; c->Ecx = g_mx; c->Edx = g_my; return 1; }          /* position and buttons */
        if (ax == 0x0005 || ax == 0x0006) {                                                   /* button press / release data */
            int bt = c->Ebx & 1, k = ax == 0x0006; SET_AX(c, g_mb);
            c->Ebx = g_mcount[k][bt]; g_mcount[k][bt] = 0; c->Ecx = g_mpos[k][bt][0]; c->Edx = g_mpos[k][bt][1]; return 1; }
        if (ax == 0x0004) { g_mpend |= 1; return 1; }                                         /* set position: no, tell the game where the pointer really is */
        if (ax == 0x000C) { g_mcb = c->Edx; g_mcb_mask = c->Ecx & 0xFFFF; return 1; }         /* user callback + mask */
        if (ax == 0x000B) { c->Ecx = 0; c->Edx = 0; return 1; }                               /* motion counters */
        return 1;                                                        /* everything else: accept, no effect */
    } else if (n == 0x10) {                                              /* video BIOS, called from protected mode */
        if (ah == 0x4F) {
            unsigned fn = ax & 0xFF;
            if (fn == 0x02) { LOG("  VBE 4F02 set mode %lx\n", c->Ebx & 0x7FFF); disp_set_mode(c->Ebx & 0x7FFF, !(c->Ebx & 0x8000)); SET_AX(c, 0x004F); return 1; }
            if (fn == 0x05) {                                            /* window position: bank switch */
                if (!((c->Ebx >> 8) & 0xFF) && combat_frame_early(c->Edx & 0xFFFF)) { Sleep(1); g_int_retry = 1; return 1; }
                if ((c->Ebx >> 8) & 0xFF) c->Edx = (c->Edx & ~0xFFFFu) | g_bank; else disp_bank(c->Edx & 0xFFFF);
                SET_AX(c, 0x004F); return 1;
            }
        }
        if (ax == 0x0003 || ah == 0x00) { LOG("  INT 10h set video mode %02lx\n", c->Eax & 0xFF); return 1; }
        if (ah == 0x0F) { SET_AX(c, 0x5003); c->Ebx &= 0xFFFF00FF; return 1; }   /* get video mode: 80 cols, mode 3 */
    } else if (n == 0x31) {                                              /* DPMI */
        switch (ax) {
        case 0x0006: {                                                   /* segment base */
            uint32_t sv = c->Ebx & 0xFFFF, b = 0;
            if (sv >= FAKE_SEL_BASE && sv < FAKE_SEL_BASE + 8 * 64) b = g_fake_base[(sv - FAKE_SEL_BASE) / 8];
            c->Ecx = b >> 16; c->Edx = b & 0xFFFF; CF_CLEAR(c); return 1;
        }
        case 0x0007: {                                                   /* set base: our fake selectors remember it */
            uint32_t sv = c->Ebx & 0xFFFF;
            if (sv >= FAKE_SEL_BASE && sv < FAKE_SEL_BASE + 8 * 64) g_fake_base[(sv - FAKE_SEL_BASE) / 8] = (c->Ecx << 16) | (c->Edx & 0xFFFF);
            CF_CLEAR(c); return 1;
        }
        case 0x0003: SET_AX(c, 8); CF_CLEAR(c); return 1;                 /* selector increment */
        case 0x0008: case 0x0009: CF_CLEAR(c); return 1;                 /* limit/rights: flat model, ignore */
        case 0x0100: {                                                   /* allocate DOS memory: BX paragraphs */
            uint32_t a = pool_alloc((c->Ebx & 0xFFFF) * 16);
            int fs = a ? fake_alloc(1) : -1;
            if (fs < 0) { CF_SET(c); SET_AX(c, 8); c->Ebx = (POOL_END - g_pool_top) / 16; return 1; }
            g_fake_base[fs] = a;
            SET_AX(c, a >> 4); c->Edx = FAKE_SEL_BASE + 8 * fs; CF_CLEAR(c);
            LOG("  DOS memory block %lu paragraphs at 0x%x (segment %04x, fake selector %04lx)\n", c->Ebx & 0xFFFF, a, a >> 4, c->Edx);
            return 1;
        }
        case 0x0101: fake_free(c->Edx & 0xFFFF); CF_CLEAR(c); return 1;        /* free DOS memory (the pool itself is never reused) */
        case 0x0300: return dpmi_rm_int(c);                                    /* simulate real-mode interrupt */
        case 0x0000: {                                                   /* allocate CX descriptors -> fake selectors (base 0 until set) */
            unsigned cnt = c->Ecx & 0xFFFF;
            int fs = cnt ? fake_alloc(cnt) : -1;
            if (fs < 0) { LOG("  DPMI 0000: out of fake selectors (%u wanted)\n", cnt); CF_SET(c); SET_AX(c, 0x8011); return 1; }
            SET_AX(c, FAKE_SEL_BASE + 8 * fs);
            CF_CLEAR(c); return 1;
        }
        case 0x0001: fake_free(c->Ebx & 0xFFFF); CF_CLEAR(c); return 1;        /* free descriptor */
        case 0x0200: c->Ecx = 0xF000; c->Edx = 0xFEA5; CF_CLEAR(c); return 1;  /* get real-mode vector: fake BIOS entry */
        case 0x0201: CF_CLEAR(c); return 1;                                    /* set real-mode vector: ignored */
        case 0x000A: { uint16_t ds; __asm__ volatile ("movw %%ds, %0" : "=r"(ds)); SET_AX(c, ds); CF_CLEAR(c); return 1; }   /* alias of code selector -> flat data selector */
        case 0x0900: SET_AX(c, g_vif); g_vif = 0; CF_CLEAR(c); return 1;     /* get and disable virtual interrupt state */
        case 0x0901: SET_AX(c, g_vif); g_vif = 1; CF_CLEAR(c); return 1;     /* get and enable */
        case 0x0902: SET_AX(c, g_vif); CF_CLEAR(c); return 1;                /* get state */
        case 0x0600: case 0x0601: case 0x0602: case 0x0603: CF_CLEAR(c); return 1;   /* lock/unlock memory, mark pageable: no-ops */
        case 0x0604: c->Ebx = 0; c->Ecx = 0x1000; CF_CLEAR(c); return 1;            /* page size */
        case 0x0501: {                                                   /* allocate memory block */
            uint32_t size = (c->Ebx << 16) | (c->Ecx & 0xFFFF);
            { static int winit; if (!winit) { winit = 1; const char *e = getenv("STTNG_HOST_WATCH"); if (e) g_watch = strtoul(e, NULL, 16); } }
            /* deterministic addresses (bump allocator) make runs comparable; fall back to anywhere */
            /* Back the block up to a 64 KB boundary, with at least 64 KB spare after its end: the game's copy routines read a few bytes
             * past the end of a buffer (harmless under DOS, where the memory is simply there; here it crashed on the TACTICAL
             * button, a REP MOVSD reading 3 bytes into the next, uncommitted page). */
            uint32_t span = (size + 0x10000 + 0xFFFF) & ~0xFFFFu;     /* at least 64 KB spare after the end */
            void *p = VirtualAlloc((void *)(uintptr_t)g_dpmi_next, span, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (p) g_dpmi_next += span;
            else p = VirtualAlloc(NULL, size + 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!p) { CF_SET(c); SET_AX(c, 0x8012); return 1; }
            uint32_t a = (uint32_t)(uintptr_t)p;
            LOG("  DPMI alloc %u bytes -> %08x\n", size, a);
            if (g_watch >= a && g_watch < a + size) { DWORD old; VirtualProtect((void *)(uintptr_t)(g_watch & ~0xFFFu), 0x1000, PAGE_READONLY, &old); LOG("  watching %08x\n", g_watch); }
            c->Ebx = a >> 16; c->Ecx = a & 0xFFFF; c->Esi = a >> 16; c->Edi = a & 0xFFFF; CF_CLEAR(c);
            return 1;
        }
        case 0x0502: { void *p = (void *)(uintptr_t)((c->Esi << 16) | (c->Edi & 0xFFFF)); VirtualFree(p, 0, MEM_RELEASE); CF_CLEAR(c); return 1; }
        case 0x0500: {                                                   /* free memory information */
            uint32_t *m = (uint32_t *)(uintptr_t)c->Edi;
            for (int i = 0; i < 12; i++) m[i] = 0xFFFFFFFF;
            m[0] = 0x10000000; m[1] = m[2] = m[3] = m[4] = m[5] = m[6] = 0x10000; CF_CLEAR(c); return 1;
        }
        case 0x0204: c->Ecx = 0x23; c->Edx = g_vec[c->Ebx & 0xFF]; CF_CLEAR(c); return 1;   /* get PM interrupt vector */
        case 0x0205: g_vec[c->Ebx & 0xFF] = c->Edx; CF_CLEAR(c); return 1;                  /* set PM interrupt vector */
        }
    }
    return 0;
}

/* The INT3 at obj1+0x7c1e4 (ship update, see the patch at start-up): scale the frame's three turn amounts by the elapsed time
 * so that a ship turns per second what it turned per frame at 20 frames a second (times the TURN SPEED option), keep each
 * ship's rounding remainder so slow turns at high frame rates are not lost, store them where the game would, and continue
 * after the game's own rounding code. */
static void turn_scale(CONTEXT *c)
{
    static struct { uint32_t obj; float res[3]; } tab[64]; static unsigned next;
    uint32_t obj = *(uint32_t *)(uintptr_t)(c->Ebp - 0x14);
    float dt = *(float *)(uintptr_t)(c->Ebp - 0x24);                     /* seconds since this ship's last update (game clock) */
    float k = dt * 20.0f * (float)g_opt.turn / 100.0f;
    static const int src[3] = { 4, 0xc, 8 };
    int s = -1; for (int i = 0; i < 64; i++) if (tab[i].obj == obj) { s = i; break; }
    if (s < 0) { s = next++ & 63; tab[s].obj = obj; tab[s].res[0] = tab[s].res[1] = tab[s].res[2] = 0; }
    for (int i = 0; i < 3; i++) {
        float t = *(float *)(uintptr_t)(c->Ebp - src[i]) * k + tab[s].res[i];
        int o = (int)lrintf(t);
        tab[s].res[i] = t - (float)o;
        *(int32_t *)(uintptr_t)(obj + 0x18 + 4 * i) = o;
    }
    c->Eip = g_obj[0].base + 0x7c20e;
}
static LONG CALLBACK veh_inner(EXCEPTION_POINTERS *ep)
{
    CONTEXT *c = ep->ContextRecord;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_SINGLE_STEP && g_watch_rearm) {          /* debugging aid: write watch, step finished */
        DWORD old; g_watch_rearm = 0;
        LOG("    -> [%08x] now %08x\n", g_watch, *(uint32_t *)(uintptr_t)g_watch);
        VirtualProtect((void *)(uintptr_t)(g_watch & ~0xFFFu), 0x1000, PAGE_READONLY, &old);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_ACCESS_VIOLATION && g_watch && ep->ExceptionRecord->ExceptionInformation[0] == 1 &&
        (ep->ExceptionRecord->ExceptionInformation[1] & ~0xFFFu) == (g_watch & ~0xFFFu)) {
        DWORD old; uint32_t woff; const char *wreg = region_of(c->Eip, &woff);
        uint32_t wa = (uint32_t)ep->ExceptionRecord->ExceptionInformation[1];
        if (wa >= g_watch && wa < g_watch + 4)
            LOG("WATCH write to %08x at %s+0x%x  EAX=%08lX EBX=%08lX ECX=%08lX EDX=%08lX ESI=%08lX EDI=%08lX EBP=%08lX [was %08x]\n",
                wa, wreg, woff, c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, *(uint32_t *)(uintptr_t)g_watch);
        VirtualProtect((void *)(uintptr_t)(g_watch & ~0xFFFu), 0x1000, PAGE_READWRITE, &old);
        c->EFlags |= 0x100; g_watch_rearm = 1;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_PRIV_INSTRUCTION && code != EXCEPTION_ILLEGAL_INSTRUCTION) {
        uint32_t qo; const char *qr = region_of(c->Eip, &qo);
        LOG("unexpected exception %08lX at %s+0x%x (0x%08lx) ESP=%08lx isr_active=%ld\n", code, qr, qo, c->Eip, c->Esp, (long)g_isr_active);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (c->Eip == (uint32_t)(uintptr_t)g_isr_tramp) {     /* the game's INT 08h handler has returned (its IRETD landed on our HLT) */
        memcpy(g_vseg, g_isr_vseg, sizeof g_vseg);        /* the handler's own ES/DS loads must not leak into the interrupted code */
        c->Eip = g_isr_ret; g_isr_active = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (c->Eip == (uint32_t)(uintptr_t)g_isr_entry) {
        /* A tick landed while the CPU was already raising an exception for the interrupted instruction (an INT, IN, OUT...): the
         * new context replaced the saved one but the exception record is the old one. Just run the handler; when it returns the
         * instruction executes again and raises its exception afresh. */
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_ILLEGAL_INSTRUCTION && g_nxl) {               /* UD2 for a segment load inside a translated movie decoder */
        int xi; struct XlTr *t = xl_find(c->Eip, &xi);
        if (t && c->Eip == (uint32_t)(uintptr_t)t->code + t->map[xi]) {
            const uint8_t *o = (const uint8_t *)(uintptr_t)(g_obj[0].base + xl_ins[xi].off); int nseg, p = xl_prefixes(o, &nseg);
            if (o[p] == 0x8E) {                                          /* mov sreg, r/m16 */
                uint32_t ea; int l = modrm_ea(o + p + 1, c, &ea);
                xl_set_sreg((o[p + 1] >> 3) & 7, l < 0 ? (*reg32(c, o[p + 1] & 7) & 0xFFFF) : *(const uint16_t *)(uintptr_t)ea);
                xl_framedump(xl_ins[xi].off);
            } else {                                                     /* pop es / ss / ds / fs / gs */
                int sr = o[p] == 0x07 ? 0 : o[p] == 0x17 ? 2 : o[p] == 0x1F ? 3 : o[p + 1] == 0xA1 ? 4 : 5;
                xl_set_sreg(sr, *(const uint32_t *)(uintptr_t)c->Esp & 0xFFFF); c->Esp += 4;
            }
            if (xi + 1 < XL_N && xl_go(c, xl_ins[xi + 1].off)) return EXCEPTION_CONTINUE_EXECUTION;
            c->Eip = (uint32_t)g_obj[0].base + xl_ins[xi].off + xl_ins[xi].len;   /* fall back to the original code */
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    const uint8_t *ip = (const uint8_t *)(uintptr_t)c->Eip;
    int k = 0;
    while (ip[k] == 0x66 || ip[k] == 0x67) k++;
    uint32_t off; const char *reg = region_of(c->Eip, &off);
    if (c->Eip - (uint32_t)g_obj[0].base >= XL_START && c->Eip - (uint32_t)g_obj[0].base < XL_END &&
        (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_PRIV_INSTRUCTION) && !g_noxlat) {
        /* a segment access (or ES string op) in the original decoder with an invented segment loaded: run the translation */
        int xi = xl_index(off = c->Eip - (uint32_t)g_obj[0].base);
        if (xi >= 0) {
            int kd = xl_ins[xi].kind; uint32_t b = xl_segbase(xl_ins[xi].seg, g_vseg[0], g_vseg[4], g_vseg[5]);
            if (((kd == K_SEGMEM || kd == K_MOFFS) && b) || (kd == K_STR && ((xl_ins[xi].a && g_vseg[0]) || (xl_ins[xi].b && b))))
                if (xl_go(c, off)) return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (ip[k] == 0xCD) {
        uint8_t n = ip[k + 1];
        static uint32_t last_ip, same;
        same = (c->Eip == last_ip) ? same + 1 : 0; last_ip = c->Eip;
        if (getenv("STTNG_HOST_INTLOG")) {      /* every INT, via WriteFile so it survives a fast-fail crash */
            static HANDLE ih; char b[160]; DWORD w;
            if (!ih) ih = CreateFileA("host.int.log", GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
            int bn = snprintf(b, sizeof b, "INT %02X %s+%x AX=%04lX BX=%08lX CX=%08lX DX=%08lX SI=%08lX DI=%08lX\n", n, reg, off, c->Eax & 0xFFFF, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi);
            WriteFile(ih, b, bn, &w, NULL);
        }
        if (same == 3) LOG("  (same INT site repeating...)\n");
        if (same < 3 && g_traps++ < 600)
            LOG("INT %02Xh at %s+0x%x  AX=%04lX BX=%08lX CX=%08lX DX=%08lX\n", n, reg, off, c->Eax & 0xFFFF, c->Ebx, c->Ecx, c->Edx);
        if (dos_int(n, c)) { if (g_int_retry) g_int_retry = 0; else c->Eip += k + 2; return EXCEPTION_CONTINUE_EXECUTION; }
        LOG("stopping at first unhandled interrupt (INT %02Xh AX=%04lX)\n", n, c->Eax & 0xFFFF);
        LOG("timer: %u ticks delivered to the game's INT 08h handler, %u skipped (PIT divisor %u)\n", g_ticks_delivered, g_ticks_skipped, (unsigned)g_pit_div);
        ExitProcess(10);
    }
    {   /* mov sreg, r/m (8E /r) with an invented selector: remember its base instead of loading it */
        int j = 0; while (ip[j] == 0x66 || ip[j] == 0x67) j++;
        if (ip[j] == 0x8E && (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_PRIV_INSTRUCTION)) {
            const uint8_t *m = ip + j + 1; int sreg = (m[0] >> 3) & 7; uint32_t v = 0, ea; int len = modrm_ea(m, c, &ea);
            if (len < 0) v = *reg32(c, m[0] & 7) & 0xFFFF; else { v = *(const uint16_t *)(uintptr_t)ea; }
            int ilen = j + 1 + (len < 0 ? 1 : len);
            if (v >= FAKE_SEL_BASE && v < FAKE_SEL_BASE + 8 * 64 && sreg < 6) {
                g_vseg[sreg] = g_fake_base[(v - FAKE_SEL_BASE) / 8];
                xl_framedump(c->Eip - (uint32_t)g_obj[0].base);
                c->Eip += ilen;
                {   uint32_t no = c->Eip - (uint32_t)g_obj[0].base; static int noxl = -1; if (noxl < 0) noxl = getenv("STTNG_HOST_NOXLAT") != NULL;
                    if (!noxl && no >= XL_START && no < XL_END) xl_go(c, no); }   /* inside the movie decoder: continue in its translation */
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            if (sreg < 6 && v) { LOG("mov sreg%d, %04x: selector not supported\n", sreg, v); }
        }
    }
    {   /* string I/O: INSB/INSW/INSD (6C/6D), OUTSB/OUTSW/OUTSD (6E/6F), with REP; flat DS/ES */
        int j = 0, w16 = 0, rep = 0; while (ip[j] == 0x66 || ip[j] == 0x67 || ip[j] == 0xF3) { if (ip[j] == 0x66) w16 = 1; if (ip[j] == 0xF3) rep = 1; j++; }
        uint8_t o = ip[j];
        if (o >= 0x6C && o <= 0x6F && code == EXCEPTION_PRIV_INSTRUCTION) {
            int in = (o < 0x6E), size = (o & 1) ? (w16 ? 2 : 4) : 1; unsigned port = c->Edx & 0xFFFF;
            int step = (c->EFlags & 0x400) ? -size : size;
            uint32_t cnt = rep ? c->Ecx : 1;
            while (cnt) {
                if (in) { uint32_t v = io_in(port, size); uint8_t *d = (uint8_t *)(uintptr_t)c->Edi; memcpy(d, &v, size); c->Edi += step; }
                else { uint32_t v = 0; memcpy(&v, (const uint8_t *)(uintptr_t)c->Esi, size); io_out(port, size, v); c->Esi += step; }
                cnt--; if (rep) c->Ecx = cnt;
            }
            c->Eip += j + 1; return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    {   /* IN / OUT */
        int j = 0, w16 = 0; while (ip[j] == 0x66 || ip[j] == 0x67) { if (ip[j] == 0x66) w16 = 1; j++; }
        uint8_t o = ip[j];
        if ((o >= 0xE4 && o <= 0xE7) || (o >= 0xEC && o <= 0xEF)) {
            int imm = o < 0xE8, in = (o == 0xE4 || o == 0xE5 || o == 0xEC || o == 0xED), wide = (o & 1);
            unsigned port = imm ? ip[j + 1] : (c->Edx & 0xFFFF); int size = wide ? (w16 ? 2 : 4) : 1;
            if (in) { uint32_t v = io_in(port, size);
                      if (size == 1) c->Eax = (c->Eax & ~0xFFu) | (v & 0xFF); else if (size == 2) c->Eax = (c->Eax & ~0xFFFFu) | (v & 0xFFFF); else c->Eax = v; }
            else io_out(port, size, size == 1 ? (c->Eax & 0xFF) : size == 2 ? (c->Eax & 0xFFFF) : c->Eax);
            c->Eip += j + 1 + (imm ? 1 : 0); return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    int fsgs_pre = 0;   /* an FS:/GS: override with an invented selector loaded (the FVF decoder uses them for its tables) */
    { int j = 0; while (ip[j] == 0x66 || ip[j] == 0x67 || ip[j] == 0x26 || ip[j] == 0x64 || ip[j] == 0x65) { if (ip[j] == 0x64 && g_vseg[4]) fsgs_pre = 1; if (ip[j] == 0x65 && g_vseg[5]) fsgs_pre = 1; j++; } }
    if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_PRIV_INSTRUCTION) && ep->ExceptionRecord->NumberParameters >= 0 &&
        (fsgs_pre || (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2 && ep->ExceptionRecord->ExceptionInformation[1] < 0x10000))) {
        /* ES:[reg...] through an invented ES selector (a DPMI 0100 DOS-memory block): there is nothing to patch, so run the
         * common load/store forms here with the block's base added. */
        int j = 0, es = 0, w16 = 0;
        uint32_t fsgs_base = 0;
        while (ip[j] == 0x66 || ip[j] == 0x67 || ip[j] == 0x26 || ip[j] == 0x64 || ip[j] == 0x65) {
            if (ip[j] == 0x26) es = 1; if (ip[j] == 0x66) w16 = 1;
            if (ip[j] == 0x64) fsgs_base = g_vseg[4]; if (ip[j] == 0x65) fsgs_base = g_vseg[5];
            j++; }
        /* The same emulation covers register-addressed accesses to the BIOS data area (0x400-0x4FF), e.g. the keyboard handler
         * storing into the key ring: base is then the host's BDA copy. */
        uintptr_t fa = ep->ExceptionRecord->NumberParameters >= 2 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
        uint32_t ebase = fsgs_base ? fsgs_base : (es && g_vseg[0]) ? g_vseg[0] : 0;
        int bda = !ebase && !fsgs_pre && fa >= 0x400 && fa < 0x500;
        if (bda) ebase = (uint32_t)(uintptr_t)g_bda - 0x400;
        if (ebase) {
            uint8_t o = ip[j]; int two = (o == 0x0F), o2 = two ? ip[j + 1] : 0; const uint8_t *m = ip + j + 1 + two; uint32_t ea;
            int n = modrm_ea(m, c, &ea), rg = (m[0] >> 3) & 7, done = 0, ilen = 0;
            if (n > 0) {
                uint8_t *p = (uint8_t *)(uintptr_t)(ea + ebase);
                DWORD *r32 = reg32(c, rg);
                uint8_t *r8 = rg < 4 ? (uint8_t *)reg32(c, rg) : (uint8_t *)reg32(c, rg - 4) + 1;
                ilen = j + 1 + two + n;
                if (!two && o == 0x8B) { if (w16) *(uint16_t *)r32 = *(uint16_t *)p; else *r32 = *(uint32_t *)p; done = 1; }
                else if (!two && o == 0x89) { if (w16) *(uint16_t *)p = (uint16_t)*r32; else *(uint32_t *)p = *r32; done = 1; }
                else if (!two && o == 0x8A) { *r8 = *p; done = 1; }
                else if (!two && o == 0x88) { *p = *r8; done = 1; }
                else if (two && (o2 == 0xB6 || o2 == 0xB7 || o2 == 0xBE || o2 == 0xBF)) {
                    uint32_t v = (o2 & 1) ? (o2 == 0xB7 ? *(uint16_t *)p : (uint32_t)(int32_t)*(int16_t *)p) : (o2 == 0xB6 ? *p : (uint32_t)(int32_t)(int8_t)*p);
                    if (w16) *(uint16_t *)r32 = (uint16_t)v; else *r32 = v; done = 1; }
                else if (!two && o == 0xC7 && rg == 0) { if (w16) { *(uint16_t *)p = *(uint16_t *)(m + n); ilen += 2; } else { *(uint32_t *)p = *(uint32_t *)(m + n); ilen += 4; } done = 1; }
                else if (!two && o == 0xC6 && rg == 0) { *p = m[n]; ilen += 1; done = 1; }
            }
            if (done && (fsgs_pre || es) && getenv("STTNG_HOST_SEGSITES")) {   /* list each code site that needed segment emulation once */
                static uint32_t seen[512]; static int ns; uint32_t o = c->Eip - (uint32_t)g_obj[0].base; int f = 0;
                for (int q = 0; q < ns; q++) if (seen[q] == o) { f = 1; break; }
                if (!f && ns < 512) { seen[ns++] = o; LOG("  segsite obj1+%x\n", o); }
            }
            if (done && fsgs_pre) { static unsigned long nfs; if ((++nfs & 0xFFFFF) == 0) LOG("  fs/gs emulated accesses: %lu\n", nfs); }
            if (done) { c->Eip += ilen; return EXCEPTION_CONTINUE_EXECUTION; }
        }
    }
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2 &&
        ep->ExceptionRecord->ExceptionInformation[1] < 0x10000) {
        /* A segment-override access with an absolute low address, e.g. mov cx, es:[2Ch] (the DOS PSP).
         * Windows has no memory there and no LDT, so rewrite the instruction's disp32 to hit our own block. */
        int j = 0, es = 0;
        while (ip[j] == 0x66 || ip[j] == 0x67 || ip[j] == 0x26 || ip[j] == 0x2E || ip[j] == 0x36 || ip[j] == 0x3E ||
               ip[j] == 0x64 || ip[j] == 0x65) { if (ip[j] == 0x26) es = 1; j++; }
        int op = (ip[j] == 0x0F) ? j + 2 : j + 1;
        uint8_t modrm = ip[op];
        int moffs = (ip[j] >= 0xA0 && ip[j] <= 0xA3);                    /* mov al/eax <-> [moffs32]: disp32 follows the opcode, no ModRM */
        if (moffs || (modrm & 0xC7) == 0x05) {
            uint32_t *disp = (uint32_t *)(uintptr_t)(c->Eip + (moffs ? j + 1 : op + 1));
            if (es && *disp < 0x1000) {
                uint32_t base = g_vseg[0] ? g_vseg[0] : (uint32_t)(uintptr_t)g_psp;
                LOG("patch: ES:[0x%lx] -> %s block at obj1+0x%x\n", (unsigned long)*disp, g_vseg[0] ? "DOS-memory" : "PSP", off);
                *disp += base;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            if (*disp >= 0x400 && *disp < 0x500) {              /* BIOS data area (keyboard flags, timer ticks...) */
                LOG("patch: [0x%lx] -> host BIOS data area at obj1+0x%x\n", (unsigned long)*disp, off);
                *disp = *disp - 0x400 + (uint32_t)(uintptr_t)g_bda;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
    }
    if (ip[k] == 0xFF && ((ip[k + 1] >> 3) & 7) == 3 && (ip[k + 1] >> 6) != 3) {
        /* call m16:32 (far call through a stored vector, e.g. chaining to the previous INT 08h handler). The stored
         * selector is meaningless here, so do it as a call that pushes CS and the return address, which is what the
         * target's IRETD/RETF expects. */
        uint32_t ea; int n = modrm_ea(ip + k + 1, c, &ea);
        if (n >= 0) {
            uint32_t off32 = *(uint32_t *)(uintptr_t)ea;
            uint32_t *sp = (uint32_t *)(uintptr_t)c->Esp;
            *--sp = c->SegCs; *--sp = c->Eip + k + 1 + n;
            c->Esp = (DWORD)(uintptr_t)sp; c->Eip = off32;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (ip[k] == 0xFA || ip[k] == 0xFB) {      /* CLI / STI: track a virtual interrupt flag, nothing else to do */
        g_vif = ip[k] == 0xFB;
        if (!g_vif) { LARGE_INTEGER q; QueryPerformanceCounter(&q); g_cli_qpc = q.QuadPart; }
        c->Eip += k + 1; return EXCEPTION_CONTINUE_EXECUTION;
    }
    { int xi; struct XlTr *t = xl_find(c->Eip, &xi);
      if (t) LOG("in movie decoder translation (ES=%08x FS=%08x GS=%08x) +%x: original obj1+%x (+%x into it)\n", t->es, t->fs, t->gs,
                 c->Eip - (uint32_t)(uintptr_t)t->code, xl_ins[xi].off, c->Eip - (uint32_t)(uintptr_t)t->code - t->map[xi]); }
    LOG("host image base %08lx\n", (unsigned long)(uintptr_t)GetModuleHandleA(NULL));
    LOG("fault code=%08lX (info %lu %08lx, exc addr %08lx, DS=%04lx ES=%04lx SS=%04lx) at %s+0x%x (0x%08lx) bytes:", code,
        (unsigned long)ep->ExceptionRecord->ExceptionInformation[0], (unsigned long)ep->ExceptionRecord->ExceptionInformation[1],
        (unsigned long)(uintptr_t)ep->ExceptionRecord->ExceptionAddress, c->SegDs, c->SegEs, c->SegSs, reg, off, c->Eip);
    for (int i = 0; i < 12; i++) LOG(" %02X", ip[i]);
    LOG("\n  EAX=%08lX EBX=%08lX ECX=%08lX EDX=%08lX ESI=%08lX EDI=%08lX EBP=%08lX ESP=%08lX\n",
        c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
    LOG("  stack:");
    for (int i = 0; i < 8; i++) { uint32_t v = ((uint32_t *)(uintptr_t)c->Esp)[i]; uint32_t o2; const char *r2 = region_of(v, &o2); LOG(" %08x(%s+%x)", v, r2, o2); }
    { uint32_t o6, o7; const char *r6 = region_of(g_isr_ret, &o6), *r7 = region_of(g_isr_handler, &o7);
      LOG("\n  last tick interrupted %s+0x%x, handler %s+0x%x, isr_active=%ld", r6, o6, r7, o7, (long)g_isr_active); }
    if (getenv("STTNG_HOST_DUMPMEM")) {            /* STTNG_HOST_DUMPMEM=<hex addr>: hex dump 64 bytes at the fault */
        uint32_t da = strtoul(getenv("STTNG_HOST_DUMPMEM"), NULL, 16);
        if (!IsBadReadPtr((void *)(uintptr_t)da, 64)) { LOG("\n  mem %08x:", da); for (int i = 0; i < 64; i++) LOG("%s%02x", i % 16 ? " " : "\n   ", ((uint8_t *)(uintptr_t)da)[i]); }
    }
    LOG("\n  [ebp-0x20..]:");
    if (c->Ebp >= 0x1000 && !IsBadReadPtr((void *)(uintptr_t)(c->Ebp - 0x20), 0x20))
        for (int i = 0; i < 8; i++) LOG(" %08x", ((uint32_t *)(uintptr_t)(c->Ebp - 0x20))[i]);
    LOG("\n  [ebp..]:");
    if (c->Ebp >= 0x1000 && !IsBadReadPtr((void *)(uintptr_t)c->Ebp, 0x20))
        for (int i = 0; i < 8; i++) { uint32_t v = ((uint32_t *)(uintptr_t)c->Ebp)[i]; uint32_t o2; const char *r2 = region_of(v, &o2); LOG(" %08x(%s+%x)", v, r2, o2); }
    if (c->Ebp >= 0x1000 && !IsBadReadPtr((void *)(uintptr_t)c->Ebp, 0x18)) {
        uint32_t sp = ((uint32_t *)(uintptr_t)c->Ebp)[5];
        if (sp >= 0x1000 && !IsBadReadPtr((void *)(uintptr_t)sp, 0xC0)) {
            LOG("\n  arg struct %08x:", sp);
            for (int i = 0; i < 48; i++) LOG("%s%08x", i % 8 ? " " : "\n   ", ((uint32_t *)(uintptr_t)sp)[i]);
        }
    }
    LOG("\n  ebp chain:");
    for (uint32_t bp = c->Ebp, d = 0; d < 8 && bp >= 0x1000 && !IsBadReadPtr((void *)(uintptr_t)bp, 8); d++) {
        uint32_t ra = ((uint32_t *)(uintptr_t)bp)[1], o5; const char *r5 = region_of(ra, &o5); LOG(" %s+0x%x", r5, o5);
        uint32_t nb = ((uint32_t *)(uintptr_t)bp)[0]; if (nb <= bp) break; bp = nb;
    }
    LOG("\n");
    if (g_code_snap) {                          /* code that changed since load (self-modification or a stray write) */
        uint8_t *cb = (uint8_t *)(uintptr_t)g_obj[0].base;
        uint32_t n = 0, i = 0, len = g_obj[0].vsize;
        while (i < len && n < 40) {
            if (cb[i] != g_code_snap[i]) {
                uint32_t j = i; while (j < len && cb[j] != g_code_snap[j]) j++;
                if (j - i >= 16) { LOG("  code changed: obj1+0x%x .. +0x%x (%u bytes)\n", i, j, j - i); n++; }
                i = j;
            } else i++;
        }
    }
    ExitProcess(11);
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
    CONTEXT *c = ep->ContextRecord;
    static struct { DWORD code, eip, esp, fl, exaddr, nest; } ring[32]; static unsigned rn; static volatile LONG depth;
    { unsigned i = rn++ & 31; ring[i].code = ep->ExceptionRecord->ExceptionCode; ring[i].eip = c->Eip; ring[i].esp = c->Esp; ring[i].fl = c->EFlags;
      ring[i].exaddr = (DWORD)(uintptr_t)ep->ExceptionRecord->ExceptionAddress; ring[i].nest = depth; }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && c->Eip == g_obj[0].base + 0x7c1e4) {
        turn_scale(c); deliver_pending(c); return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && c->Eip == g_obj[0].base + 0x8a731 && g_wide_patched) {
        /* the 3D renderer is being set up (obj1+0x8a6cf): with WIDESCREEN, the tactical view (320x220) goes to the host's buffer */
        uint32_t o2 = g_obj[1].base; uint32_t *rw = (uint32_t *)(uintptr_t)(o2 + 0x1214c4), *rh = (uint32_t *)(uintptr_t)(o2 + 0x1214c8);
        if (g_opt.wide && *rw == 0x140 && *rh == 0xdc) {
            /* drawn at twice the window's scale (at least 2x, at most the buffer's 2048 wide) and filtered down on display:
             * smoother edges and textures than drawing at the window's own scale */
            float k = g_out_k; if (k < 1.0f) k = 1.0f; k *= g_opt.ssaa ? 2.0f : 1.0f; if (k < 2.0f) k = 2.0f; if (k * WV_W > WBUF_P) k = (float)WBUF_P / WV_W;
            g_wide_w = (int)(WV_W * k) & ~3; g_wide_h = (int)(WV_H * k) & ~3;
            *rw = g_wide_w; *rh = g_wide_h; *(uint32_t *)(uintptr_t)(o2 + 0x1214c0) = WBUF_P;
            *(uint32_t *)(uintptr_t)(o2 + 0x1214ac) = (uint32_t)(uintptr_t)g_wbuf; g_wide_on = 1;
            memset(g_wbuf, 0, sizeof g_wbuf); memset(g_wshow, 0, sizeof g_wshow); tc_clear();
            LOG("widescreen: tactical view drawn at %dx%d\n", g_wide_w, g_wide_h);
        } else g_wide_on = 0;
        uint32_t tgt = c->Eip + 5 + *(int32_t *)(uintptr_t)(c->Eip + 1);   /* do the call it replaced */
        c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Eip + 5; c->Eip = tgt;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && c->Eip == g_obj[0].base + 0x72b74 && g_wide_patched) {
        /* The tactical frame has drawn the open tab of the panel (obj1+0x81ebb(mode): 0 DAMAGE, the Enterprise; 1 SENSORS, the
         * target). With the wide layout the host has the game draw both again, into a scratch screen (the back buffer pointer
         * [obj2+0x1534c] swapped), and keeps their pictures; the INT3 is reached again after each, then the replaced call runs. */
        /* Drawing goes through the back buffer pointer and a table of row addresses (obj2+0x60350, 480 rows), both swapped;
         * the panel redraws a ship's pictures only when [obj2+0x121348] (the ship last shown) changes: cleared for each call. */
        /* Drawing goes through the back buffer pointer and a table of row addresses (obj2+0x60350, 480 rows), both swapped;
         * what the panel changes for the open tab (the ship last shown [0x121348], its shield colours at 0x12134c and in the
         * game's palette copy 0x11f9c7, the palette itself) is put back afterwards. */
        /* A ship whose class has no kept picture yet: the host first has the game draw that tab's page (obj1+0x21144, page
         * [obj2+0x996a4] + 0x14 + tab * 16; DAMAGE 2, SENSORS 5) into the scratch screen (st 10 + m), keeps the picture and
         * the colours the page loaded, and puts the palette (the host's DAC copy and the game's at obj2+0x11f6e8) back. */
        static int st, sw, tried[16], ntried; static uint32_t saved, savedrows[480], savedship;
        static uint8_t savedcol[33], savedgp[33], savedpal[11][3], savedfull[256][3], savedgbuf[768];
        uint8_t *gbuf = (uint8_t *)(uintptr_t)(g_obj[1].base + 0x11f6e8);
        uint32_t o2 = g_obj[1].base, *bbp = (uint32_t *)(uintptr_t)(o2 + 0x1534c), pan = *(uint32_t *)(uintptr_t)(o2 + 0x121380);
        uint32_t *rows = (uint32_t *)(uintptr_t)(o2 + 0x60350), *shown = (uint32_t *)(uintptr_t)(o2 + 0x121348);
        uint8_t *col = (uint8_t *)(uintptr_t)(o2 + 0x12134c), *gpal = (uint8_t *)(uintptr_t)(o2 + 0x11f9c7);
        uint32_t ret = c->Eip;
        int active = g_opt.wide && g_wide_on && g_tactical && pan >= 0x30000000u && pan < g_dpmi_next;
        if (st >= 10) {                                                 /* back from a page: its picture */
            int m = st - 10; uint32_t ship = *(uint32_t *)(uintptr_t)(pan + (m ? 4 : 0xc));
            c->Esp += 4;
            AcquireSRWLockExclusive(&g_doll_lock);
            if (ship >= 0x30000000u && ship < g_dpmi_next && g_npics < 8) {
                int k = g_npics++; g_pics[k].cls = *(int32_t *)(uintptr_t)(ship + 0x1c);
                for (int y = 0; y < DOLL_H; y++) memcpy(g_pics[k].pix + y * DOLL_W, g_scr + (DOLL_Y + y) * 640 + DOLL_X, DOLL_W);
                memcpy(g_pics[k].pal, g_pal, sizeof g_pal);
                LOG("panel picture drawn for ship class %d (%s page)\n", g_pics[k].cls, m ? "SENSORS" : "DAMAGE");
            }
            ReleaseSRWLockExclusive(&g_doll_lock);
            memcpy(g_pal, savedfull, sizeof g_pal); memcpy(gbuf, savedgbuf, sizeof savedgbuf); st = 0;
        } else if (st) {                                                /* back from panel(st - 1): its shield colours */
            c->Esp += 4;
            /* (with DAMAGE open the game works out the target's shield colours as all zero: those are not taken) */
            int any = 0; for (int i = 0; i < 33; i++) any |= col[i];
            int tab = *(int32_t *)(uintptr_t)(o2 + 0x120e18);
            if (any || st - 1 == 0 || tab == 5) {
                AcquireSRWLockExclusive(&g_doll_lock); memcpy(g_shcol[st - 1], col, 33); g_shcol_ok[st - 1] = 1; ReleaseSRWLockExclusive(&g_doll_lock); }
        } else if (active) {                                            /* the open tab's picture, kept per ship class */
            int tab = *(int32_t *)(uintptr_t)(o2 + 0x120e18), m = tab == 2 ? 0 : tab == 5 ? 1 : -1;
            uint32_t ship = m >= 0 ? *(uint32_t *)(uintptr_t)(pan + (m ? 4 : 0xc)) : 0;
            AcquireSRWLockExclusive(&g_doll_lock);
            if (ship && *bbp) {
                int cls = *(int32_t *)(uintptr_t)(ship + 0x1c), k = 0;
                while (k < g_npics && g_pics[k].cls != cls) k++;
                if (k == g_npics) { if (g_npics < 8) g_npics++; else k = 7; g_pics[k].cls = cls; LOG("panel picture kept for ship class %d\n", cls); }
                const uint8_t *bb = (const uint8_t *)(uintptr_t)*bbp;
                for (int y = 0; y < DOLL_H; y++) memcpy(g_pics[k].pix + y * DOLL_W, bb + (DOLL_Y + y) * 640 + DOLL_X, DOLL_W);
                memcpy(g_pics[k].pal, g_pal, sizeof g_pal);
            }
            for (int w = 0; w < 2; w++) {                               /* which kept picture each panel shows */
                uint32_t s = *(uint32_t *)(uintptr_t)(pan + (w ? 4 : 0xc)); int k = -1;
                if (s) { int cls = *(int32_t *)(uintptr_t)(s + 0x1c); for (int i = 0; i < g_npics; i++) if (g_pics[i].cls == cls) k = i; }
                if (k >= 0) { memcpy(g_doll[w], g_pics[k].pix, sizeof g_doll[w]); memcpy(g_dpal[w], g_pics[k].pal, sizeof g_dpal[w]); }
                g_doll_ok[w] = k >= 0;
            }
            ReleaseSRWLockExclusive(&g_doll_lock);
            for (int m = 0; m < 2; m++) {                               /* a picture still missing: draw its page */
                uint32_t ship = *(uint32_t *)(uintptr_t)(pan + (m ? 4 : 0xc)); if (ship < 0x30000000u || ship >= g_dpmi_next) continue;
                int cls = *(int32_t *)(uintptr_t)(ship + 0x1c), have = 0;
                for (int i = 0; i < g_npics; i++) have |= g_pics[i].cls == cls;
                for (int i = 0; i < ntried; i++) have |= tried[i] == cls;
                uint32_t pg = *(uint32_t *)(uintptr_t)(o2 + 0x996a4);
                if (have || ntried >= 16 || g_npics >= 8 || pg < 0x30000000u || pg >= g_dpmi_next) continue;
                tried[ntried++] = cls;
                if (!sw) { sw = 1; saved = *bbp; memcpy(savedrows, rows, sizeof savedrows); savedship = *shown; memcpy(savedcol, col, 33); memcpy(savedgp, gpal, 33);
                           memcpy(savedpal, g_pal[245], sizeof savedpal);
                           for (int y = 0; y < 480; y++) rows[y] = (uint32_t)(uintptr_t)g_scr + y * 640; }
                *bbp = (uint32_t)(uintptr_t)g_scr; memcpy(savedfull, g_pal, sizeof g_pal); memcpy(savedgbuf, gbuf, sizeof savedgbuf);
                c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = pg + 0x14 + (m ? 5 : 2) * 16; c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = ret;
                c->Eip = g_obj[0].base + 0x21144; st = 10 + m;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
        int next = -1;
        if (active) for (int m = st; m < 2 && next < 0; m++) if (*(uint32_t *)(uintptr_t)(pan + (m ? 4 : 0xc))) next = m;
        if (next >= 0) {
            if (!sw) { sw = 1; saved = *bbp; memcpy(savedrows, rows, sizeof savedrows); savedship = *shown; memcpy(savedcol, col, 33); memcpy(savedgp, gpal, 33);
                       memcpy(savedpal, g_pal[245], sizeof savedpal);
                       for (int y = 0; y < 480; y++) rows[y] = (uint32_t)(uintptr_t)g_scr + y * 640; }
            *bbp = (uint32_t)(uintptr_t)g_scr; *shown = 0;
            c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = next; c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = ret;
            c->Eip = g_obj[0].base + 0x81ebb; st = next + 1;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (sw) { *bbp = saved; memcpy(rows, savedrows, sizeof savedrows); *shown = savedship; memcpy(col, savedcol, 33); memcpy(gpal, savedgp, 33);
                  memcpy(g_pal[245], savedpal, sizeof savedpal); st = 0; sw = 0; }
        uint32_t tgt = ret + 5 + *(int32_t *)(uintptr_t)(ret + 1);       /* the call it replaced */
        c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = ret + 5; c->Eip = tgt;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && c->Eip == g_obj[0].base + 0xa99b4 && g_wide_patched) {
        /* obj1+0xa99b4(fov): focal length = half the view's width / tan(fov/2), fov in 1/16384 turns (0xaab = 60 degrees). A
         * wider view keeps the original scale (the 320x220 view's focal length, times its height ratio) by a wider angle. */
        uint32_t *arg = (uint32_t *)(uintptr_t)(c->Esp + 4);
        if (g_wide_on && *arg == 0xaab) {
            double f = 160.0 / tan(30.0 * 3.14159265358979 / 180.0) * g_wide_h / 220.0;
            double a = 2.0 * atan((g_wide_w / 2.0) / f);
            *arg = (uint32_t)(a / (2.0 * 3.14159265358979) * 16384.0 + 0.5);
            static int n; if (n++ < 4) LOG("3D view: field of view 0xaab -> %#x (%.1f degrees)\n", *arg, a * 180.0 / 3.14159265358979);
        }
        c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Ebx; c->Eip += 1;          /* the push ebx it replaced */
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && g_nsl) {     /* testing: STTNG_HOST_SNDLIST, writes of the sound list head */
        for (int i = 0; i < g_nsl; i++) if (c->Eip == g_sl_at[i]) {
            uint32_t a = *(uint32_t *)(uintptr_t)(c->Eip + 1), old = *(uint32_t *)(uintptr_t)a;   /* mov [imm32], eax */
            *(uint32_t *)(uintptr_t)a = c->Eax; c->Eip += 5; sstep_settle(c);
            LOG("sndlist: obj1+%x head %08x -> %08x isr=%ld ret obj1+%x\n", g_sl_at[i] - g_obj[0].base, old, c->Eax, (long)g_isr_active, *(uint32_t *)(uintptr_t)c->Esp - g_obj[0].base);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && g_ncount) {   /* testing: STTNG_HOST_COUNT hit counters */
        for (int i = 0; i < g_ncount; i++) if (c->Eip == g_count_at[i]) {
            g_count_n[i]++;
            if (g_count_n[i] <= 3 && getenv("STTNG_HOST_COUNTBT")) {   /* testing: return addresses up the game's EBP chain */
                uint32_t o1 = g_obj[0].base, bp = c->Ebp; LOG("hit obj1+%x from obj1+%x via", c->Eip - o1, *(uint32_t *)(uintptr_t)c->Esp - o1);
                for (int k = 0; k < 12 && bp >= g_obj[1].base && bp + 0x14 <= g_obj[1].base + g_obj[1].vsize; k++) { LOG(" %x", *(uint32_t *)(uintptr_t)(bp + 0x10) - o1); bp = *(uint32_t *)(uintptr_t)bp; }
                LOG("\n");
            }
            if (g_count_op[i] == 0x53) { c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Ebx; c->Eip += 1; }
            else { uint32_t t = c->Eip + 5 + g_count_rel[i]; c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Eip + 5; c->Eip = t; }
            static DWORD last; DWORD now = GetTickCount();
            if (now - last > 1000) { last = now; LOG("counts:"); for (int k = 0; k < g_ncount; k++) LOG(" %x=%lu", g_count_at[k] - g_obj[0].base, g_count_n[k]); LOG("\n"); }
            sstep_settle(c);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && c->Eip == g_obj[0].base + AS_SITE && g_as_patched) {
        /* AUTO-SAVE (see autosave_pick): the top of a pass of the game's UI loop. When one is due, call save(slot) from here,
         * returning to this INT3 (the argument is popped then); the original call follows either way. */
        static int st; static uint32_t reg[3], slot;
        DWORD now = GetTickCount();
        if (st) {
            c->Esp += 4; c->Eax = reg[0]; c->Ecx = reg[1]; c->Edx = reg[2]; st = 0;
            autosave_restore();
            g_as_play = 0; g_as_toast_slot = slot + 1; g_as_toast_until = now + 3000;
            LOG("autosave: slot %u (savegame.%u) written\n", slot + 1, slot + 1);
            if (getenv("STTNG_HOST_ASLOG")) { LOG("autosave: names"); for (int i = 0; i < 9; i++) LOG(" [%.30s]", g_as_tab + 31 * i); LOG("\n"); }
        } else {
            int forced = g_as_now != 0;
            if ((forced || (g_opt.asave && g_as_play >= (DWORD)g_opt.asave * 60000u)) && !g_tactical && !g_paused && !g_pause_shown
                && autosave_outermost(c->Ebp)) {
                g_as_now = 0;
                autosave_names();
                int s = autosave_pick();
                if (s < 0) { autosave_restore(); LOG("autosave: slots %d-9 all hold the player's saves; skipped\n", 10 - g_opt.aslots); g_as_play = 0; }
                else {
                    char *nm = g_as_tab + 31 * s;
                    SYSTEMTIME t; GetLocalTime(&t);
                    static const char *mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
                    memset(nm, 0, 31); snprintf(nm, 31, "AUTO %d %s %02d:%02d", t.wDay, mon[(t.wMonth + 11) % 12], t.wHour, t.wMinute);
                    LOG("autosave: saving to slot %d as \"%s\" after %lu s of play\n", s + 1, nm, (unsigned long)(g_as_play / 1000));
                    st = 1; slot = (uint32_t)s; reg[0] = c->Eax; reg[1] = c->Ecx; reg[2] = c->Edx;
                    c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = slot;
                    c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Eip;
                    c->Eip = g_obj[0].base + 0x265;
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
            }
        }
        c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Eip + 5; c->Eip = g_as_target;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && g_pal_patched) {
        /* Palette upload loops. The game writes the VGA DAC with an OUT per colour byte (768 for a whole palette) and fades
         * a screen in or out in dozens of such steps; each OUT is a trapped instruction (an exception, a few tens of
         * microseconds), which made every fade, loading screen included, last seconds. An INT3 on the loop does the whole
         * loop at once: kind 0 = lodsb/out x3 under LOOP (ecx), 1 = the same under dec ecx/jnz, 2 = outsb x3 under dec ah. */
        for (int i = 0; i < 4; i++) if (c->Eip == g_obj[0].base + g_palsite[i].at) {
            const uint8_t *sp = (const uint8_t *)(uintptr_t)c->Esi; uint32_t n, len;
            int kind = g_palsite[i].kind;
            if (c->EFlags & 0x400) { c->Eip += 1; if (kind != 2) { c->Eax = (c->Eax & ~0xFFu) | *sp; c->Esi--; } return EXCEPTION_CONTINUE_EXECUTION; }   /* DF: step the one instruction (rare) */
            if (kind == 2) { n = (c->Eax >> 8) & 0xFF; if (!n) n = 256; len = 7; } else { n = c->Ecx; len = kind == 0 ? 8 : 9; }
            if (n == 0 || n > 4096) { c->Eip += 1; if (kind != 2) { c->Eax = (c->Eax & ~0xFFu) | *sp; c->Esi++; } else { c->Esi++; } return EXCEPTION_CONTINUE_EXECUTION; }
            for (uint32_t k = 0; k < n * 3; k++) disp_pal_write(0x3C9, sp[k]);
            c->Esi += n * 3;
            if (kind == 2) c->Eax &= ~0xFF00u; else c->Eax = (c->Eax & ~0xFFu) | sp[n * 3 - 1];     /* outsb leaves AL alone */
            c->Ecx = kind == 2 ? c->Ecx : 0; c->EFlags |= 0x40; c->Eip = g_obj[0].base + g_palsite[i].at + len;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && g_warp_patched && c->Eip == g_obj[0].base + 0x7ef28) {
        /* "Engage warp" (obj1+0x7ef28(ship)): lays in a course to the nearer starbase and ends the fight. Only the Enterprise's
         * tactic script orders it (enterprs.bin, page WARP_TO_STARBASE, command 44 with argument 2; nowarp.bin is the same
         * script without it). With DELEGATE on that is Worf leaving on his own, right after a won fight: refused. */
        uint32_t *sp = (uint32_t *)(uintptr_t)c->Esp;
        if (*(uint8_t *)(uintptr_t)(g_obj[1].base + 0x120d95) && !getenv("STTNG_HOST_WORFWARP")) {
            LOG("worf: the game's tactic script ordered warp to a starbase: refused (DELEGATE on)\n");
            c->Eip = sp[0]; c->Esp += 4; return EXCEPTION_CONTINUE_EXECUTION; }
        LOG("warp to a starbase ordered in tactical\n");
        c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Ebx; c->Eip++;     /* the push ebx the INT3 replaced */
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && g_jump_patched && c->Eip == g_obj[0].base + 0x7e8c1) {
        /* The warp jump inside a fight (obj1+0x7e8c1(ship)): warp-out film, the ship moved far along its heading, warp power 0,
         * back to the same fight. Ordered by the game's own captain AI, which flies the Enterprise with DELEGATE on
         * (obj1+0x67324, return address obj1+0x67ee1), when its target is about to blow itself up, or by a tactics script. */
        uint32_t *sp = (uint32_t *)(uintptr_t)c->Esp, ship = sread32(c->Esp + 4), tg = sread32(ship + 0x548), boom = tg ? sread32(tg + 0x7a8) : 0;
        LOG("warp jump of %08x ordered from obj1+0x%x; target %08x, self-destruct %s (%d ticks left)\n", ship, sp[0] - g_obj[0].base, tg,
            boom ? "RUNNING" : "not running", boom ? (int)(boom - sread32(g_obj[1].base + 0x69554)) : 0);
        if (boom && g_opt.chase && g_doom_t && GetTickCount() - g_doom_t < 60000 && sp[0] == g_obj[0].base + 0x67ee1) {      /* Worf is flying clear and warps himself if he must (worf_think) */
            LOG("  left to Worf\n"); c->Eip = sp[0]; c->Esp += 4; return EXCEPTION_CONTINUE_EXECUTION; }
        c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Ebx; c->Eip++; return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && g_cam_patched &&
        (c->Eip == g_obj[0].base + 0x7f3d6 || c->Eip == g_obj[0].base + 0x7f45c)) {
        /* the tactical camera: obj1+0x7f45c(ship, preset, ..) queues an event shot, obj1+0x7f3d6(ship, preset) starts one. With the
         * camera on SHIP or TARGET the event shots are dropped and the others show the Enterprise / its target, except what
         * the captain asks for with the VIEW button or camera key (obj1+0x7f924, return address obj1+0x7fa3a) */
        uint32_t *sp = (uint32_t *)(uintptr_t)c->Esp;
        if (g_opt.cam && g_tactical) {
            if (c->Eip == g_obj[0].base + 0x7f45c) { c->Eip = sp[0]; c->Esp += 4; return EXCEPTION_CONTINUE_EXECUTION; }
            if (sp[0] != g_obj[0].base + 0x7fa3a) {
                uint32_t pan = sread32(g_obj[1].base + 0x121380), ent = gp_ok(pan) ? sread32(pan + 0xc) : 0, ship = ent;
                if (g_opt.cam == 2 && gp_ok(ent)) { uint32_t t = sread32(ent + 0x548); if (gp_ok(t) && t != ent && !sread32(t + 0x24)) ship = t; }
                if (gp_ok(ship)) sp[1] = ship;
            }
        }
        c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Ebx; c->Eip += 1;      /* the push ebx the INT3 replaced */
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && c->Eip == g_obj[0].base + 0x84d71 && g_worf_patched) {
        /* the ship update's call of Worf's AI (obj1+0x67324, ship on the stack): with the tactics on, he fights only the
         * target chosen in worf_think (none: the call is skipped, he holds fire) */
        uint32_t ship = *(uint32_t *)(uintptr_t)c->Esp;
        if (g_opt.chase && g_tactical) {
            /* skipped while the host runs his tactics: the game's AI fires whenever a bank has any charge (small volleys
             * that kept the banks empty: in the log 4-40 energy each, between the host's charged volleys, doing nothing
             * against the target's shield recharge); the host fires phasers and torpedoes itself */
            (void)ship; c->Eip += 5; return EXCEPTION_CONTINUE_EXECUTION;
        }
        c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Eip + 5; c->Eip = g_obj[0].base + 0x67324;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && c->Eip == g_obj[0].base + 0x729d3 && g_wide_patched) {
        /* Scroll-wheel zoom of the tactical map, and a default 30% closer than the game's. The map's scale block at obj2+0x77ae8:
         * range (int), grid cells (int, 4-64: a cell is 193/cells pixels), four floats the projection uses; the marker size at
         * 0x77b04 and a line value at 0x77ee4 go with it. The game's arrows zoom by 2 (obj1+0x7a7d2 in, 0x7a5df out; each also
         * clears the ships' trails); the host runs the same routine with its factor (mov [0x77b00], imm32) patched to the step it
         * wants, the INT3 here being reached again on return, then sets the integer values exactly. */
        {
            static int zs; static float zf, zline0; static int32_t zr; static double zk; static uint8_t zsave[4]; static uint32_t zimm, zreg[3];
            uint32_t o2 = g_obj[1].base; int32_t *range = (int32_t *)(uintptr_t)(o2 + 0x77ae8), *cells = range + 1, *mark = (int32_t *)(uintptr_t)(o2 + 0x77b04);
            float *line = (float *)(uintptr_t)(o2 + 0x77ee4);
            if (zs) {                                                   /* back from the zoom routine */
                memcpy((void *)(uintptr_t)zimm, zsave, 4); c->Eax = zreg[0]; c->Ecx = zreg[1]; c->Edx = zreg[2];
                int cl = (int)lround(zk / zr); cl = cl < 4 ? 4 : cl > 64 ? 64 : cl;
                *range = zr; *cells = cl; *mark = (int)lround(log2(cl)) - 1; if (*mark < 1) *mark = 1;
                *line = zline0 + 0.75f * log2f(zf);
                zs = 0;
            } else if (g_tactical && *range > 0 && *cells >= 4 && *cells <= 64) {
                double want = 1.0;
                if (!g_zoom_init) { g_zoom_init = 1; zk = (double)*range * *cells; want = 1.0 / 1.3; LOG("tactical map: range %d, %d cells; zooming 30%% closer\n", *range, *cells); }
                LONG n = InterlockedExchange(&g_zoom_notch, 0); if (n) want *= pow(0.84, n);
                if (zk <= 0) zk = (double)*range * *cells;
                double R = *range * want; if (R < zk / 64) R = zk / 64; if (R > zk / 4) R = zk / 4;
                double f = R / *range;
                uint32_t fn = g_obj[0].base + (f < 1 ? 0x7a7d2 : 0x7a5df); zimm = g_obj[0].base + (f < 1 ? 0x7a82c : 0x7a639);
                uint32_t expect = f < 1 ? 0x3f000000u : 0x40000000u;     /* the game's own factor: 0.5 in, 2 out */
                if (fabs(f - 1) > 1e-3 && (f < 1 ? *cells < 64 : *cells > 4) && *(uint32_t *)(uintptr_t)zimm == expect) {
                    float ff = (float)f; memcpy(zsave, (void *)(uintptr_t)zimm, 4); memcpy((void *)(uintptr_t)zimm, &ff, 4);
                    zr = (int32_t)lround(R); zf = ff; zline0 = *line; zs = 1; zreg[0] = c->Eax; zreg[1] = c->Ecx; zreg[2] = c->Edx;
                    c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Eip; c->Eip = fn;
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
            }
        }
        {   /* Worf's tactics (see worf_think): when he fires, the host calls the game's function from here, returning to this
             * INT3 (the arguments are popped then). */
            static int ws; static uint32_t wreg[3], wpop;
            if (g_tactical) boom_recolour();
            if (ws) { c->Esp += wpop; c->Eax = wreg[0]; c->Ecx = wreg[1]; c->Edx = wreg[2]; ws = 0; }
            else if (g_opt.chase && g_tactical) {
                uint32_t args[3]; int na = 0, fn = (int)worf_think(args, &na);
                { static char last[64]; if (strcmp(last, g_worf_msg)) { snprintf(last, sizeof last, "%s", g_worf_msg); LOG("worf: %s\n", g_worf_msg); } }
                if (fn) { static unsigned nf[2]; nf[na == 1 ? 0 : 1]++; static DWORD lt; if (GetTickCount() - lt > 5000) { lt = GetTickCount(); LOG("worf: fired phasers %u, torpedoes %u\n", nf[0], nf[1]); } }
                if (fn && getenv("STTNG_HOST_SHOTFIRE")) g_fire_shots = 12;   /* testing: save the next frames of the view */
                if (fn) {
                    wreg[0] = c->Eax; wreg[1] = c->Ecx; wreg[2] = c->Edx; wpop = 4 * na; ws = 1;
                    for (int i = na - 1; i >= 0; i--) { c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = args[i]; }
                    c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Eip; c->Eip = (uint32_t)fn;
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
            }
        }
        if (g_wide_on) {    /* a new tactical frame: keep the finished one for display, then start this one from the game's stars */
            int W = g_wide_w, H = g_wide_h;
            AcquireSRWLockExclusive(&g_wide_lock);
            for (int y = 0; y < H; y++) memcpy(g_wshow + y * WBUF_P, g_wbuf + y * WBUF_P, W);
            g_wide_frames++; ReleaseSRWLockExclusive(&g_wide_lock);
            tc_next_frame(W, H);
            {   static DWORD t0; static unsigned n0; DWORD now = GetTickCount();       /* the 3D view's frame rate, now and then */
                if (!t0) { t0 = now; n0 = g_wide_frames; }
                else if (now - t0 >= 10000) { LOG("tactical view: %.1f fps at %dx%d\n", (g_wide_frames - n0) * 1000.0 / (now - t0), W, H); t0 = now; n0 = g_wide_frames; } }
            for (int y = 0; y < H; y++) memset(g_wbuf + y * WBUF_P, 0, W);
            /* The game has just cleared its own (small) view and drawn the stars there. The wide view has the same scale, so a
             * star keeps its offset from the middle; the stars are repeated every 320 pixels to fill the wider sides. */
            uint32_t o2 = g_obj[1].base; const uint8_t *bb = (const uint8_t *)(uintptr_t)*(uint32_t *)(uintptr_t)(o2 + 0x1534c);
            int vx = *(int32_t *)(uintptr_t)(o2 + 0x7838c), vy = *(int32_t *)(uintptr_t)(o2 + 0x78390), vw = *(int32_t *)(uintptr_t)(o2 + 0x7839c), vh = *(int32_t *)(uintptr_t)(o2 + 0x783a0);
            if (bb && vx == WV_X && vy == WV_Y && vw == 320 && vh == 220) {   /* the stars, for view_overlay_find */
                for (int y = 0; y < 220; y++) memcpy(g_vstar + y * 320, bb + (vy + y) * 640 + vx, 320);
                g_vstar_ok = 1;
            }
            float k = (float)H / WV_H; int sz = k >= 1.75f ? 2 : 1, per = (int)(vw * k);
            if (bb && vw > 0 && vh > 0 && vx + vw <= 641 && vy + vh <= 480 && per > 0)
                for (int y = 0; y < vh; y++) for (int x = 0; x < vw && vx + x < 640; x++) {
                    uint8_t p = bb[(vy + y) * 640 + vx + x]; if (!p) continue;
                    int Y = H / 2 + (int)((y - vh / 2) * k), X0 = W / 2 + (int)((x - vw / 2) * k);
                    if (Y < 0 || Y + sz > H) continue;
                    while (X0 - per >= 0) X0 -= per;
                    for (int X = X0; X + sz <= W; X += per) if (X >= 0)
                        for (int dy = 0; dy < sz; dy++) for (int dx = 0; dx < sz; dx++) g_wbuf[(Y + dy) * WBUF_P + X + dx] = p;
                }
        }
        uint32_t tgt = c->Eip + 5 + *(int32_t *)(uintptr_t)(c->Eip + 1);
        c->Esp -= 4; *(uint32_t *)(uintptr_t)c->Esp = c->Eip + 5; c->Eip = tgt;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (g_hw_n) {                                                   /* testing: hardware write breakpoints (script "ms:M:") */
        if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_SINGLE_STEP && (c->Dr6 & 0xF)) {
            static unsigned logged; uint32_t wo; const char *wr = region_of(c->Eip, &wo);
            if (g_hw_reset) { g_hw_reset = 0; logged = 0; }
            for (int i = 0; i < 4; i++) if ((c->Dr6 >> i) & 1)
                if (g_hw_hits[i]++, logged++ < 3000) {
                    char st[240]; int sn = 0; uint32_t sp[256]; memset(sp, 0, sizeof sp); if (!sread(c->Esp, sp, sizeof sp)) sread(c->Esp, sp, 256);
                    for (int k = 0; k < 256 && sn < 220; k++) { uint32_t v = sp[k];     /* return addresses on the stack: after a call rel32 or call [reg+..] */
                        if (v - g_obj[0].base < g_obj[0].vsize && v - g_obj[0].base > 8 && (*(uint8_t *)(uintptr_t)(v - 5) == 0xE8 || *(uint8_t *)(uintptr_t)(v - 3) == 0xFF || *(uint8_t *)(uintptr_t)(v - 2) == 0xFF || *(uint8_t *)(uintptr_t)(v - 6) == 0xFF)) sn += snprintf(st + sn, sizeof st - sn, " %x", v - g_obj[0].base); }
                    st[sn] = 0;
                    LOG("HWBP %d [%08x] written, next ins %s+0x%x  now %08x  stack:%s\n", i, g_hw_addr[i], wr, wo, *(uint32_t *)(uintptr_t)g_hw_addr[i], st);
                }
            int bs = (c->Dr6 & 0x4000) != 0; c->Dr6 = 0;
            if (!bs) return EXCEPTION_CONTINUE_EXECUTION;
        }
        c->ContextFlags |= CONTEXT_DEBUG_REGISTERS;                 /* (re)install them in whatever context resumes the game */
        DWORD dr7 = 0;
        for (int i = 0; i < g_hw_n; i++) dr7 |= (1u << (2 * i)) | (0xDu << (16 + 4 * i));   /* local enable, write, 4 bytes */
        c->Dr0 = g_hw_addr[0]; c->Dr1 = g_hw_addr[1]; c->Dr2 = g_hw_addr[2]; c->Dr3 = g_hw_addr[3]; c->Dr7 = dr7;
    }
    static int xstats = -1; if (xstats < 0) xstats = getenv("STTNG_HOST_XSTATS") != NULL;
    if (xstats) {                                                   /* testing: once a second, the most frequent exception sites */
        enum { XS = 4096 }; static struct { DWORD code, eip, n; } tab[XS]; static DWORD t0, total;
        DWORD code = ep->ExceptionRecord->ExceptionCode, e = c->Eip; unsigned h = ((e * 2654435761u) ^ code) % XS;
        for (unsigned k = 0; k < 16; k++, h = (h + 1) % XS) {
            if (!tab[h].n) { tab[h].code = code; tab[h].eip = e; tab[h].n = 1; break; }
            if (tab[h].code == code && tab[h].eip == e) { tab[h].n++; break; }
        }
        total++;
        DWORD now = GetTickCount(); if (!t0) t0 = now;
        if (now - t0 >= 1000) {
            LOG("xstats: %lu exceptions in %lu ms\n", total, now - t0);
            for (int r = 0; r < 6; r++) { unsigned best = 0; for (unsigned q = 1; q < XS; q++) if (tab[q].n > tab[best].n) best = q;
                if (!tab[best].n) break; uint32_t o = tab[best].eip - (uint32_t)g_obj[0].base;
                LOG("  %6lu x code %08lx eip %08lx (obj1+%x) bytes %02x %02x %02x\n", tab[best].n, tab[best].code, tab[best].eip, o,
                    ((uint8_t *)(uintptr_t)tab[best].eip)[0], ((uint8_t *)(uintptr_t)tab[best].eip)[1], ((uint8_t *)(uintptr_t)tab[best].eip)[2]);
                tab[best].n = 0; }
            memset(tab, 0, sizeof tab); total = 0; t0 = now;
        }
    }
    if (ep->ExceptionRecord->ExceptionCode == 0xC0000029 || (c->Eip < 0x1000 && ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION)) {
        LOG("  jump to null: esp=%08lx stack: %08lx %08lx %08lx %08lx\n", c->Esp, ((DWORD *)(uintptr_t)c->Esp)[0], ((DWORD *)(uintptr_t)c->Esp)[1], ((DWORD *)(uintptr_t)c->Esp)[2], ((DWORD *)(uintptr_t)c->Esp)[3]);
        for (unsigned k = 0; k < 32; k++) { unsigned i = (rn + k) & 31; LOG("  exc[%u] code=%08lx eip=%08lx esp=%08lx fl=%08lx addr=%08lx depth=%lu\n", k, ring[i].code, ring[i].eip, ring[i].esp, ring[i].fl, ring[i].exaddr, ring[i].nest); }
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_SINGLE_STEP && g_trace_left > 0 && !g_watch_rearm) {
        const uint8_t *ip = (const uint8_t *)(uintptr_t)c->Eip;
        if (c->Eip >= g_obj[0].base && c->Eip < g_obj[0].base + g_obj[0].vsize && ip[0] == 0xE8) {
            uint32_t t = c->Eip + 5 + *(const int32_t *)(ip + 1);
            static uint8_t seen[0x20000]; uint32_t to = t - (uint32_t)g_obj[0].base; if (to < 0x100000 && !(seen[to >> 3] & (1 << (to & 7)))) { seen[to >> 3] |= 1 << (to & 7); LOG("  trace: first call obj1+%x -> obj1+%x\n", c->Eip - (uint32_t)g_obj[0].base, to); }
        }
        if (--g_trace_left > 0) c->EFlags |= 0x100; else c->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_SINGLE_STEP && !g_watch_rearm) {
        if (g_step_req || (c->EFlags & 0x100)) { c->EFlags &= ~0x100u; g_step_req = 0; deliver_pending(c); return EXCEPTION_CONTINUE_EXECUTION; }
        /* A trap the request was already cleared for (the timer thread's trap flag can land after another exception has
         * taken the request, and Windows reports the flag cleared). Passing it on crashed the game: the system's handlers
         * sit on the host's stack, the game runs on its own, and the unwind failed with C0000029. Nothing else here sets
         * the trap flag, so it is taken as a late delivery. */
        { static int n; if (n++ < 10) LOG("late single step at %08lx (dr6 %08lx)\n", c->Eip, (unsigned long)c->Dr6); }
        c->Dr6 = 0; deliver_pending(c); return EXCEPTION_CONTINUE_EXECUTION;
    }
    LONG r = veh_inner(ep);
    if (r == EXCEPTION_CONTINUE_EXECUTION && g_trace_left > 0) c->EFlags |= 0x100;
    if (r == EXCEPTION_CONTINUE_EXECUTION) {
        if (g_step_req && (c->EFlags & 0x100) && !g_watch_rearm) { c->EFlags &= ~0x100u; g_step_req = 0; }
        deliver_pending(c);
    }
    return r;
}
/* Last chance (the vectored handler passed it on, or never saw it): a stray trap is cleared and the game goes on; anything
 * else is logged with its place, so a crash leaves a line in host.log instead of nothing. */
static LONG WINAPI last_chance(EXCEPTION_POINTERS *ep)
{
    static volatile LONG n;
    CONTEXT *c = ep->ContextRecord; DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (InterlockedIncrement(&n) <= 20) LOG("last chance: exception %08lx at %08lx esp=%08lx fl=%08lx thread %lu isr_active=%ld step_req=%ld\n",
        code, c->Eip, c->Esp, c->EFlags, GetCurrentThreadId(), (long)g_isr_active, (long)g_step_req);
    if (code == EXCEPTION_SINGLE_STEP) { c->EFlags &= ~0x100u; g_step_req = 0; return EXCEPTION_CONTINUE_EXECUTION; }
    return EXCEPTION_CONTINUE_SEARCH;
}
static void bad_param(const wchar_t *e, const wchar_t *fn, const wchar_t *file, unsigned line, uintptr_t r)
{   /* a CRT call got a bad argument: without this handler the process dies silently with 0xC0000409 */
    (void)r; char buf[400];
    int n = snprintf(buf, sizeof buf, "CRT invalid parameter: expr=%ls func=%ls file=%ls line=%u\n", e ? e : L"?", fn ? fn : L"?", file ? file : L"?", line);
    DWORD w; WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, n, &w, NULL);
    if (g_log) { fputs(buf, g_log); fflush(g_log); }
    ExitProcess(99);
}
int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s STTNG.OVL [data-base: lz|0]\n", argv[0]); return 1; }
    {   /* The game's objects sit at fixed low addresses. Windows' own heaps/stacks (ASLR) sometimes land there:
         * test the ranges first, and if they are taken, start a fresh process (a different layout) up to 30 times. */
        void *a = VirtualAlloc((void *)POOL_BASE, VIDEO_BASE + VIDEO_SIZE - POOL_BASE, MEM_RESERVE, PAGE_NOACCESS);
        void *b = VirtualAlloc((void *)(0x10000 + OBJ_SHIFT), 0x270000, MEM_RESERVE, PAGE_NOACCESS);
        if (a) VirtualFree(a, 0, MEM_RELEASE);
        if (b) VirtualFree(b, 0, MEM_RELEASE);
        if (!a || !b) {
            if (getenv("STTNG_HOST_DEBUG")) {
                MEMORY_BASIC_INFORMATION m; uintptr_t p = 0x10000;
                fprintf(stderr, "a=%p b=%p; module base %p\n", a, b, GetModuleHandleA(NULL));
                while (p < 0x280000 && VirtualQuery((void *)p, &m, sizeof m)) { fprintf(stderr, "  %08lx +%08lx state %lx\n", (unsigned long)m.BaseAddress, (unsigned long)m.RegionSize, m.State); p = (uintptr_t)m.BaseAddress + m.RegionSize; }
            }
            char tries[16]; DWORD n = GetEnvironmentVariableA("STTNG_HOST_TRY", tries, sizeof tries) ? (DWORD)atoi(tries) : 0;
            if (n >= 30) { fprintf(stderr, "address ranges 0x10000-0x273000 are taken in every attempt\n"); return 90; }
            snprintf(tries, sizeof tries, "%lu", n + 1); SetEnvironmentVariableA("STTNG_HOST_TRY", tries);
            STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
            if (!CreateProcessA(NULL, GetCommandLineA(), NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) return 91;
            WaitForSingleObject(pi.hProcess, INFINITE);
            DWORD rc = 0; GetExitCodeProcess(pi.hProcess, &rc); return (int)rc;
        }
    }
    g_log = fopen(getenv("STTNG_HOST_LOG") ? getenv("STTNG_HOST_LOG") : "host.log", "w");   /* tests: a log of their own */
    g_sound = getenv("STTNG_HOST_NOSOUND") == NULL;
    _set_invalid_parameter_handler(bad_param);
    if (!VirtualAlloc((void *)POOL_BASE, POOL_END - POOL_BASE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) ||
        !VirtualAlloc((void *)VIDEO_BASE, VIDEO_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) { LOG("cannot map the DOS pool / video window\n"); return 4; }
    {   /* The host runs the game from its own copy of the INI: no sound driver (HMI's .386 drivers can't run in a Windows
         * process, see docs/native-host.md) and no UniVBE. The original STTNG.INI is left alone for the DOSBox launcher. */
        FILE *in = fopen("STTNG.INI", "rb"), *out = in ? fopen("STTNG-HOST.INI", "wb") : NULL;
        if (in && out) {
            char line[256];
            while (fgets(line, sizeof line, in)) {
                const char *nl = strstr(line, "\r\n") ? "\r\n" : "\n";
                if (!g_sound && _strnicmp(line, "Audio=", 6) == 0) fprintf(out, "Audio=None%s", nl);
                else if (_strnicmp(line, "UniVESA=", 8) == 0) fprintf(out, "UniVESA=OFF%s", nl);
                else fputs(line, out);
            }
        }
        if (in) fclose(in);
        if (out) fclose(out);
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END); g_size = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc(g_size);
    if (fread(buf, 1, g_size, f) != g_size) { LOG("short read\n"); return 1; }
    fclose(f); g_file = buf;
    if (le_open(&g_img, g_file, g_size)) { LOG("no LE header\n"); return 1; }
    const LE_HEADER *h = g_img.h;
    LOG("LE header at 0x%zx (stub at 0x%zx): %u pages x %u, objects %u, data pages @0x%x, last page %u bytes\n",
        g_img.le_off, g_img.mz_off, h->pages, h->page_size, h->nobj, h->data_pages, h->last_page_bytes);
    g_dbase = (argc > 2 && argv[2][0] == '0') ? 0 : (uint32_t)g_img.mz_off;
    if (load_objects()) return 2;
    if (apply_fixups()) return 3;
    {   /* INT 29h (DOS fast console output) is the Windows fast-fail instruction and kills the process, so move the game's
         * two uses to INT 2Ah, which the VEH then prints. */
        static const uint32_t sites[] = { 0xb29bc, 0xb7633 };
        for (unsigned i = 0; i < sizeof sites / sizeof *sites; i++) {
            uint8_t *p = (uint8_t *)(uintptr_t)(g_obj[0].base + sites[i]);
            if (p[0] == 0xCD && p[1] == 0x29) p[1] = 0x2A; else LOG("warning: expected INT 29h at obj1+0x%x\n", sites[i]);
        }
    }
    if (g_sound) CreateThread(NULL, 0, snd_thread, NULL, 0, NULL);
    if (g_sound) for (unsigned i = 0; i < sizeof g_hmi / sizeof *g_hmi; i++) {   /* HMI library entry points -> INT 2Bh; RET */
        uint8_t *p = (uint8_t *)(uintptr_t)(g_obj[0].base + g_hmi[i].off); p[0] = 0xCD; p[1] = 0x2B; p[2] = 0xC3; }
    opt_load();
    LOG("options (%s): fullscreen %d aspect %d smooth %d volume %d mute %d intro %d\n", g_ini, g_opt.fullscreen, g_opt.aspect, g_opt.smooth, g_opt.volume, g_opt.mute, g_opt.intro);
    if (!getenv("STTNG_HOST_NOMOVIES")) {
        /* The movies (*.FVF) sit in the CD's root, but the game only finds files registered in its resource table, and nothing
         * registers them, so every movie fails to open. obj1+0x10f11(name) registers one file under the CD path (the game
         * uses it for legaleze.spr). The start-up code calls the intro (obj1+0x3c2e: teaser, title) at obj1+0x3c13, after
         * the resource manager is set up: send that call through a stub that first registers every .FVF found on the CD. */
        /* The table of loose files grows by cap*120/100 (obj1+0x607c), which never grows a capacity below 5: registering more
         * than one extra file overflows it and wrecks the heap. Make the divisor 50 (grow by 2.4x). */
        if (!g_noxlat) {
            /* Safety net for the movie decoder: FS is the thread's TEB here, so an FS: access with a small offset that runs in the
             * original code (reached through a pointer the translator did not re-target) would silently read the TEB. Turn the
             * range's FS: prefixes into GS: (flat, base 0): such an access then faults and is moved to the translation, which
             * knows from xl_ins that the segment is FS. */
            int nfs = 0;
            for (int i = 0; i < XL_N; i++) {
                if (xl_ins[i].seg != 4) continue;
                uint8_t *p = (uint8_t *)(uintptr_t)(g_obj[0].base + xl_ins[i].off);
                for (int q = 0; q < xl_ins[i].len && q < 4; q++) if (p[q] == 0x64) { p[q] = 0x65; nfs++; break; }
            }
            LOG("movies: %d FS: prefixes in the decoder turned into GS:\n", nfs);
        }
        static const uint32_t growdiv[] = { 0x608a, 0x6146 };             /* the size is computed twice: allocation and new capacity */
        for (int q = 0; q < 2; q++) {
            uint8_t *gp = (uint8_t *)(uintptr_t)(g_obj[0].base + growdiv[q]);
            if (gp[0] == 0xB9 && gp[1] == 0x64 && !gp[2] && !gp[3] && !gp[4]) gp[1] = 50; else LOG("warning: unexpected bytes at obj1+0x%x\n", growdiv[q]);
        }
        uint8_t *cs = (uint8_t *)(uintptr_t)(g_obj[0].base + 0x3c13);
        uint32_t fn = g_obj[0].base + 0x10f11, intro = g_obj[0].base + 0x3c2e;
        if (cs[0] == 0xE8 && (uint32_t)(uintptr_t)cs + 5 + *(int32_t *)(cs + 1) == intro) {
            char pat[MAX_PATH], cwd[MAX_PATH]; WIN32_FIND_DATAA fd;
            GetCurrentDirectoryA(sizeof cwd, cwd);                       /* game\STTNG; the CD is ..\..\cd\data (g_root is not set yet) */
            snprintf(pat, sizeof pat, "%s\\..\\..\\cd\\data\\*.fvf", cwd);
            uint8_t *stub = VirtualAlloc(NULL, 0x4000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            char *names = (char *)stub + 0x2000; int n = 0, nn = 0, cnt = 0;
#define CALLFN() do { stub[n] = 0xE8; *(int32_t *)(stub + n + 1) = (int32_t)(fn - ((uint32_t)(uintptr_t)stub + n + 5)); n += 5; \
                      stub[n++] = 0x83; stub[n++] = 0xC4; stub[n++] = 0x04; } while (0)
            HANDLE fh = FindFirstFileA(pat, &fd);
            if (fh != INVALID_HANDLE_VALUE) {
                do {
                    size_t l = strlen(fd.cFileName);
                    if (l > 12 || nn + l + 1 > 0x2000 || n > 0x1F00) continue;
                    char *nm = names + nn; for (size_t q = 0; q <= l; q++) nm[q] = (char)tolower((unsigned char)fd.cFileName[q]); nn += (int)l + 1;
                    stub[n++] = 0x68; *(uint32_t *)(stub + n) = (uint32_t)(uintptr_t)nm; n += 4;   /* push name */
                    CALLFN(); cnt++;
                } while (FindNextFileA(fh, &fd));
                FindClose(fh);
            }
            const char *mt = getenv("STTNG_HOST_MOVIETEST");             /* testing: "warpout1.fvf,basarriv.fvf" plays these first */
            if (mt) {
                uint32_t play = g_obj[0].base + 0xa1c6;
                while (*mt && nn < 0x1F00 && n < 0x1F00) {
                    char *nm = names + nn; int l = 0;
                    while (*mt && *mt != ',' && l < 12) nm[l++] = (char)tolower((unsigned char)*mt++);
                    nm[l] = 0; nn += l + 1; if (*mt == ',') mt++;
                    stub[n++] = 0x68; *(uint32_t *)(stub + n) = (uint32_t)(uintptr_t)nm; n += 4;
                    stub[n] = 0xE8; *(int32_t *)(stub + n + 1) = (int32_t)(play - ((uint32_t)(uintptr_t)stub + n + 5)); n += 5;
                    stub[n++] = 0x83; stub[n++] = 0xC4; stub[n++] = 0x04;
                }
            }
            if (g_opt.intro) { stub[n] = 0xE9; *(int32_t *)(stub + n + 1) = (int32_t)(intro - ((uint32_t)(uintptr_t)stub + n + 5)); n += 5; }   /* jmp intro */
            else {                                                       /* intro movies switched off: run the intro's prologue, then */
                static const uint8_t pro[] = { 0x53, 0x56, 0x57, 0x55, 0x89, 0xE5 };   /* continue after its two play calls (it also */
                memcpy(stub + n, pro, sizeof pro); n += sizeof pro;                   /* does start-up work: skipping it exits the game) */
                uint32_t after = intro + 0x28;
                stub[n] = 0xE9; *(int32_t *)(stub + n + 1) = (int32_t)(after - ((uint32_t)(uintptr_t)stub + n + 5)); n += 5;
            }
#undef CALLFN
            *(int32_t *)(cs + 1) = (int32_t)((uint32_t)(uintptr_t)stub - ((uint32_t)(uintptr_t)cs + 5));
            LOG("movies: %d .FVF files will be registered with the game's resource table\n", cnt);
        } else LOG("warning: expected call obj1+0x3c2e at obj1+0x3c13; movies stay unavailable\n");
    }
    {   /* The pointer is Windows' (see cursor_update): the game's own drawing of it returns at once. */
        static const uint8_t want[] = { 0x06, 0x53, 0x56, 0x57, 0xA1 }; uint8_t *tp = (uint8_t *)(uintptr_t)(g_obj[0].base + 0x24600);
        if (!memcmp(tp, want, sizeof want) && *(uint32_t *)(uintptr_t)(tp + 5) == g_obj[1].base + 0x61354) { tp[0] = 0xC3; g_ptr_patched = 1; LOG("pointer: drawn by Windows\n"); }
        else LOG("warning: unexpected bytes at obj1+0x24600; the pointer stays the game's\n");
    }
    {   /* Ship turning in tactical: the ship update (obj1+0x7bc6a) moves ships by elapsed time but turns them a fixed step per
         * call, i.e. per frame drawn. At obj1+0x7c1e4 the three turn amounts (floats at [ebp-4], [ebp-0xc], [ebp-8]) are about
         * to be rounded into the ship's +0x18..+0x20; an INT3 there lets the host scale them by the elapsed time the update
         * already has ([ebp-0x24], seconds), so ships turn at the same speed at any frame rate (see turn_scale). */
        static const uint8_t want[] = { 0x8B, 0x45, 0xEC, 0xD9, 0x45, 0xFC, 0xE8 };
        uint8_t *tp = (uint8_t *)(uintptr_t)(g_obj[0].base + 0x7c1e4);
        if (getenv("STTNG_HOST_NOTURN")) LOG("turning: left to the game (STTNG_HOST_NOTURN)\n");      /* testing */
        else if (!memcmp(tp, want, sizeof want)) { tp[0] = 0xCC; LOG("turning: ship turns scaled by elapsed time (obj1+0x7c1e4)\n"); }
        else LOG("warning: unexpected bytes at obj1+0x7c1e4; ship turning stays tied to the frame rate\n");
    }
    {   /* WIDESCREEN tactical view. obj1+0x8a6cf sets up the 3D renderer from the view block at obj2+0x7838c (x0, y0, x1, y1,
         * width, height, offset): buffer base 0x1214ac = back buffer [0x1534c] + y0*640 + x0, pitch 0x1214c0 = 640, size 0x1214c4
         * x 0x1214c8. INT3s: on its call to obj1+0xacc68 (the host points the 320x220 tactical view at a wider buffer of its own),
         * on the field-of-view function obj1+0xa99b4 (a wider angle keeps the scale) and on the tactical frame's call to the
         * renderer's frame start at obj1+0x729d3 (after the game cleared its view and drew the stars: the host keeps the finished
         * frame and starts the next one from those stars). */
        static const uint8_t vwant[] = { 0x53, 0x56, 0x83, 0xEC, 0x24 };
        uint8_t *tp = (uint8_t *)(uintptr_t)(g_obj[0].base + 0x8a731), *fp = (uint8_t *)(uintptr_t)(g_obj[0].base + 0x729d3), *vp = (uint8_t *)(uintptr_t)(g_obj[0].base + 0xa99b4);
        uint8_t *pp = (uint8_t *)(uintptr_t)(g_obj[0].base + 0x72b74);   /* after the panel tab is drawn: call obj1+0x8268d */
        if (tp[0] == 0xE8 && fp[0] == 0xE8 && pp[0] == 0xE8 && !memcmp(vp, vwant, sizeof vwant)) { tp[0] = fp[0] = vp[0] = pp[0] = 0xCC; g_wide_patched = 1; tc_install(); LOG("widescreen: tactical view hooks installed (%s)\n", g_opt.wide ? "on" : "off"); }
        else LOG("warning: unexpected bytes at the 3D view setup; no wide tactical view\n");
    }
    if (getenv("STTNG_HOST_COUNT")) {           /* testing: "a,b,..." obj1 offsets of a push ebx or a call to count */
        const char *p = getenv("STTNG_HOST_COUNT");
        while (*p && g_ncount < 16) {
            unsigned off = (unsigned)strtoul(p, (char **)&p, 16); uint8_t *ip = (uint8_t *)(uintptr_t)(g_obj[0].base + off);
            if (ip[0] == 0x53 || ip[0] == 0xE8) { g_count_at[g_ncount] = (uint32_t)(uintptr_t)ip; g_count_op[g_ncount] = ip[0];
                g_count_rel[g_ncount] = ip[0] == 0xE8 ? *(int32_t *)(ip + 1) : 0; ip[0] = 0xCC; g_ncount++; LOG("counting obj1+%x\n", off); }
            else LOG("count: obj1+%x is not a push ebx or call\n", off);
            while (*p == ',' || *p == ' ') p++;
        }
    }
    {   /* The sound update (obj1+0x134a4) walks the sound list (head obj2+0x9ee78; node: +0 sound, +8 next), taking the next
         * node before it handles the current sound; handling it can free other sounds in the list (obj1+0x1322c frees every
         * finished one; other paths too), and when that was the next node the walk read a freed (zeroed) node and the game
         * crashed at obj1+0x1358e. The walk's first two instructions (obj1+0x1358b: mov ebx,[ebp]; mov al,[ebx+0x5c]) become
         * a call of a stub that first looks for the node in the list: found, it does the same; not found, it ends the pass the
         * game's own way (EBP = a dummy node whose next is 0, AL = 7: no state, so the loop's test of the next node ends it and
         * its exit clears the busy flag; the next update handles the rest moments later). No trap: the game waits for sounds
         * in a loop that runs this walk every few microseconds (an INT3 here stalled about one start-up in 40). */
        uint8_t *wp = (uint8_t *)(uintptr_t)(g_obj[0].base + 0x1358b);
        static const uint8_t want[] = { 0x8B, 0x5D, 0x00, 0x8A, 0x43, 0x5C, 0x8B, 0x6D, 0x08, 0x3C, 0x06 };
        uint8_t *st = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (getenv("STTNG_HOST_NOSNDFIX")) LOG("sound list: walk check off (STTNG_HOST_NOSNDFIX)\n");
        else if (st && !memcmp(wp, want, sizeof want)) {
            uint32_t head = g_obj[1].base + 0x9ee78, dummy = (uint32_t)(uintptr_t)(st + 0x100);
            g_sndwalk_cut = (volatile uint32_t *)(uintptr_t)(st + 0x120);
            uint8_t *q = st, *jz, *je, *jnz;
            *q++ = 0x51; *q++ = 0x52;                                           /* push ecx; push edx */
            *q++ = 0x8B; *q++ = 0x0D; memcpy(q, &head, 4); q += 4;              /* mov ecx, [head] */
            *q++ = 0xBA; { uint32_t n = 1024; memcpy(q, &n, 4); q += 4; }       /* mov edx, 1024 */
            uint8_t *loop = q;
            *q++ = 0x85; *q++ = 0xC9; *q++ = 0x74; jz = q++;                    /* test ecx, ecx; jz notfound */
            *q++ = 0x39; *q++ = 0xE9; *q++ = 0x74; je = q++;                    /* cmp ecx, ebp; je found */
            *q++ = 0x8B; *q++ = 0x49; *q++ = 0x08;                              /* mov ecx, [ecx+8] */
            *q++ = 0x4A; *q++ = 0x75; jnz = q++; *jnz = (uint8_t)(loop - (jnz + 1));   /* dec edx; jnz loop */
            *jz = (uint8_t)(q - (jz + 1));                                      /* notfound: */
            *q++ = 0x5A; *q++ = 0x59;                                           /* pop edx; pop ecx */
            *q++ = 0xBD; memcpy(q, &dummy, 4); q += 4;                          /* mov ebp, dummy */
            *q++ = 0xBB; memcpy(q, &dummy, 4); q += 4;                          /* mov ebx, dummy */
            *q++ = 0xB0; *q++ = 0x07;                                           /* mov al, 7 */
            { uint32_t ca = (uint32_t)(uintptr_t)g_sndwalk_cut; *q++ = 0xFF; *q++ = 0x05; memcpy(q, &ca, 4); q += 4; }   /* inc dword [cut] */
            *q++ = 0xC3;                                                        /* ret */
            *je = (uint8_t)(q - (je + 1));                                      /* found: */
            *q++ = 0x5A; *q++ = 0x59;                                           /* pop edx; pop ecx */
            *q++ = 0x8B; *q++ = 0x5D; *q++ = 0x00; *q++ = 0x8A; *q++ = 0x43; *q++ = 0x5C;   /* mov ebx, [ebp]; mov al, [ebx+0x5c] */
            *q++ = 0xC3;
            int32_t rel = (int32_t)((uint32_t)(uintptr_t)st - ((uint32_t)(uintptr_t)wp + 5));
            wp[0] = 0xE8; memcpy(wp + 1, &rel, 4); wp[5] = 0x90;                 /* call stub; nop */
            g_sndwalk_patched = 1; LOG("sound list: walk check installed (stub %p, %d bytes)\n", st, (int)(q - st));
        } else LOG("warning: unexpected bytes at obj1+0x1358b; sound list walk not checked\n");
    }
    if (getenv("STTNG_HOST_SNDLIST")) {        /* testing: the nine writes of the sound list head (mov [obj2+0x9ee78], eax) */
        static const uint32_t at[] = { 0x122f9, 0x123c5, 0x12422, 0x1259f, 0x1280c, 0x12a16, 0x131b9, 0x13544, 0x13b43 };
        for (int i = 0; i < 9; i++) { uint8_t *ip = (uint8_t *)(uintptr_t)(g_obj[0].base + at[i]);
            if (ip[0] == 0xA3 && *(uint32_t *)(ip + 1) == g_obj[1].base + 0x9ee78) { ip[0] = 0xCC; g_sl_at[g_nsl++] = (uint32_t)(uintptr_t)ip; } }
        LOG("sndlist: %d writes trapped\n", g_nsl);
    }
    {   /* AUTO-SAVE: an INT3 on the UI loop's call of obj1+0x2bc19 at obj1+0xc13e (see autosave_pick) */
        uint8_t *ap = (uint8_t *)(uintptr_t)(g_obj[0].base + AS_SITE);
        uint32_t t = ap[0] == 0xE8 ? (uint32_t)(uintptr_t)ap + 5 + *(int32_t *)(ap + 1) : 0;
        if (t == g_obj[0].base + 0x2bc19) { g_as_target = t; ap[0] = 0xCC; g_as_patched = 1;
            LOG("autosave: hook installed (every %d min of play, slots %d-9)\n", g_opt.asave, 10 - g_opt.aslots); }
        else LOG("warning: unexpected bytes at obj1+0x%x; no auto-save\n", AS_SITE);
    }
    if (!getenv("STTNG_HOST_NOPALHOOK")) {   /* palette upload loops done at once (see veh_inner) */
        int okp = 1; for (int i = 0; i < 4; i++) { const uint8_t *b = (const uint8_t *)(uintptr_t)(g_obj[0].base + g_palsite[i].at); if (b[0] != g_palsite[i].first) okp = 0; }
        if (okp) { for (int i = 0; i < 4; i++) *(uint8_t *)(uintptr_t)(g_obj[0].base + g_palsite[i].at) = 0xCC; g_pal_patched = 1; LOG("palette: upload loops hooked\n"); }
        else LOG("warning: unexpected bytes at the palette loops; not hooked\n");
    }
    {   /* "engage warp" in tactical (see veh_inner) */
        uint8_t *a = (uint8_t *)(uintptr_t)(g_obj[0].base + 0x7ef28);
        if (a[0] == 0x53 && a[1] == 0x56) { a[0] = 0xCC; g_warp_patched = 1; LOG("warp: tactical warp hook installed\n"); }
        else LOG("warning: unexpected bytes at obj1+0x7ef28; Worf may still warp out\n");
        a = (uint8_t *)(uintptr_t)(g_obj[0].base + 0x7e8c1);
        if (a[0] == 0x53 && a[1] == 0x56) { a[0] = 0xCC; g_jump_patched = 1; } }
    {   /* the tactical camera: INT3 on the first byte (push ebx) of obj1+0x7f3d6 and obj1+0x7f45c */
        uint8_t *a = (uint8_t *)(uintptr_t)(g_obj[0].base + 0x7f3d6), *b = (uint8_t *)(uintptr_t)(g_obj[0].base + 0x7f45c);
        if (a[0] == 0x53 && a[1] == 0x56 && b[0] == 0x53 && b[1] == 0x56) { a[0] = 0xCC; b[0] = 0xCC; g_cam_patched = 1; LOG("camera: hooks installed\n"); }
        else LOG("warning: unexpected bytes at obj1+0x7f3d6 / 0x7f45c; no camera option\n");
    }
    {   /* Worf's tactics: an INT3 on the ship update's call of his AI (call obj1+0x67324 at obj1+0x84d71) */
        uint8_t *wp = (uint8_t *)(uintptr_t)(g_obj[0].base + 0x84d71);
        if (wp[0] == 0xE8 && (uint32_t)(uintptr_t)wp + 5 + *(int32_t *)(wp + 1) == g_obj[0].base + 0x67324) { wp[0] = 0xCC; g_worf_patched = 1; LOG("worf: tactics hook installed\n"); }
        else LOG("warning: unexpected bytes at obj1+0x84d71; no Worf tactics\n");
    }
    g_code_snap = malloc(g_obj[0].vsize);
    if (g_code_snap) memcpy(g_code_snap, (void *)(uintptr_t)g_obj[0].base, g_obj[0].vsize);
    if (getenv("STTNG_HOST_DUMP")) {            /* write the relocated objects for offline analysis, then stop */
        for (uint32_t i = 0; i < h->nobj; i++) {
            char nm[32]; snprintf(nm, sizeof nm, "obj%u.bin", i + 1);
            FILE *o = fopen(nm, "wb"); fwrite((void *)(uintptr_t)g_obj[i].base, 1, g_obj[i].vsize, o); fclose(o);
        }
        LOG("dumped objects (base 0x%x and 0x%x)\n", g_obj[0].base, g_obj[1].base);
        return 0;
    }
    uint32_t entry = g_obj[h->eip_obj - 1].base + h->eip;
    uint32_t stack = g_obj[h->esp_obj - 1].base + h->esp;
    LOG("entry 0x%08x, stack 0x%08x; first bytes:", entry, stack);
    for (int i = 0; i < 16; i++) LOG(" %02X", *(uint8_t *)(uintptr_t)(entry + i));
    LOG("\n");
    GetCurrentDirectoryA(sizeof g_root, g_root);                  /* started in game\STTNG: DOS C:\ is its parent */
    { char *s = strrchr(g_root, '\\'); if (s) *s = 0; }
    g_psp = VirtualAlloc(NULL, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    memset(g_psp, 0, 0x1000);
    g_psp[0] = 0xCD; g_psp[1] = 0x20;      /* INT 20h */
    g_psp[0x80] = 0; g_psp[0x81] = '\r';   /* empty command tail */
    /* Startup patches (object 1 offsets). The Watcom startup addresses the DOS PSP through ES with a register
     * offset (EDI=0x81 = command tail). DOS/4G's ES has the PSP as base; ours has base 0, so point EDI at our PSP. */
    {
        /* Also ESI = 0 is the environment offset (scanned for "NO87="). The two instructions
         *   a2602: sub esi,esi (2)   a2604: mov edi,0x81 (5)
         * are replaced by a jump to a stub that loads real pointers and jumps back to a2609. */
        uint8_t *env = g_psp + 0x800;
        static const char env_init[] = "\0\0\1\0STTNG.EXE";   /* empty environment, then argc word and program name */
        memcpy(env, env_init, sizeof env_init);
        uint16_t flat_ds; __asm__ volatile ("movw %%ds, %0" : "=r"(flat_ds));
        *(uint16_t *)(g_psp + 0x2C) = flat_ds;                /* PSP environment 'selector' = our flat DS */
        uint8_t *stub = VirtualAlloc(NULL, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        uint32_t site = g_obj[0].base + 0xA2602, back = g_obj[0].base + 0xA2609;
        stub[0] = 0xBE; *(uint32_t *)(stub + 1) = (uint32_t)(uintptr_t)env;                  /* mov esi, env */
        stub[5] = 0xBF; *(uint32_t *)(stub + 6) = (uint32_t)(uintptr_t)g_psp + 0x81;         /* mov edi, psp+0x81 */
        stub[10] = 0xE9; *(uint32_t *)(stub + 11) = back - (uint32_t)(uintptr_t)(stub + 15); /* jmp back */
        uint8_t *p = (uint8_t *)(uintptr_t)site;
        p[0] = 0xE9; *(uint32_t *)(p + 1) = (uint32_t)(uintptr_t)stub - (site + 5); p[5] = 0x90; p[6] = 0x90;
    }
    AddVectoredExceptionHandler(1, veh);
    SetUnhandledExceptionFilter(last_chance);
    start_timer();
    __asm__ volatile ("movl %0, %%esp\n\txorl %%ebp, %%ebp\n\tjmp *%1" :: "r"(stack), "r"(entry) : "memory");
    return 0;
}
