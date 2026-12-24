/* True-colour renderer for the wide tactical view. Included by host.c.
 *
 * The game's 3D library draws every polygon through two functions: obj1+0xacd70(verts, surface, type, n, transparency) with a
 * depth buffer and obj1+0xaceb8 (same arguments) without. They pick one of ~150 scan-line loops which write palette indices and
 * light them through 256-colour tables. The host takes the polygons there instead (tc_poly), and worker
 * threads draw the frame in 32-bit colour: perspective-correct, bilinear and mip-mapped textures, light and blending computed per
 * pixel. Textures come from the game's 8-bit images, or from hd\NAME.bmp (24-bit, any size) next to the exe if there is one.
 *
 * Vertex (7 ints): x, y (pixels), z (constant / distance: larger is nearer, linear on screen), +0xc blend towards the fog/shine
 * colour (65536 = all), +0x10 brightness (65536 = the texture's own, up to 2x), u, v (16.16 texels, texel i centred on i).
 * Type & 31: 0 flat; 1/2 texture, brightness + blend; 3 flat, both; 4 flat; 5/6 texture, brightness; 7 flat, brightness;
 * 8/9 texture, blend; 10/11 texture; in 2, 6, 9 and 11 texel value 0 is a hole. Flat polygons pass a 15-bit colour as surface.
 * Surface: +0xc width, +0x10 height, +0x14 texels. Loaded textures: list at obj2+0x146998 { name[0x50], uses, +0x54 surface,
 * +0x58 next }. Palette the 3D tables were made from: obj2+0x15e284 (r), 0x14c484 (g), 0x14d884 (b), 8-bit. */
#include "tcdraw.h"

static TcFrame *g_tcf[2]; static int g_tc_cur;                    /* the one being recorded; the other is being drawn */
uint32_t *g_tc_col; static uint32_t *g_tc_show; static TcScratch *g_tc_scr;   /* WBUF_P x WBUF_H; colour 0 = nothing drawn (the background) */
static TcTex *g_tc_tex[TC_NTEX]; static uint32_t g_tc_frame;
static volatile LONG g_tc_band, g_tc_left; static HANDLE g_tc_go, g_tc_done; static TcFrame *volatile g_tc_job;
static int g_tc_ready, g_tc_pending; static uint8_t *g_tc_tramp[2];
uint8_t g_tc_knee[1024];                                    /* brightness 0..4 -> 0..255 with a soft shoulder */
static uint8_t g_tc_basepal[256][3]; static volatile int g_tc_havepal; static char g_tc_dir[MAX_PATH];
uint32_t g_tc_fog;

static uint32_t tc_palsum(void)
{
    uint32_t o2 = g_obj[1].base, h = 2166136261u; const uint8_t *r = (const uint8_t *)(uintptr_t)(o2 + 0x15e284),
        *g = (const uint8_t *)(uintptr_t)(o2 + 0x14c484), *b = (const uint8_t *)(uintptr_t)(o2 + 0x14d884);
    for (int i = 0; i < 256; i++) h = (h ^ (r[i] << 16 | g[i] << 8 | b[i])) * 16777619u;
    return h;
}
static uint32_t tc_sum(const uint8_t *p, int n)                    /* which picture it is: up to 512 texels spread over it */
{
    uint32_t h = 2166136261u; int st = n / 509; if (st < 1) st = 1;
    for (int i = 0; i < n; i += st) h = (h ^ p[i]) * 16777619u;
    return h;
}
static void tc_mips(TcTex *t)
{
    t->nm = 1;
    while (t->nm < TC_MIPS) {
        TcMip *a = &t->m[t->nm - 1], *b = &t->m[t->nm]; if (a->w < 8 || a->h < 8) break;
        b->w = a->w / 2; b->h = a->h / 2; b->px = malloc((size_t)b->w * b->h * 4); if (!b->px) break;
        for (int y = 0; y < b->h; y++) { const uint32_t *p = a->px + 2 * y * a->w, *q = p + a->w; uint32_t *d = b->px + y * b->w;
            for (int x = 0; x < b->w; x++) {
                uint32_t c[4] = { p[2 * x], p[2 * x + 1], q[2 * x], q[2 * x + 1] }, rb = 0x20002, ag = 0x20002;
                for (int i = 0; i < 4; i++) { rb += c[i] & 0xFF00FF; ag += c[i] >> 8 & 0xFF00FF; }
                d[x] = (rb >> 2 & 0xFF00FF) | (ag >> 2 & 0xFF00FF) << 8;
            } }
        t->nm++;
    }
}
static void tc_wait(void) { if (g_tc_pending) { WaitForSingleObject(g_tc_done, INFINITE); g_tc_pending = 0; } }
static size_t g_tc_bytes; static size_t tc_size(const TcTex *t) { size_t n = 0; for (int i = 0; i < t->nm; i++) n += (size_t)t->m[i].w * t->m[i].h * 4; return n; }   /* without the full-colour originals */
static void tc_free(TcTex *t) { if (!t->orig) g_tc_bytes -= tc_size(t); free(t->orig); for (int i = 0; i < t->nm; i++) free(t->m[i].px); free(t); }

/* Small pictures with holes and no name are effects (explosion frames of 74x45 ...), shown far larger than they are: 4x, smooth
 * (cubic B-spline) and with soft edges. Colours stay multiplied by the coverage, as for the other textures with holes. */
static void __attribute__((noinline)) tc_soften(TcTex *t)
{
    enum { K = 4 }; int w = t->w, h = t->h, W = w * K, H = h * K, holes = 0; TcMip *m = &t->m[0]; float c[K][4];
    for (int i = 0; i < w * h; i++) holes += !(m->px[i] >> 24);
    if (w * h > 128 * 128 || w < 16 || h < 16 || holes * 20 < w * h) return;
    uint32_t *o = malloc((size_t)W * H * 4); float *r = malloc((size_t)W * h * 16); if (!o || !r) { free(o); free(r); return; }
    for (int k = 0; k < K; k++) { float f = (k + 0.5f) / K + 0.5f; f -= (int)f; float g = 1 - f;
        c[k][0] = g * g * g / 6; c[k][1] = (3 * f * f * f - 6 * f * f + 4) / 6; c[k][2] = (3 * g * g * g - 6 * g * g + 4) / 6; c[k][3] = f * f * f / 6; }
    for (int y = 0; y < h; y++) for (int x = 0; x < W; x++) {
        int x0 = (x + K / 2) / K - 1; float *d = r + ((size_t)y * W + x) * 4; d[0] = d[1] = d[2] = d[3] = 0;
        for (int j = 0; j < 4; j++) { int sx = x0 - 1 + j; if (sx < 0 || sx >= w) continue; uint32_t p = m->px[y * w + sx]; float q = c[x % K][j];
            if (p >> 24) { d[0] += q * (p & 255); d[1] += q * (p >> 8 & 255); d[2] += q * (p >> 16 & 255); d[3] += q; } }
    }
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        int y0 = (y + K / 2) / K - 1; float e[4] = { 0 };
        for (int j = 0; j < 4; j++) { int sy = y0 - 1 + j; if (sy < 0 || sy >= h) continue; const float *q = r + ((size_t)sy * W + x) * 4; for (int i = 0; i < 4; i++) e[i] += c[y % K][j] * q[i]; }
        float a = (e[3] - 0.2f) / 0.6f; if (a <= 0) { o[y * W + x] = 0; continue; } if (a > 1) a = 1; a = a * a * (3 - 2 * a); float g = a / e[3]; uint32_t v = (uint32_t)(a * 255) << 24;
        for (int i = 0; i < 3; i++) { float z = e[i] * g; v |= (uint32_t)(z > 255 ? 255 : z) << (8 * i); }
        o[y * W + x] = v;
    }
    free(r); free(m->px); m->px = o; m->w = W; m->h = H; t->soft = 1;
}
/* The hd folder, read by a thread of its own from the start of the game: the game never waits for the disk (on a busy one a file
 * can take seconds). Until a picture is there its 8-bit version is shown. state: 0 not read yet, 1 there, 2 unusable. */
static struct TcHd { char name[24]; volatile LONG state, want; TcMip m; } *g_tc_hd; static int g_tc_nhd; static volatile LONG g_tc_hddone;
static void tc_read_bmp(struct TcHd *e)
{
    char fn[MAX_PATH + 40]; snprintf(fn, sizeof fn, "%shd\\%s.bmp", g_tc_dir, e->name);
    HANDLE f = CreateFileA(fn, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL); LONG st = 2; uint8_t *b = NULL;
    if (f != INVALID_HANDLE_VALUE) {
        DWORD n = GetFileSize(f, NULL), got = 0; if (n >= 54 && n < 64u << 20) b = malloc(n);
        if (b && ReadFile(f, b, n, &got, NULL) && got == n && b[0] == 'B' && b[1] == 'M' && *(uint16_t *)(b + 28) == 24 && *(uint32_t *)(b + 30) == 0) {
            int w = *(int32_t *)(b + 18), h = *(int32_t *)(b + 22), up = h > 0; if (h < 0) h = -h; uint32_t off = *(uint32_t *)(b + 10);
            if (w > 0 && w <= 4096 && h > 0 && h <= 4096 && off <= n && (size_t)((w * 3 + 3) & ~3) * h <= n - off) {
                int row = (w * 3 + 3) & ~3; uint32_t *px = malloc((size_t)w * h * 4);
                if (px) {
                    for (int y = 0; y < h; y++) { const uint8_t *q = b + off + (size_t)y * row; uint32_t *d = px + (size_t)(up ? h - 1 - y : y) * w;
                        for (int x = 0; x < w; x++) d[x] = 0xFF000000u | q[x * 3 + 2] << 16 | q[x * 3 + 1] << 8 | q[x * 3]; }
                    e->m.w = w; e->m.h = h; e->m.px = px; st = 1;
                }
            }
        }
        free(b); CloseHandle(f);
    }
    InterlockedExchange(&e->state, st);
}
static DWORD WINAPI tc_hd_thread(LPVOID a)
{
    (void)a; DWORD t0 = GetTickCount(); int ok = 0;
    for (int n = 0; n < g_tc_nhd; n++) {
        int k = -1; for (int i = 0; i < g_tc_nhd; i++) if (!g_tc_hd[i].state) { if (k < 0) k = i; if (g_tc_hd[i].want) { k = i; break; } }   /* what is on screen first */
        if (k >= 0) { tc_read_bmp(&g_tc_hd[k]); ok += g_tc_hd[k].state == 1; }
    }
    InterlockedExchange(&g_tc_hddone, 1); LOG("true colour: %d full-colour textures read in %.1f s\n", ok, (GetTickCount() - t0) / 1000.0); return 0;
}
static void tc_hd_start(void)
{
    char fn[MAX_PATH + 40]; WIN32_FIND_DATAA d; snprintf(fn, sizeof fn, "%shd\\*.bmp", g_tc_dir); HANDLE h = FindFirstFileA(fn, &d); int cap = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do { char *dot = strrchr(d.cFileName, '.'); if (!dot || dot - d.cFileName > 20) continue; *dot = 0;
            if (g_tc_nhd == cap) { void *q = realloc(g_tc_hd, (cap += 64) * sizeof *g_tc_hd); if (!q) break; g_tc_hd = q; }
            memset(&g_tc_hd[g_tc_nhd], 0, sizeof *g_tc_hd); snprintf(g_tc_hd[g_tc_nhd++].name, 24, "%.20s", d.cFileName);
        } while (FindNextFileA(h, &d));
        FindClose(h);
    }
    HANDLE t = g_tc_nhd ? CreateThread(NULL, 0, tc_hd_thread, NULL, 0, NULL) : NULL; if (t) CloseHandle(t); else g_tc_hddone = 1;
}
static struct TcHd *tc_hd_find(const char *name)                    /* NAME.IMG */
{
    char base[24]; snprintf(base, sizeof base, "%s", name); char *dot = strrchr(base, '.'); if (dot) *dot = 0;
    for (int i = 0; i < g_tc_nhd; i++) if (!_stricmp(g_tc_hd[i].name, base)) return &g_tc_hd[i];
    return NULL;
}
static int tc_load_hd(TcTex *t)                                     /* 1: t has its full-colour picture; 0: not (t->early: not yet) */
{
    struct TcHd *e = tc_hd_find(t->name); if (!e || e->state == 2) return 0;
    if (!e->state) { e->want = 1; t->early = 1; return 0; }
    size_t n = (size_t)e->m.w * e->m.h * 4; uint32_t *px = malloc(n); if (!px) return 0;
    memcpy(px, e->m.px, n); t->m[0].w = e->m.w; t->m[0].h = e->m.h; t->m[0].px = px; return 1;
}
static int tc_early_ready(const TcTex *t) { if (!t->name[0]) return g_tc_hddone; struct TcHd *e = tc_hd_find(t->name); return e && e->state == 1; }
/* A ship that is hit gets a copy of its texture with burn marks (without a name). If t (8-bit texels p) is such a copy of a texture
 * with a full-colour version, make its own: the full-colour one darkened as the copy is against the original. */
static int tc_lum(int i) { const uint8_t *c = g_tc_basepal[i]; return 2 * c[0] + 5 * c[1] + c[2] + 8; }
static int tc_damaged(TcTex *t, const uint8_t *p)
{
    int w = t->w, h = t->h, n = w * h, st = n / 2003 < 1 ? 1 : n / 2003; const TcTex *o = NULL;
    for (int i = 0; i < TC_NTEX && !o; i++) {
        const TcTex *q = g_tc_tex[i]; if (!q || !q->orig || q->w != w || q->h != h || q->palsum != t->palsum) continue;
        int same = 0, all = 0; for (int k = 0; k < n; k += st) { all++; same += p[k] == q->orig[k]; }
        if (same * 2 > all) o = q;
    }
    if (!o) return 0;
    int W = o->m[0].w, H = o->m[0].h; uint8_t *r = malloc(n); uint32_t *px = malloc((size_t)W * H * 4); if (!r || !px) { free(r); free(px); return 0; }
    for (int i = 0; i < n; i++) { int v = 255; if (p[i] != o->orig[i]) { v = tc_lum(p[i]) * 255 / tc_lum(o->orig[i]); if (v > 255) v = 255; } r[i] = v; }
    for (int y = 0; y < H; y++) {
        int sy = y * h * 16 / H, y0 = sy >> 4, fy = sy & 15, y1 = y0 + 1 < h ? y0 + 1 : y0; const uint32_t *s = o->m[0].px + (size_t)y * W; uint32_t *d = px + (size_t)y * W;
        for (int x = 0; x < W; x++) {
            int sx = x * w * 16 / W, x0 = sx >> 4, fx = sx & 15, x1 = x0 + 1 < w ? x0 + 1 : x0;
            unsigned v = (r[y0 * w + x0] * (16 - fx) + r[y0 * w + x1] * fx) * (16 - fy) + (r[y1 * w + x0] * (16 - fx) + r[y1 * w + x1] * fx) * fy;
            v = (v >> 8) + 1; d[x] = (s[x] & 0xFF000000) | ((s[x] & 0xFF00FF) * v >> 8 & 0xFF00FF) | ((s[x] & 0xFF00) * v >> 8 & 0xFF00);
        }
    }
    free(r); t->m[0].w = W; t->m[0].h = H; t->m[0].px = px; snprintf(t->name, sizeof t->name, "%s", o->name); return 2;
}
static uint32_t g_tc_pal_now;                                      /* tc_palsum at the start of this frame */
static TcTex *tc_texture(uint32_t surf)
{
    static uint32_t ls, lf, lt; static TcTex *l;                   /* the same as for the last polygon */
    if (surf < 0x10000) return NULL;
    const uint32_t *s = (const uint32_t *)(uintptr_t)surf; int w = (int)s[3], h = (int)s[4]; uint32_t tx = s[5];
    if (l && ls == surf && lf == g_tc_frame && lt == tx) return l;
    if (w < 1 || h < 1 || w > 4096 || h > 4096 || tx < 0x10000) return NULL;
    const uint8_t *p = (const uint8_t *)(uintptr_t)tx; uint32_t sum = tc_sum(p, w * h); int slot = -1; TcTex *t = NULL;
    for (int i = 0; i < TC_NTEX; i++) {
        TcTex *q = g_tc_tex[i]; if (!q) { if (slot < 0) slot = i; continue; }
        if (q->texels == tx && q->sum == sum && q->w == w && q->h == h && q->palsum == g_tc_pal_now) {
            if (q->early && q->seen != g_tc_frame) { q->seen = g_tc_frame; if (tc_early_ready(q)) { q->texels = 0; continue; } }   /* its full-colour picture has arrived: make it anew */
            t = q; break; }
    }
    if (!t) {
        if (slot < 0 || g_tc_bytes > 96u << 20) {                   /* full: drop those not used lately, once nothing draws with them */
            tc_wait();
            for (int i = 0; i < TC_NTEX; i++) if (g_tc_tex[i] && g_tc_frame - g_tc_tex[i]->used > 4 && !(g_tc_tex[i]->orig && g_tc_tex[i]->palsum == g_tc_pal_now)) { tc_free(g_tc_tex[i]); g_tc_tex[i] = NULL; slot = i; }
            if (slot < 0) return NULL;
        }
        t = calloc(1, sizeof *t); if (!t) return NULL;
        DWORD ms = timeGetTime();
        t->texels = tx; t->sum = sum; t->palsum = g_tc_pal_now; t->w = w; t->h = h;
        uint32_t o2 = g_obj[1].base, nd = *(uint32_t *)(uintptr_t)(o2 + 0x146998);
        for (int i = 0; nd >= 0x10000 && i < 2000; i++) {
            if (*(uint32_t *)(uintptr_t)(nd + 0x54) == surf) {     /* "TEXTURE\\NAME.IMG" */
                char nm[81]; snprintf(nm, sizeof nm, "%.80s", (const char *)(uintptr_t)nd); const char *q = nm; for (const char *c = nm; *c; c++) if (*c == '\\' || *c == '/') q = c + 1;
                snprintf(t->name, sizeof t->name, "%.20s", q); break; }
            nd = *(uint32_t *)(uintptr_t)(nd + 0x58);
        }
        t->hd = t->name[0] ? tc_load_hd(t) : tc_damaged(t, p); if (!t->hd && !t->name[0] && !g_tc_hddone) t->early = 1;
        if (t->hd == 1) {                                           /* the 8-bit original: its holes, and to know its damaged copies */
            t->orig = malloc((size_t)w * h); if (t->orig) memcpy(t->orig, p, (size_t)w * h);
            for (int y = 0; y < t->m[0].h; y++) { const uint8_t *q = p + (size_t)(y * h / t->m[0].h) * w; uint32_t *d = t->m[0].px + (size_t)y * t->m[0].w;
                for (int x = 0; x < t->m[0].w; x++) if (!q[x * w / t->m[0].w]) d[x] &= 0xFFFFFF; }
        }
        if (!t->hd) {
            t->m[0].w = w; t->m[0].h = h; t->m[0].px = malloc((size_t)w * h * 4); if (!t->m[0].px) { free(t); return NULL; }
            for (int i = 0; i < w * h; i++) { const uint8_t *c = g_tc_basepal[p[i]]; t->m[0].px[i] = (p[i] ? 0xFF000000u : 0) | c[0] << 16 | c[1] << 8 | c[2]; }
            if (!t->name[0]) {                                      /* uses the FPU: keep what the game has in it */
                uint8_t fpu[108]; __asm__ volatile ("fnsave %0" : "=m"(fpu) : : "memory"); tc_soften(t); __asm__ volatile ("frstor %0" : : "m"(fpu) : "memory"); }
        }
        t->glow = t->hd && (!_stricmp(t->name, "SAUCTOP.IMG") || !_stricmp(t->name, "SAUCBOT.IMG") || !_stricmp(t->name, "HULSIDE.IMG"));
        tc_mips(t); g_tc_tex[slot] = t; if (!t->orig) g_tc_bytes += tc_size(t);
        { static int nlog; if (nlog++ < 80) LOG("true colour: texture %s %dx%d%s (%dx%d), %u ms\n", t->name[0] ? t->name : "?", w, h, t->hd == 1 ? ", full-colour version" : t->hd ? ", full-colour version, damaged" : "", t->m[0].w, t->m[0].h, (unsigned)(timeGetTime() - ms)); }
    }
    t->used = g_tc_frame; ls = surf; lf = g_tc_frame; lt = tx; l = t;
    return t;
}

/* Which way the camera looks: the library's view matrix, obj2+0x121e94 (a point of the view = point of space * matrix). */
static void __attribute__((target("general-regs-only"))) tc_camera(TcFrame *f) { const uint32_t *s = (const uint32_t *)(uintptr_t)(g_obj[1].base + 0x121e94); uint32_t *d = (uint32_t *)f->m; for (int i = 0; i < 9; i++) d[i] = s[i]; }
/* From the game's drawing functions, on the game's stack: integers only (the game may hold values on the x87 stack). */
typedef void (*tc_fn)(int32_t *, uint32_t, uint32_t, int, int);
static void __attribute__((force_align_arg_pointer, target("general-regs-only"))) tc_poly(int32_t *v, uint32_t surf, uint32_t type, int n, int trans, int noz)
{
    if (!(g_wide_on && g_opt.tc && g_tc_ready)) { ((tc_fn)(uintptr_t)g_tc_tramp[noz])(v, surf, type, n, trans); return; }
    TcFrame *f = g_tcf[g_tc_cur]; int ty = type & 31; if (trans >= 0x4000 || ty > 11 || n < 3) return;
    int flat = ty == 0 || ty == 3 || ty == 4 || ty == 7; TcTex *t = NULL; uint32_t fc = 0;
    if (flat) { uint32_t r = surf >> 10 & 31, g = surf >> 5 & 31, b = surf & 31; fc = (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2); }
    else if (!(t = tc_texture(surf))) return;
    /* The library keeps the corners before projection next to the projected ones it passes: two pairs of buffers (the clipper goes back
     * and forth between them). x = int(X * focal / Z + 0.5) + middle. The worker projects them again, without rounding (tcdraw.c). */
    uint32_t o2 = g_obj[1].base, at = (uint32_t)(uintptr_t)v - o2; const uint32_t *ex = NULL;
    if (at == 0x17184c) ex = (const uint32_t *)(uintptr_t)(o2 + 0x171dc4); else if (at == 0x1712d4) ex = (const uint32_t *)(uintptr_t)(o2 + 0x170fb4);
    if (!f->n) { memcpy(&f->fx, (const void *)(uintptr_t)(o2 + 0x121e74), 8); memcpy(&f->fy, (const void *)(uintptr_t)(o2 + 0x121e7c), 8); memcpy(&f->zk, (const void *)(uintptr_t)(o2 + 0x124c4), 8);
                 f->cx = *(int32_t *)(uintptr_t)(o2 + 0x121ecc); f->cy = *(int32_t *)(uintptr_t)(o2 + 0x121ec8); tc_camera(f); }
    int solid = !noz && trans < 0x100 && ty != 2 && ty != 6 && ty != 9 && ty != 11;
    for (int k = 1; k + 1 < n && f->n < TC_MAXT; k++) {
        TcTri *q = &f->t[f->n]; const int32_t *s[3] = { v, v + 7 * k, v + 7 * (k + 1) };
        int y0 = s[0][1], y1 = y0; for (int i = 1; i < 3; i++) { if (s[i][1] < y0) y0 = s[i][1]; if (s[i][1] > y1) y1 = s[i][1]; }
        int x0 = s[0][0], x1 = x0; for (int i = 1; i < 3; i++) { if (s[i][0] < x0) x0 = s[i][0]; if (s[i][0] > x1) x1 = s[i][0]; }
        if ((y0 >= y1 && !ex) || y1 < 0 || y0 > f->H || y0 < -30000 || y1 > 30000 || x1 < 0 || x0 > f->W) continue;
        for (int i = 0; i < 3; i++) for (int j = 0; j < 7; j++) q->v[i][j] = s[i][j];
        q->tex = t; q->flat = fc; q->type = ty; q->noz = noz; q->trans = trans < 0x100 ? 0 : trans; q->y0 = y0; q->y1 = y1;
        q->x0 = x0 < -30000 ? -30000 : x0; q->x1 = x1 > 30000 ? 30000 : x1; q->exact = ex != NULL;
        if (ex) { const uint32_t *e[3] = { ex, ex + 4 * k, ex + 4 * (k + 1) }; for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) q->p[i][j] = e[i][j]; }
        f->n++; if (solid) f->solid = f->n;
    }
}
static void tc_hook_z(int32_t *v, uint32_t s, uint32_t t, int n, int a) { tc_poly(v, s, t, n, a, 0); }
static void tc_hook_noz(int32_t *v, uint32_t s, uint32_t t, int n, int a) { tc_poly(v, s, t, n, a, 1); }

static DWORD WINAPI __attribute__((force_align_arg_pointer)) tc_worker(void *arg)
{
    TcScratch *scr = g_tc_scr + (intptr_t)arg;
    for (;;) {
        WaitForSingleObject(g_tc_go, INFINITE); TcFrame *f = g_tc_job; int nb = (f->H + TC_BAND - 1) / TC_BAND; LONG b; tc_sky_stars(f, scr);
        while ((b = InterlockedIncrement(&g_tc_band) - 1) < nb) tc_draw_band(f, b, scr);
        if (!InterlockedDecrement(&g_tc_left)) {                    /* the last one out hands the picture to the display */
            AcquireSRWLockExclusive(&g_wide_lock); uint32_t *s = g_tc_show; g_tc_show = g_tc_col; g_tc_col = s; ReleaseSRWLockExclusive(&g_wide_lock);
            SetEvent(g_tc_done);
        }
    }
    return 0;
}
static DWORD WINAPI __attribute__((force_align_arg_pointer)) tc_sky_thread(LPVOID a) { (void)a; DWORD t = GetTickCount(); tc_sky_make(); LOG("true colour: sky made in %u ms\n", (unsigned)(GetTickCount() - t)); return 0; }
static int g_tc_nthr;
/* The exact corners must be the ones the game projected: within a pixel of its own, or the rounded ones are used. The clipper does not
 * always work out the exact ones (at the edges of the view it cuts the projected polygon). Uses the FPU: only from tc_next_frame. */
static void __attribute__((noinline)) tc_check(TcFrame *f)
{
    uint8_t fpu[108]; __asm__ volatile ("fnsave %0" : "=m"(fpu) : : "memory"); int bad = 0, ex = 0;
    for (int n = 0; n < f->n; n++) {
        TcTri *q = &f->t[n]; if (!q->exact) continue;
        ex++;
        for (int i = 0; i < 3 && q->exact; i++) {
            float p[3]; memcpy(p, q->p[i], sizeof p); if (!(p[2] > 1e-3f && p[2] < 1e9f)) { q->exact = 0; break; }
            double x = p[0] * f->fx / p[2] + f->cx - q->v[i][0], y = p[1] * f->fy / p[2] + f->cy - q->v[i][1];
            if (!(x > -1.01 && x < 1.01 && y > -1.01 && y < 1.01)) q->exact = 0;
        }
        bad += !q->exact;
    }
    __asm__ volatile ("frstor %0" : : "m"(fpu) : "memory");
    static DWORD t; if (f->n > 100 && GetTickCount() - t > 30000) { t = GetTickCount(); LOG("true colour: %d triangles, %d with exact corners, %d refused\n", f->n, ex - bad, bad); }
}
/* The lights. The game has one, plus 0.55 of light from everywhere: hardly any shade. Its table at obj2+0x146f64 (28 bytes each: 1 =
 * from a direction, the direction, the same in the axes of the ship being drawn; count +0x14707c, light from everywhere +0x147088)
 * is filled in anew here for each frame of the wide view: a strong sun, a weak light from the other side, a dark shadow side. The
 * length of the direction is the light's strength. Floats as bits: no FPU on the game's thread. */
static float g_tc_light[7] = { 0.30f, 0.45f, -0.70f, -0.82f, -0.26f, 0.16f, 0.24f };   /* everywhere; sun x, y, z; other side x, y, z */
static void tc_lights(void)
{
    uint32_t o2 = g_obj[1].base; const uint32_t *l = (const uint32_t *)g_tc_light; uint32_t *t = (uint32_t *)(uintptr_t)(o2 + 0x146f64);
    if (*(int32_t *)(uintptr_t)(o2 + 0x14707c) < 1) return;            /* the game has not set up its own */
    for (int i = 0; i < 2; i++) { t[7 * i] = 1; for (int k = 0; k < 3; k++) t[7 * i + 1 + k] = l[1 + 3 * i + k]; }
    *(int32_t *)(uintptr_t)(o2 + 0x14707c) = 2; *(uint32_t *)(uintptr_t)(o2 + 0x147088) = l[0];
}
/* Start of a tactical frame (game thread): hand the finished frame to the workers and begin recording the next. */
static void tc_next_frame(int W, int H)
{
    if (!g_tc_ready) return;
    tc_wait(); TcFrame *f = g_tcf[g_tc_cur];
    if (f->W == W && f->H == H) {
        if (!f->n) tc_camera(f);                                   /* nothing in view but the sky; the projection is the last one's */
        tc_check(f);
        g_tc_job = f; g_tc_band = 0; g_tc_left = g_tc_nthr; g_tc_pending = 1; ReleaseSemaphore(g_tc_go, g_tc_nthr, NULL);
        { static uint32_t mx; if ((uint32_t)f->n > mx + mx / 4) { mx = f->n; LOG("true colour: %u triangles in a frame\n", mx); } }
        g_tc_cur ^= 1; f = g_tcf[g_tc_cur];
    }
    f->n = f->solid = 0; f->W = W; f->H = H; g_tc_frame++;
    uint32_t o2 = g_obj[1].base, ps = tc_palsum();
    if (ps != g_tc_pal_now) {
        g_tc_pal_now = ps;
        for (int i = 0; i < 256; i++) { g_tc_basepal[i][0] = *(uint8_t *)(uintptr_t)(o2 + 0x15e284 + i); g_tc_basepal[i][1] = *(uint8_t *)(uintptr_t)(o2 + 0x14c484 + i); g_tc_basepal[i][2] = *(uint8_t *)(uintptr_t)(o2 + 0x14d884 + i); }
        g_tc_havepal = 1;
    }
    #define TC_B(a) ({ int32_t q_ = *(int32_t *)(uintptr_t)(o2 + (a)); q_ < 0 ? 0u : q_ > 255 ? 255u : (uint32_t)q_; })
    g_tc_fog = TC_B(0x17048c) << 16 | TC_B(0x170494) << 8 | TC_B(0x170484);
    #undef TC_B
    if (g_opt.tc) tc_lights();
}
static void tc_clear(void) { if (g_tc_ready) { tc_wait(); memset(g_tc_show, 0, WBUF_P * WBUF_H * 4); g_tcf[0]->W = g_tcf[1]->W = 0; } }

/* How far the game has faded the palette (0..256 = not at all) since the 3D tables were made from it. */
static unsigned tc_fade(void)
{
    if (!g_tc_havepal) return 256;
    unsigned a = 0, b = 0; for (int i = 1; i < 245; i++) for (int k = 0; k < 3; k++) { a += g_pal[i][k] * 4; b += g_tc_basepal[i][k] & ~3u; }
    return !b || a >= b - b / 32 ? 256 : a * 256 / b;
}
/* Row y of the finished view as 0x00RRGGBB, every step-th pixel (16.16), n of them. Hold g_wide_lock. */
static void view_row(uint32_t *d, int y, int n, uint32_t step)
{
    const uint8_t *p0 = g_pal[0]; uint32_t bg = (p0[0] * 255 / 63) << 16 | (p0[1] * 255 / 63) << 8 | (p0[2] * 255 / 63), x = 0;
    if (g_opt.tc && g_tc_ready) {
        static unsigned fade = 256; if (y == 0) fade = tc_fade();
        const uint32_t *s = g_tc_show + (size_t)y * WBUF_P;
        for (int i = 0; i < n; i++, x += step) { uint32_t c = s[x >> 16];
            d[i] = !c ? bg : fade == 256 ? c & 0xFFFFFF : ((c & 0xFF00FF) * fade >> 8 & 0xFF00FF) | ((c & 0xFF00) * fade >> 8 & 0xFF00); }
        return;
    }
    const uint8_t *s = g_wshow + y * WBUF_P;
    for (int i = 0; i < n; i++, x += step) { const uint8_t *p = g_pal[s[x >> 16]]; d[i] = (p[0] * 255 / 63) << 16 | (p[1] * 255 / 63) << 8 | (p[2] * 255 / 63); }
}

/* Point the game's two polygon functions here. Their first 6 bytes (push ebx/esi/edi; sub esp,4) move to a trampoline. */
static void tc_install(void)
{
    static const uint8_t want[6] = { 0x53, 0x56, 0x57, 0x83, 0xEC, 0x04 }; static const uint32_t at[2] = { 0xacd70, 0xaceb8 };
    uint8_t *p[2]; for (int i = 0; i < 2; i++) { p[i] = (uint8_t *)(uintptr_t)(g_obj[0].base + at[i]); if (memcmp(p[i], want, 6)) { LOG("warning: unexpected bytes at obj1+%x; no true colour\n", at[i]); return; } }
    GetModuleFileNameA(NULL, g_tc_dir, sizeof g_tc_dir); char *sl = strrchr(g_tc_dir, '\\'); if (sl) sl[1] = 0;
    { const char *e = getenv("STTNG_HOST_LIGHT"); float *l = g_tc_light; if (e) sscanf(e, "%f,%f,%f,%f,%f,%f,%f", l, l + 1, l + 2, l + 3, l + 4, l + 5, l + 6); }   /* testing */
    tc_hd_start(); { HANDLE t = CreateThread(NULL, 0, tc_sky_thread, NULL, 0, NULL); if (t) CloseHandle(t); }
    for (int i = 0; i < 2; i++) { g_tcf[i] = calloc(1, sizeof(TcFrame)); if (!g_tcf[i]) return; }
    uint8_t *mem = calloc(1, 2 * WBUF_P * WBUF_H * 4 + 64), *tr = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!mem || !tr) { LOG("warning: no memory for the true-colour view\n"); return; }
    mem = (uint8_t *)(((uintptr_t)mem + 63) & ~(uintptr_t)63);
    g_tc_col = (uint32_t *)mem; g_tc_show = g_tc_col + WBUF_P * WBUF_H;
    for (int i = 0; i < 1024; i++) g_tc_knee[i] = i < 180 ? i : (uint8_t)(180 + 75 * (1 - exp(-(i - 180) / 75.0)));
    SYSTEM_INFO si; GetSystemInfo(&si); g_tc_nthr = (int)si.dwNumberOfProcessors - 2; if (g_tc_nthr > TC_THREADS) g_tc_nthr = TC_THREADS; if (g_tc_nthr < 1) g_tc_nthr = 1;
    g_tc_scr = VirtualAlloc(NULL, g_tc_nthr * sizeof *g_tc_scr, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); if (!g_tc_scr) { LOG("warning: no memory for the true-colour view\n"); return; }
    g_tc_go = CreateSemaphoreA(NULL, 0, 64, NULL); g_tc_done = CreateEventA(NULL, FALSE, FALSE, NULL);
    for (int i = 0; i < g_tc_nthr; i++) CloseHandle(CreateThread(NULL, 0, tc_worker, (LPVOID)(intptr_t)i, 0, NULL));
    for (int i = 0; i < 2; i++) {
        uint8_t *q = g_tc_tramp[i] = tr + 16 * i; memcpy(q, want, 6); q[6] = 0xE9; *(int32_t *)(q + 7) = (int32_t)(p[i] + 6 - (q + 11));
        p[i][0] = 0xE9; *(int32_t *)(p[i] + 1) = (int32_t)((uint8_t *)(uintptr_t)(i ? tc_hook_noz : tc_hook_z) - (p[i] + 5));
    }
    g_tc_ready = 1; LOG("true colour: 3D view hooks installed (%s, %d threads)\n", g_opt.tc ? "on" : "off", g_tc_nthr);
}
