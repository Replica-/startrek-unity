/* Shared by tcview.h (recording, threads, textures) and tcdraw.c (drawing, compiled for speed with SSE2). */
#pragma once
#include <stdint.h>
enum { TC_MAXT = 60000, TC_MIPS = 6, TC_NTEX = 512, TC_BAND = 32, TC_THREADS = 8, TC_STARS = 6000 };
typedef struct { int w, h; uint32_t *px; } TcMip;                 /* 0xAARRGGBB; A 0 = hole */
typedef struct {
    uint32_t texels, sum, palsum, used; int w, h, hd, nm; TcMip m[TC_MIPS]; char name[24]; uint8_t *orig; int soft, early; uint32_t seen;
} TcTex;
typedef struct { int32_t v[3][7]; TcTex *tex; uint32_t flat; int16_t trans; uint8_t type, noz; int16_t y0, y1; } TcTri;
typedef struct { int n, stars, W, H; struct { int16_t x, y; uint32_t c; } star[TC_STARS]; TcTri t[TC_MAXT]; } TcFrame;

enum { TC_PITCH = 2048 };                                            /* = WBUF_P */
extern uint32_t *g_tc_col, g_tc_fog; extern float *g_tc_z; extern uint8_t g_tc_knee[1024];
void tc_draw_band(const TcFrame *f, int bnd);
