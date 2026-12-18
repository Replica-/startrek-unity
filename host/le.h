/* Minimal LE (DOS/4G) executable parser. Little-endian host assumed. */
#ifndef LE_H
#define LE_H
#include <stdint.h>
#include <stddef.h>

#pragma pack(push, 1)
typedef struct {
    char     sig[2];            /* "LE" */
    uint8_t  byte_order, word_order;
    uint32_t format_level;
    uint16_t cpu, os;
    uint32_t version;
    uint32_t flags;
    uint32_t pages;
    uint32_t eip_obj, eip;
    uint32_t esp_obj, esp;
    uint32_t page_size;
    uint32_t last_page_bytes;   /* LE: bytes on last page (LX: page offset shift) */
    uint32_t fixup_size, fixup_cksum;
    uint32_t loader_size, loader_cksum;
    uint32_t obj_tbl, nobj, obj_pagemap, obj_iter;
    uint32_t rsrc_tbl, nrsrc, rname_tbl, entry_tbl;
    uint32_t mdir, nmdir;
    uint32_t fixup_page_tbl, fixup_rec_tbl;
    uint32_t import_mod_tbl, nimport_mod, import_proc_tbl;
    uint32_t per_page_cksum, data_pages, preload;
    uint32_t nonres_off, nonres_size, nonres_cksum;
    uint32_t auto_ds, debug_off, debug_len;
    uint32_t inst_preload, inst_demand, heap, stack;
} LE_HEADER;

typedef struct {
    uint32_t vsize, base, flags, pagemap_index, npages, reserved;
} LE_OBJECT;
#pragma pack(pop)

#define LE_OBJ_32BIT 0x2000

typedef struct {
    const uint8_t *file;        /* whole file */
    size_t         size;
    size_t         mz_off;      /* start of the MZ stub that precedes the LE header */
    size_t         le_off;      /* LE header offset in file */
    const LE_HEADER *h;
} LE_IMAGE;

int le_open(LE_IMAGE *img, const uint8_t *file, size_t size);

#endif
