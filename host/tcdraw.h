/* Shared by tcview.h (recording, threads, textures) and tcdraw.c (drawing, compiled for speed with SSE2). */
#pragma once
#include <stdint.h>
enum { TC_MAXT = 60000, TC_MIPS = 6, TC_NTEX = 512, TC_BAND = 32, TC_THREADS = 8, TC_STARS = 6000 };
typedef struct { int w, h; uint32_t *px; } TcMip;                 /* 0xAARRGGBB; A 0 = hole */
typedef struct {
    uint32_t texels, sum, palsum, used; int w, h, hd, nm; TcMip m[TC_MIPS]; char name[24]; uint8_t *orig; int soft, early, glow; uint32_t seen;
} TcTex;
/* p: the corners in front of the camera (bits of floats: x, y, distance), when exact; v has them rounded to whole pixels */
typedef struct { int32_t v[3][7]; uint32_t p[3][3]; TcTex *tex; uint32_t flat; int16_t trans; uint8_t type, noz, exact; int16_t x0, x1, y0, y1; } TcTri;
typedef struct { int n, W, H, solid, cx, cy; double fx, fy, zk; float m[9];   /* solid: triangles up to the last opaque one; the projection; the camera (space = m * view) */
    TcTri t[TC_MAXT]; } TcFrame;

enum { TC_PITCH = 2048 };                                            /* = WBUF_P */
/* Each band is drawn TC_AA times as fine in both directions, with a few rows more above and below, in its thread's own buffer. */
enum { TC_AA = 2, TC_GAP = 4, TC_SROWS = TC_BAND * TC_AA + 2 * TC_GAP, TC_SPITCH = TC_PITCH * TC_AA };
typedef struct { uint32_t col[TC_SROWS * TC_SPITCH]; float z[TC_SROWS * TC_SPITCH]; int nstar; struct { float x, y; int i; } star[TC_STARS]; } TcScratch;
extern uint32_t *g_tc_col, g_tc_fog; extern uint8_t g_tc_knee[1024];
void tc_draw_band(const TcFrame *f, int bnd, TcScratch *s);
void tc_sky_make(void); void tc_sky_stars(const TcFrame *f, TcScratch *s);        /* tcsky.h */
