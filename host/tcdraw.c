/* Triangle drawing of the true-colour tactical view (see tcview.h). A file of its own because it needs other compiler options. */
#include <emmintrin.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include "tcdraw.h"
#include "tcsky.h"

static inline __m128 tc_unpack(uint32_t c) { __m128i z = _mm_setzero_si128(); return _mm_cvtepi32_ps(_mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(c), z), z)); }

/* One triangle into the band's buffer, whose first row is r0 of the finer picture. Corners are not rounded to pixels (the game does
 * that, and then every corner of a slowly moving ship jumps by itself), and neither is the depth. Neighbours share their edge exactly:
 * pixels whose centre is in [left, right) and [top, bottom), each edge worked out from its upper corner down. */
static void tc_tri(const TcFrame *f, const TcTri *q, int r0, TcScratch *sc_)
{
    double vx[3], vy[3]; float vz[3]; int o[3] = { 0, 1, 2 };
    for (int i = 0; i < 3; i++) {
        double x = q->v[i][0], y = q->v[i][1], z = q->v[i][2];
        if (q->exact) { float p[3]; memcpy(p, q->p[i], sizeof p); double iz = 1.0 / p[2]; x = p[0] * f->fx * iz + f->cx; y = p[1] * f->fy * iz + f->cy; z = f->zk * iz; }
        vx[i] = x * TC_AA + (TC_AA - 1) * 0.5; vy[i] = y * TC_AA + (TC_AA - 1) * 0.5; vz[i] = z < 1 ? 1 : (float)z;
    }
    #define TC_SW(i, j) if (vy[o[j]] < vy[o[i]]) { int t_ = o[i]; o[i] = o[j]; o[j] = t_; }
    TC_SW(0, 1) TC_SW(0, 2) TC_SW(1, 2)
    #undef TC_SW
    const int32_t *a = q->v[o[0]], *b = q->v[o[1]], *c = q->v[o[2]];
    double ax = vx[o[0]], ay = vy[o[0]], bx = vx[o[1]], by = vy[o[1]], cx = vx[o[2]], cy = vy[o[2]];
    int ys = (int)ceil(ay), ye = (int)ceil(cy); if (ys < r0) ys = r0; if (ye > r0 + TC_SROWS) ye = r0 + TC_SROWS; if (ye > f->H * TC_AA) ye = f->H * TC_AA; if (ys < 0) ys = 0;
    if (ys >= ye) return;
    float X1 = bx - ax, Y1 = by - ay, X2 = cx - ax, Y2 = cy - ay, det = X1 * Y2 - X2 * Y1;
    if (fabsf(det) < 1e-6f) return;
    float id = 1.0f / det; double sl = (cx - ax) / (cy - ay), s1 = by > ay ? (bx - ax) / (by - ay) : 0, s2 = cy > by ? (cx - bx) / (cy - by) : 0;
    /* planes: z, then blend, light, u, v times z (perspective) */
    float P0[5], PX[5], PY[5]; const TcTex *t = q->tex; int ty = q->type;
    float za = vz[o[0]], zb = vz[o[1]], zc = vz[o[2]];
    for (int k = 0; k < 5; k++) {
        float sc = 1 / 65536.0f, A, B, C;
        if (k == 0) { A = za; B = zb; C = zc; } else { A = a[k + 2] * sc * za; B = b[k + 2] * sc * zb; C = c[k + 2] * sc * zc; }
        PX[k] = ((B - A) * Y2 - (C - A) * Y1) * id; PY[k] = ((C - A) * X1 - (B - A) * X2) * id; P0[k] = A;
    }
    int light = ty == 1 || ty == 2 || ty == 3 || ty == 5 || ty == 6 || ty == 7, blend = ty == 1 || ty == 2 || ty == 3 || ty == 8 || ty == 9;
    int key = ty == 2 || ty == 6 || ty == 9 || ty == 11;
    const TcMip *m = NULL; float su = 0, sv = 0, ou = 0, ov = 0; int mw = 0, mh = 0; __m128 fcol = tc_unpack(q->flat | 0xFF000000u);
    if (t) {
        float ua = a[5] / 65536.0f, va = a[6] / 65536.0f, du1 = b[5] / 65536.0f - ua, dv1 = b[6] / 65536.0f - va, du2 = c[5] / 65536.0f - ua, dv2 = c[6] / 65536.0f - va;
        float dens = fabsf((du1 * dv2 - du2 * dv1) * id) * ((float)t->m[0].w / t->w) * ((float)t->m[0].h / t->h);   /* texels per pixel */
        int lv = 0; while (dens > 2.0f && lv + 1 < t->nm) { dens *= 0.25f; lv++; }
        m = &t->m[lv]; mw = m->w; mh = m->h; su = (float)mw / t->w; sv = (float)mh / t->h; ou = 0.5f * su - 0.5f; ov = 0.5f * sv - 0.5f;
    }
    float alpha = (float)(64 - (q->trans >> 8)) / 64.0f; __m128 fog = tc_unpack(g_tc_fog | 0xFF000000u);
    int W = f->W * TC_AA;
    for (int y = ys; y < ye; y++) {
        double xl = ax + (y - ay) * sl, xs = y < by ? ax + (y - ay) * s1 : bx + (y - by) * s2, lo = xl < xs ? xl : xs, hi = xl < xs ? xs : xl;
        if (hi <= 0 || lo >= W) continue;
        int L = lo <= 0 ? 0 : (int)ceil(lo), R = hi >= W ? W : (int)ceil(hi);
        if (L >= R) continue;
        float fx = L - ax, fy = y - ay, z = P0[0] + PX[0] * fx + PY[0] * fy, s = P0[1] + PX[1] * fx + PY[1] * fy, i = P0[2] + PX[2] * fx + PY[2] * fy,
              u = P0[3] + PX[3] * fx + PY[3] * fy, v = P0[4] + PX[4] * fx + PY[4] * fy;
        size_t at = (size_t)(y - r0) * TC_SPITCH + L; uint32_t *d = sc_->col + at; float *zb_ = sc_->z + at;
        for (int x = L; x < R; x++, d++, zb_++, z += PX[0], s += PX[1], i += PX[2], u += PX[3], v += PX[4]) {
            if (!q->noz && z <= *zb_) continue;
            float w = 1.0f / z, cov = 1.0f; __m128 col;
            if (m) {
                float U = u * w * su + ou, V = v * w * sv + ov;
                if (U < 0) U = 0; if (V < 0) V = 0; if (U > mw - 1) U = mw - 1; if (V > mh - 1) V = mh - 1;
                int iu = (int)U, iv = (int)V, iu1 = iu + 1 < mw ? iu + 1 : iu; const uint32_t *p = m->px + (size_t)iv * mw, *p2 = iv + 1 < mh ? p + mw : p;
                __m128i zr = _mm_setzero_si128(); int wu = (int)((U - iu) * 128), wv = (int)((V - iv) * 128);
                __m128i top = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128(p[iu]), _mm_cvtsi32_si128(p[iu1])), zr);
                __m128i bot = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128(p2[iu]), _mm_cvtsi32_si128(p2[iu1])), zr);
                __m128i mv = _mm_add_epi16(_mm_mullo_epi16(top, _mm_set1_epi16(128 - wv)), _mm_mullo_epi16(bot, _mm_set1_epi16(wv)));   /* x128, fits 16 bits unsigned */
                __m128i lo = _mm_unpacklo_epi16(mv, zr), hi = _mm_unpackhi_epi16(mv, zr);
                col = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(lo), _mm_set1_ps(128 - wu)), _mm_mul_ps(_mm_cvtepi32_ps(hi), _mm_set1_ps(wu))), _mm_set1_ps(1 / 16384.0f));
                if (key) {
                    cov = _mm_cvtss_f32(_mm_shuffle_ps(col, col, 0xFF)) * (1 / 255.0f);
                    if (cov < (alpha < 1.0f || t->soft ? 0.03f : 0.5f)) continue;
                    col = _mm_mul_ps(col, _mm_set1_ps(1.0f / cov)); if (alpha >= 1.0f && !t->soft) cov = 1.0f;
                }
            } else col = fcol;
            if (light) {
                float I = i * w; if (I < 0) I = 0; if (I > 2) I = 2;
                float ch[4] __attribute__((aligned(16)));
                if (t && t->glow && I < 1.25f) {                    /* the Enterprise's coloured parts (engines, lit windows) shine by themselves */
                    _mm_store_ps(ch, col); float hi = ch[0] > ch[1] ? ch[0] : ch[1], lo = ch[0] < ch[1] ? ch[0] : ch[1]; if (ch[2] > hi) hi = ch[2]; if (ch[2] < lo) lo = ch[2];
                    float g = (hi - lo - 45.0f) * (1 / 50.0f); if (g > 0) { if (g > 1) g = 1; I += (1.25f - I) * g; }
                }
                 col = _mm_mul_ps(col, _mm_set1_ps(I)); _mm_store_ps(ch, col);
                float mx = ch[0] > ch[1] ? ch[0] : ch[1]; if (ch[2] > mx) mx = ch[2];
                if (mx > 180.0f) { int k = (int)mx; if (k > 1023) k = 1023; col = _mm_mul_ps(col, _mm_set1_ps(g_tc_knee[k] / mx)); }   /* bright: roll off, keep the hue */
            }
            if (blend) { float S = s * w; if (S > 0) { if (S > 1) S = 1; col = _mm_add_ps(col, _mm_mul_ps(_mm_sub_ps(fog, col), _mm_set1_ps(S))); } }
            float A = alpha * cov;
            if (A < 1.0f) { __m128 old = tc_unpack(*d); col = _mm_add_ps(old, _mm_mul_ps(_mm_sub_ps(col, old), _mm_set1_ps(A))); }
            __m128i ic = _mm_cvtps_epi32(col); ic = _mm_packs_epi32(ic, ic); ic = _mm_packus_epi16(ic, ic);
            *d = (uint32_t)_mm_cvtsi128_si32(ic) | 0xFF000000u; if (!q->noz && cov >= 0.5f) *zb_ = z;
        }
    }
}
/* Hairline gaps between the parts of a ship (their edges do not quite meet) would show space through the hull: empty pixels with the
 * same surface close by on both sides, at most TC_GAP wide, get its colour. Columns [x0, x1) of the band's buffer. */
static inline uint32_t tc_mix(uint32_t a, uint32_t b) { return ((a >> 1) & 0x7F7F7F) + ((b >> 1) & 0x7F7F7F) + (a & b & 0x010101) + 0xFF000000u; }
static void tc_close_gaps(TcScratch *s, int x0, int x1)
{
    for (int y = 0; y < TC_SROWS; y++) {
        uint32_t *c = s->col + (size_t)y * TC_SPITCH; float *z = s->z + (size_t)y * TC_SPITCH; int last = -100;
        for (int x = x0; x < x1; x++) {
            if (z[x] <= 0) continue;
            if (x - last > 1 && x - last <= TC_GAP + 1) {
                float a = z[last], b = z[x], lo = a < b ? a : b, hi = a < b ? b : a;
                if (lo > hi * 0.93f) { uint32_t m = tc_mix(c[last], c[x]); for (int k = last + 1; k < x; k++) { c[k] = m; z[k] = lo; } }
            }
            last = x;
        }
    }
    for (int y = TC_GAP; y < TC_SROWS - TC_GAP; y++) {              /* up and down; marked by a negative depth until all are done */
        uint32_t *c = s->col + (size_t)y * TC_SPITCH; float *z = s->z + (size_t)y * TC_SPITCH;
        for (int x = x0; x < x1; x++) {
            if (z[x] != 0) continue;
            int u = 1, d = 1; while (u <= TC_GAP && z[x - u * TC_SPITCH] <= 0) u++;
            if (u > TC_GAP) continue;
            while (u + d <= TC_GAP + 1 && z[x + d * TC_SPITCH] <= 0) d++;
            if (u + d > TC_GAP + 1) continue;
            float a = z[x - u * TC_SPITCH], b = z[x + d * TC_SPITCH], lo = a < b ? a : b, hi = a < b ? b : a;
            if (lo > hi * 0.93f) { c[x] = tc_mix(c[x - u * TC_SPITCH], c[x + d * TC_SPITCH]); z[x] = -lo; }
        }
    }
    for (int y = TC_GAP; y < TC_SROWS - TC_GAP; y++) { float *z = s->z + (size_t)y * TC_SPITCH; for (int x = x0; x < x1; x++) z[x] = fabsf(z[x]); }
}
void tc_draw_band(const TcFrame *f, int bnd, TcScratch *s)
{
    int r0 = bnd * TC_BAND, r1 = r0 + TC_BAND, x0 = f->W, x1 = 0; if (r1 > f->H) r1 = f->H;
    int g = TC_GAP / TC_AA + 1, top = r0 * TC_AA - TC_GAP;
    #define TC_IN(q) ((q)->y0 <= r1 + g && (q)->y1 >= r0 - g)
    for (int i = 0; i < f->n; i++) if (TC_IN(&f->t[i])) { if (f->t[i].x0 - 1 < x0) x0 = f->t[i].x0 - 1; if (f->t[i].x1 + 2 > x1) x1 = f->t[i].x1 + 2; }
    if (x0 < 0) x0 = 0; if (x1 > f->W) x1 = f->W;
    tc_sky_band(f, r0, r1, s);
    if (x0 < x1) {
        int X0 = x0 * TC_AA, n = (x1 - x0) * TC_AA;
        for (int y = 0; y < TC_SROWS; y++) {                        /* the sky behind it all; without a depth, that is: empty */
            int Y = r0 + (y - TC_GAP) / TC_AA; uint32_t *d = s->col + (size_t)y * TC_SPITCH + X0;
            if (y >= TC_GAP && Y < r1) { const uint32_t *p = g_tc_col + (size_t)Y * TC_PITCH + x0; for (int x = 0; x < n; x++) d[x] = p[x / TC_AA]; } else memset(d, 0, n * 4);
            memset(s->z + (size_t)y * TC_SPITCH + X0, 0, n * 4); }
        for (int i = 0; i < f->n; i++) { if (i == f->solid) tc_close_gaps(s, X0, X0 + n); if (TC_IN(&f->t[i])) tc_tri(f, &f->t[i], top, s); }
        if (f->solid >= f->n) tc_close_gaps(s, X0, X0 + n);
        for (int y = r0; y < r1; y++) {                             /* down to the view's size: the mean of TC_AA x TC_AA */
            uint32_t *d = g_tc_col + (size_t)y * TC_PITCH; const uint32_t *p = s->col + (size_t)(y * TC_AA - top) * TC_SPITCH;
            for (int x = x0; x < x1; x++) {
                uint32_t rb = 0, gr = 0;
                for (int j = 0; j < TC_AA; j++) for (int i = 0; i < TC_AA; i++) { uint32_t c = p[j * TC_SPITCH + x * TC_AA + i]; rb += c & 0xFF00FF; gr += c & 0xFF00; }
                d[x] = 0xFF000000u | (rb / (TC_AA * TC_AA) & 0xFF00FF) | (gr / (TC_AA * TC_AA) & 0xFF00);
            }
        }
    }
    #undef TC_IN
}
