/*
 * startrek-unity native host, milestone 1: load STTNG.OVL (DOS/4G LE, flat 32-bit) into a 32-bit Windows
 * process at its fixed addresses, apply fixups, jump to the entry point and log every DOS interrupt or
 * port access the game makes. Nothing here emulates a CPU: the game's code runs natively.
 *
 * Build: host\build.ps1      Run: host\sttng-host.exe game\STTNG\STTNG.OVL
 */
#define _WIN32_WINNT 0x0601
#include <windows.h>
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
static int g_vif = 1;          /* virtual interrupt flag (CLI/STI are privileged in Windows) */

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

static int load_objects(void)
{
    const LE_HEADER *h = g_img.h;
    if (h->nobj > 8) { LOG("too many objects\n"); return -1; }
    for (uint32_t i = 0; i < h->nobj; i++) {
        memcpy(&g_obj[i], g_file + g_img.le_off + h->obj_tbl + i * sizeof(LE_OBJECT), sizeof(LE_OBJECT));
        LE_OBJECT *o = &g_obj[i];
        SIZE_T sz = (o->vsize + 0xFFF) & ~0xFFFu;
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
static const char *region_of(uint32_t a, uint32_t *off)
{
    static char buf[32];
    for (uint32_t i = 0; i < g_img.h->nobj; i++)
        if (a >= g_obj[i].base && a < g_obj[i].base + g_obj[i].vsize) { *off = a - g_obj[i].base; snprintf(buf, sizeof buf, "obj%u", i + 1); return buf; }
    *off = a; return "?";
}

#define SET_AX(c, v) ((c)->Eax = ((c)->Eax & ~0xFFFFu) | ((v) & 0xFFFFu))
#define CF_CLEAR(c)  ((c)->EFlags &= ~1u)
#define CF_SET(c)    ((c)->EFlags |= 1u)

/* Software interrupts the game makes. Return 1 when handled (the caller steps over the INT). */
static int dos_int(uint8_t n, CONTEXT *c)
{
    unsigned ax = c->Eax & 0xFFFF, ah = ax >> 8;
    if (n == 0x21) {
        switch (ah) {
        case 0x30: SET_AX(c, 0x0005); return 1;                         /* DOS version 5.0 */
        case 0xFF: SET_AX(c, 0x0001); return 1;                         /* DOS/4G identify (AL != 0 = present) */
        case 0x4C: LOG("program exit, code %lu\n", c->Eax & 0xFF); ExitProcess(c->Eax & 0xFF);
        }
    } else if (n == 0x31) {                                              /* DPMI */
        switch (ax) {
        case 0x0006: c->Ecx = 0; c->Edx = 0; CF_CLEAR(c); return 1;     /* segment base: flat, 0 */
        }
    }
    return 0;
}

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
    CONTEXT *c = ep->ContextRecord;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_PRIV_INSTRUCTION && code != EXCEPTION_ILLEGAL_INSTRUCTION)
        return EXCEPTION_CONTINUE_SEARCH;
    const uint8_t *ip = (const uint8_t *)(uintptr_t)c->Eip;
    int k = 0;
    while (ip[k] == 0x66 || ip[k] == 0x67) k++;
    uint32_t off; const char *reg = region_of(c->Eip, &off);
    if (ip[k] == 0xCD) {
        uint8_t n = ip[k + 1];
        if (g_traps++ < 400)
            LOG("INT %02Xh at %s+0x%x  AX=%04lX BX=%08lX CX=%08lX DX=%08lX\n", n, reg, off, c->Eax & 0xFFFF, c->Ebx, c->Ecx, c->Edx);
        if (dos_int(n, c)) { c->Eip += k + 2; return EXCEPTION_CONTINUE_EXECUTION; }
        LOG("stopping at first unhandled interrupt (INT %02Xh AX=%04lX)\n", n, c->Eax & 0xFFFF);
        ExitProcess(10);
    }
    if (ip[k] == 0xFA || ip[k] == 0xFB) {      /* CLI / STI: track a virtual interrupt flag, nothing else to do */
        g_vif = ip[k] == 0xFB;
        c->Eip += k + 1; return EXCEPTION_CONTINUE_EXECUTION;
    }
    LOG("fault code=%08lX at %s+0x%x (0x%08lx) bytes:", code, reg, off, c->Eip);
    for (int i = 0; i < 12; i++) LOG(" %02X", ip[i]);
    LOG("\n  EAX=%08lX EBX=%08lX ECX=%08lX EDX=%08lX ESI=%08lX EDI=%08lX EBP=%08lX ESP=%08lX\n",
        c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
    ExitProcess(11);
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s STTNG.OVL [data-base: lz|0]\n", argv[0]); return 1; }
    g_log = fopen("host.log", "w");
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
    uint32_t entry = g_obj[h->eip_obj - 1].base + h->eip;
    uint32_t stack = g_obj[h->esp_obj - 1].base + h->esp;
    LOG("entry 0x%08x, stack 0x%08x; first bytes:", entry, stack);
    for (int i = 0; i < 16; i++) LOG(" %02X", *(uint8_t *)(uintptr_t)(entry + i));
    LOG("\n");
    AddVectoredExceptionHandler(1, veh);
    __asm__ volatile ("movl %0, %%esp\n\txorl %%ebp, %%ebp\n\tjmp *%1" :: "r"(stack), "r"(entry) : "memory");
    return 0;
}
