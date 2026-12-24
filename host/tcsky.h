/* The sky of the true-colour tactical view: stars fixed in space, a faint band of the Milky Way and dim nebulae. Included by tcdraw.c.
 * The soft part is a cube of six pictures made once at the start (tc_sky_make, on a thread of its own); each frame it is looked up every
 * TC_SKYG pixels and spread smoothly between. The stars are points, placed to a fraction of a pixel so they glide when the ship turns.
 * It is kept dark: ships and shots must stand out. */
enum { TC_CUBE = 256, TC_SKYG = 8, TC_CAT = 15000 };
static float *g_sky_cube; static struct { float d[3], c[3], b; } *g_sky_cat; static volatile int g_sky_ready;

static uint32_t sky_rnd(uint32_t *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }
static float sky_f(uint32_t *s) { return (sky_rnd(s) >> 8) * (1.0f / 16777216.0f); }
static float sky_h(int x, int y, int z) { uint32_t h = x * 374761393u + y * 668265263u + z * 2147483647u; h = (h ^ h >> 13) * 1274126177u; h ^= h >> 16; return (h & 0xFFFF) * (1.0f / 65535.0f); }
static float sky_noise(float x, float y, float z)
{
    float fx = floorf(x), fy = floorf(y), fz = floorf(z), r = 0; int X = (int)fx, Y = (int)fy, Z = (int)fz; x -= fx; y -= fy; z -= fz;
    x = x * x * (3 - 2 * x); y = y * y * (3 - 2 * y); z = z * z * (3 - 2 * z);
    for (int i = 0; i < 8; i++) r += sky_h(X + (i & 1), Y + (i >> 1 & 1), Z + (i >> 2)) * (i & 1 ? x : 1 - x) * (i & 2 ? y : 1 - y) * (i & 4 ? z : 1 - z);
    return r;
}
static float sky_fbm(const float *d, float k, float off, int oct)
{
    float r = 0, a = 0.5f, x = d[0], y = d[1], z = d[2];
    for (int i = 0; i < oct; i++) {                                 /* turned for each octave, or the noise's grid shows as straight edges */
        float X = 0.36f * x + 0.48f * y - 0.80f * z, Y = -0.80f * x + 0.60f * y, Z = 0.48f * x + 0.64f * y + 0.60f * z; x = X; y = Y; z = Z;
        r += a * sky_noise(x * k + off, y * k - off, z * k + 2 * off); k *= 2.03f; a *= 0.5f; off += 7.3f; }
    return r;
}
static float sky_step(float a, float b, float x) { x = (x - a) / (b - a); if (x < 0) x = 0; if (x > 1) x = 1; return x * x * (3 - 2 * x); }
static const float g_sky_pole[3] = { 0.32f, 0.84f, 0.438f }, g_sky_core[3] = { 0.60f, -0.539f, 0.591f };    /* of the Milky Way: across it; its middle */
static float sky_dot(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void sky_colour(const float *d, float *o)
{
    float lat = sky_dot(d, g_sky_pole), core = 0.5f + 0.5f * sky_dot(d, g_sky_core);
    float n = sky_fbm(d, 3.1f, 11.0f, 6), n2 = sky_fbm(d, 5.7f, 37.0f, 6); lat += (n - 0.5f) * 0.22f;
    float band = expf(-lat * lat / 0.045f) * (0.35f + 0.9f * core * core) * (0.45f + 1.1f * n2);
    float dust = sky_step(0.46f, 0.66f, sky_fbm(d, 7.3f, 71.0f, 6)) * expf(-lat * lat / 0.012f); band *= 1 - 0.75f * dust;
    float w[3] = { d[0] + n * 0.9f, d[1] + n2 * 0.9f, d[2] - n * 0.7f };        /* bent, so that the clouds get wisps */
    float a = sky_step(0.44f, 0.80f, sky_fbm(w, 1.5f, 5.0f, 6)), b = sky_step(0.46f, 0.82f, sky_fbm(w, 1.7f, 53.0f, 6)); float wisp = 0.35f + 1.2f * n2;
    o[0] = 2.0f + 40 * band + 10 * a * wisp + 44 * b * wisp; o[1] = 2.6f + 35 * band + 32 * a * wisp + 15 * b * wisp; o[2] = 5.0f + 33 * band + 50 * a * wisp + 39 * b * wisp; o[3] = 0;
}
void tc_sky_make(void)
{
    float *c = malloc((size_t)6 * TC_CUBE * TC_CUBE * 16); g_sky_cat = malloc(TC_CAT * sizeof *g_sky_cat); if (!c || !g_sky_cat) return;
    for (int f = 0; f < 6; f++) for (int y = 0; y < TC_CUBE; y++) for (int x = 0; x < TC_CUBE; x++) {
        float d[3], u = 2 * (x + 0.5f) / TC_CUBE - 1, v = 2 * (y + 0.5f) / TC_CUBE - 1, l = 1 / sqrtf(1 + u * u + v * v); int ax = f >> 1;
        d[ax] = f & 1 ? -l : l; d[(ax + 1) % 3] = u * l; d[(ax + 2) % 3] = v * l; sky_colour(d, c + ((size_t)(f * TC_CUBE + y) * TC_CUBE + x) * 4);
    }
    static const float tint[6][3] = { { 0.72f, 0.82f, 1 }, { 0.86f, 0.92f, 1 }, { 1, 1, 1 }, { 1, 0.95f, 0.84f }, { 1, 0.84f, 0.64f }, { 1, 0.70f, 0.50f } };
    uint32_t s = 0x1701D;
    for (int i = 0; i < TC_CAT;) {
        float d[3], l; for (int k = 0; k < 3; k++) d[k] = 2 * sky_f(&s) - 1;
        l = sky_dot(d, d); if (l > 1 || l < 0.01f) continue;
        l = 1 / sqrtf(l); for (int k = 0; k < 3; k++) d[k] *= l;
        float lat = sky_dot(d, g_sky_pole); if (sky_f(&s) > 0.40f + 0.60f * expf(-lat * lat / 0.06f)) continue;      /* more of them along the band */
        float m = 34 / powf(sky_f(&s) + 0.004f, 0.62f); int t = (int)(sky_f(&s) * 6);                             /* many faint, few bright */
        for (int k = 0; k < 3; k++) { g_sky_cat[i].d[k] = d[k]; g_sky_cat[i].c[k] = tint[t][k]; }
        g_sky_cat[i++].b = m;
    }
    g_sky_cube = c; __sync_synchronize(); g_sky_ready = 1;
}
/* The stars in view, for one thread's bands. Space = m * (x, y, distance) of the view, so the view's x is a column of m. */
void tc_sky_stars(const TcFrame *f, TcScratch *s)
{
    s->nstar = 0; if (!g_sky_ready || !(f->fx > 1)) return;
    const float *m = f->m; float fx = f->fx, fy = f->fy;
    for (int i = 0; i < TC_CAT && s->nstar < TC_STARS; i++) {
        const float *d = g_sky_cat[i].d; float z = d[0] * m[2] + d[1] * m[5] + d[2] * m[8]; if (z < 0.2f) continue;
        float x = (d[0] * m[0] + d[1] * m[3] + d[2] * m[6]) / z * fx + f->cx, y = (d[0] * m[1] + d[1] * m[4] + d[2] * m[7]) / z * fy + f->cy;
        if (x < -12 || y < -12 || x > f->W + 12 || y > f->H + 12) continue;
        s->star[s->nstar].x = x; s->star[s->nstar].y = y; s->star[s->nstar++].i = i;
    }
}
static __m128 sky_at(const float *d)
{
    float a[3] = { fabsf(d[0]), fabsf(d[1]), fabsf(d[2]) }; int ax = a[0] >= a[1] && a[0] >= a[2] ? 0 : a[1] >= a[2] ? 1 : 2; float l = 1 / (a[ax] + 1e-9f);
    float u = (d[(ax + 1) % 3] * l + 1) * (TC_CUBE / 2) - 0.5f, v = (d[(ax + 2) % 3] * l + 1) * (TC_CUBE / 2) - 0.5f;
    if (u < 0) u = 0; if (v < 0) v = 0; if (u > TC_CUBE - 1.001f) u = TC_CUBE - 1.001f; if (v > TC_CUBE - 1.001f) v = TC_CUBE - 1.001f;
    int x = (int)u, y = (int)v; u -= x; v -= y; const float *p = g_sky_cube + ((size_t)((ax * 2 + (d[ax] < 0)) * TC_CUBE + y) * TC_CUBE + x) * 4, *q = p + TC_CUBE * 4;
    __m128 t = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(p), _mm_set1_ps(1 - u)), _mm_mul_ps(_mm_loadu_ps(p + 4), _mm_set1_ps(u)));
    __m128 b = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(q), _mm_set1_ps(1 - u)), _mm_mul_ps(_mm_loadu_ps(q + 4), _mm_set1_ps(u)));
    return _mm_add_ps(_mm_mul_ps(t, _mm_set1_ps(1 - v)), _mm_mul_ps(b, _mm_set1_ps(v)));
}
/* Rows [r0, r1) of the view into g_tc_col. */
static void tc_sky_band(const TcFrame *f, int r0, int r1, TcScratch *s)
{
    if (!g_sky_ready || !(f->fx > 1)) { for (int y = r0; y < r1; y++) for (int x = 0; x < f->W; x++) g_tc_col[(size_t)y * TC_PITCH + x] = 0xFF000000u; return; }
    static const uint8_t bay[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };    /* so that dark gradients show no steps */
    const float *m = f->m; float ix = 1 / (float)f->fx, iy = 1 / (float)f->fy; enum { N = TC_PITCH / TC_SKYG + 2 }; float g[2][N][4]; int have = -1;
    for (int y = r0; y < r1; y++) {
        int gy = y / TC_SKYG; float ty = (y - gy * TC_SKYG) * (1.0f / TC_SKYG); __m128 vy = _mm_set1_ps(ty), wy = _mm_set1_ps(1 - ty);
        if (gy != have) {
            for (int k = 0; k < 2; k++) for (int i = 0; i <= f->W / TC_SKYG + 1; i++) {
                float vx = (i * TC_SKYG - f->cx) * ix, vyy = ((gy + k) * TC_SKYG - f->cy) * iy, d[3]; for (int a = 0; a < 3; a++) d[a] = m[3 * a] * vx + m[3 * a + 1] * vyy + m[3 * a + 2];
                _mm_storeu_ps(g[k][i], sky_at(d)); }
            have = gy;
        }
        uint32_t *o = g_tc_col + (size_t)y * TC_PITCH;
        for (int i = 0; i * TC_SKYG < f->W; i++) {
            __m128 a = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(g[0][i]), wy), _mm_mul_ps(_mm_loadu_ps(g[1][i]), vy)), b = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(g[0][i + 1]), wy), _mm_mul_ps(_mm_loadu_ps(g[1][i + 1]), vy));
            __m128 st = _mm_mul_ps(_mm_sub_ps(b, a), _mm_set1_ps(1.0f / TC_SKYG));
            for (int x = i * TC_SKYG, e = x + TC_SKYG < f->W ? x + TC_SKYG : f->W; x < e; x++, a = _mm_add_ps(a, st)) {
                __m128i c = _mm_cvttps_epi32(_mm_add_ps(a, _mm_set1_ps((bay[y & 3][x & 3] + 0.5f) * (1 / 16.0f)))); c = _mm_shuffle_epi32(c, _MM_SHUFFLE(3, 0, 1, 2));   /* r g b -> b g r */
                c = _mm_packs_epi32(c, c); c = _mm_packus_epi16(c, c); o[x] = (uint32_t)_mm_cvtsi128_si32(c) | 0xFF000000u; }
        }
    }
    for (int i = 0; i < s->nstar; i++) {
        float X = s->star[i].x, Y = s->star[i].y, b = g_sky_cat[s->star[i].i].b; const float *c = g_sky_cat[s->star[i].i].c; int big = b > 230, R = big ? 11 : 3;
        int y0 = (int)ceilf(Y - R), y1 = (int)floorf(Y + R), x0 = (int)ceilf(X - R), x1 = (int)floorf(X + R); if (y0 < r0) y0 = r0; if (y1 >= r1) y1 = r1 - 1; if (x0 < 0) x0 = 0; if (x1 >= f->W) x1 = f->W - 1;
        for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
            float r2 = (x - X) * (x - X) + (y - Y) * (y - Y), core = b * expf(-r2 * (big ? 0.42f : 0.62f)), v = core;
            if (big) { float e = 1 - r2 * (1.0f / 121); if (e > 0) v += (b - 200) * 0.16f * e * e / (1 + 0.35f * r2) + (b - 200) * 0.03f * e * e; }     /* a soft halo */
            if (v < 0.7f) continue;
            uint32_t *o = g_tc_col + (size_t)y * TC_PITCH + x, p = *o, q = 0xFF000000u; float wh = core > 200 ? (core - 200) * 0.5f : 0;                /* the brightest go white in the middle */
            for (int k = 0; k < 3; k++) { int n = (int)((p >> (16 - 8 * k) & 255) + v * c[k] + wh); q |= (uint32_t)(n > 255 ? 255 : n) << (16 - 8 * k); }
            *o = q;
        }
    }
}
