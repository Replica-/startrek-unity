/* Triangle drawing of the true-colour tactical view (see tcview.h). A file of its own because it needs other compiler options. */
#include <emmintrin.h>
#include <math.h>
#include <string.h>
#include "tcdraw.h"

static inline __m128 tc_unpack(uint32_t c) { __m128i z = _mm_setzero_si128(); return _mm_cvtepi32_ps(_mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(c), z), z)); }

/* One triangle, rows [r0, r1). Same pixels as the game's: rows [top, bottom), x from the truncated 16.16 edges, [left, right). */
static void tc_tri(const TcFrame *f, const TcTri *q, int r0, int r1)
{
    const int32_t *a = q->v[0], *b = q->v[1], *c = q->v[2], *t_;
    if (b[1] < a[1]) { t_ = a; a = b; b = t_; }
    if (c[1] < a[1]) { t_ = a; a = c; c = t_; }
    if (c[1] < b[1]) { t_ = b; b = c; c = t_; }
    float x0 = a[0], y0 = a[1], X1 = b[0] - x0, Y1 = b[1] - y0, X2 = c[0] - x0, Y2 = c[1] - y0, det = X1 * Y2 - X2 * Y1;
    if (det == 0) return;
    float id = 1.0f / det; int64_t lsl = ((int64_t)(c[0] - a[0]) << 16) / (c[1] - a[1]);
    int64_t s1 = b[1] > a[1] ? ((int64_t)(b[0] - a[0]) << 16) / (b[1] - a[1]) : 0, s2 = c[1] > b[1] ? ((int64_t)(c[0] - b[0]) << 16) / (c[1] - b[1]) : 0;
    /* planes: z, then blend, light, u, v times z (perspective) */
    float P0[5], PX[5], PY[5]; const TcTex *t = q->tex; int ty = q->type;
    float za = a[2], zb = b[2], zc = c[2]; if (za < 1) za = 1; if (zb < 1) zb = 1; if (zc < 1) zc = 1;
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
    int ys = q->y0 > r0 ? q->y0 : r0, ye = q->y1 < r1 ? q->y1 : r1, W = f->W;
    for (int y = ys; y < ye; y++) {
        int64_t xl = ((int64_t)a[0] << 16) + (y - a[1]) * lsl;
        int64_t xs = y < b[1] ? ((int64_t)a[0] << 16) + (y - a[1]) * s1 : ((int64_t)b[0] << 16) + (y - b[1]) * s2;
        int L = (int)((xl < xs ? xl : xs) >> 16), R = (int)((xl < xs ? xs : xl) >> 16); if (L < 0) L = 0; if (R > W) R = W;
        if (L >= R) continue;
        float fx = L - x0, fy = y - y0, z = P0[0] + PX[0] * fx + PY[0] * fy, s = P0[1] + PX[1] * fx + PY[1] * fy, i = P0[2] + PX[2] * fx + PY[2] * fy,
              u = P0[3] + PX[3] * fx + PY[3] * fy, v = P0[4] + PX[4] * fx + PY[4] * fy;
        uint32_t *d = g_tc_col + (size_t)y * TC_PITCH + L; float *zb_ = g_tc_z + (size_t)y * TC_PITCH + L;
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
                float ch[4] __attribute__((aligned(16))); col = _mm_mul_ps(col, _mm_set1_ps(I)); _mm_store_ps(ch, col);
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
void tc_draw_band(const TcFrame *f, int bnd)
{
    int r0 = bnd * TC_BAND, r1 = r0 + TC_BAND; if (r1 > f->H) r1 = f->H;
    for (int y = r0; y < r1; y++) { memset(g_tc_col + (size_t)y * TC_PITCH, 0, f->W * 4); memset(g_tc_z + (size_t)y * TC_PITCH, 0, f->W * 4); }
    for (int i = 0; i < f->stars; i++) if (f->star[i].y >= r0 && f->star[i].y < r1) g_tc_col[f->star[i].y * TC_PITCH + f->star[i].x] = f->star[i].c;
    for (int i = 0; i < f->n; i++) if (f->t[i].y0 < r1 && f->t[i].y1 > r0) tc_tri(f, &f->t[i], r0, r1);
}
