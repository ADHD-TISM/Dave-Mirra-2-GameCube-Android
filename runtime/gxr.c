/* GX renderer on OpenGL 3.3.

   - Vertices are decoded from the stream (direct or indexed arrays) on the CPU. The XF work
     (position/normal matrices, projection, the two lighting channels, texgen) runs in the
     vertex shader (VS_GPU); decode_gpu reads the stream for it. --cpu-tl keeps the older CPU path
     (decode_vertices) for comparison; --vtx-check runs both decoders and compares their output.
   - The EFB is an FBO at SCALE x 640x528 (RGBA8 + depth24), stored top row first: clip y is
     negated so FBO row 0 is the top line, and every texture here is top row first too.
   - TEV runs in generated fragment shaders, cached by a key of the TEV state.
   - Textures are decoded from RAM (all GX formats, TLUTs from TMEM) into a cache checked
     once per frame by a hash of their bytes. EFB copies to texture stay GL textures keyed by
     their destination address; an XFB copy is presented.
   Not done yet: indirect textures, fog, Z textures, EFB copies written back to RAM, mipmaps. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "gl.h"

extern uint32_t cp_reg[256], bp_reg[256], xf_mem[0x1000], xf_reg[0x100];

int gxr_scale = 2;          /* internal resolution: --scale 1-4, fixed before the EFB is made */
#define SCALE gxr_scale
#define EFB_W 640
#define EFB_H 528

static uint32_t creg[4][2], kreg[4][2];    /* TEV colour registers and konst colours: [i][0] RA, [1] BG */
static uint8_t tmem[0x100000];
static unsigned frame_no;
int debug_colors;
uint64_t gxr_draws, gxr_frames;

static GLuint efb_fbo, efb_color, efb_depth, vao;

/* ---------------------------------------------------------------- vertices */
typedef struct { float pos[4], c0[4], c1[4], tc[8][3]; } FV;         /* one decoded vertex */
/* As sent to the GPU: only the texture coordinates in use (stride GV_STRIDE), 8-bit colours. */
typedef struct { float pos[4]; uint8_t c0[4], c1[4]; float tc[8][3]; } GV;
#define GV_STRIDE(ntex) (offsetof(GV, tc) + 12 * (size_t)(ntex))
static uint8_t *verts; static size_t verts_cap;
static inline uint8_t u8c(float f) { return (uint8_t)(f <= 0 ? 0 : f >= 1 ? 255 : (int)(f * 255.f + 0.5f)); }
static uint16_t *idx; static int idx_cap;

static inline float xff(uint32_t a) { float f; uint32_t u = xf_mem[a & 0xFFF]; memcpy(&f, &u, 4); return f; }
static inline float xrf(uint32_t r) { float f; uint32_t u = xf_reg[r & 0xFF]; memcpy(&f, &u, 4); return f; }
static inline uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static inline uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static const uint8_t *ram(uint32_t a) { return MEM1 + (a & 0x01FFFFFF); }

static float rdc(const uint8_t **pp, int fmt, float scale) {
    const uint8_t *p = *pp; float v;
    switch (fmt) {
    case 0: v = p[0]; *pp += 1; break;
    case 1: v = (int8_t)p[0]; *pp += 1; break;
    case 2: v = (float)be16(p); *pp += 2; break;
    case 3: v = (int16_t)be16(p); *pp += 2; break;
    default: { uint32_t u = be32(p); memcpy(&v, &u, 4); *pp += 4; return v; }
    }
    return v * scale;
}

static void rdcolor(const uint8_t **pp, int fmt, float *c) {
    const uint8_t *p = *pp; uint32_t v;
    switch (fmt) {
    case 0: v = be16(p); *pp += 2;   /* RGB565 */
        c[0] = ((v >> 11) & 31) / 31.f; c[1] = ((v >> 5) & 63) / 63.f; c[2] = (v & 31) / 31.f; c[3] = 1; return;
    case 1: c[0] = p[0] / 255.f; c[1] = p[1] / 255.f; c[2] = p[2] / 255.f; c[3] = 1; *pp += 3; return;
    case 2: c[0] = p[0] / 255.f; c[1] = p[1] / 255.f; c[2] = p[2] / 255.f; c[3] = 1; *pp += 4; return;
    case 3: v = be16(p); *pp += 2;   /* RGBA4444 */
        c[0] = ((v >> 12) & 15) / 15.f; c[1] = ((v >> 8) & 15) / 15.f; c[2] = ((v >> 4) & 15) / 15.f; c[3] = (v & 15) / 15.f; return;
    case 4: v = (uint32_t)p[0] << 16 | p[1] << 8 | p[2]; *pp += 3;   /* RGBA6666 */
        c[0] = ((v >> 18) & 63) / 63.f; c[1] = ((v >> 12) & 63) / 63.f; c[2] = ((v >> 6) & 63) / 63.f; c[3] = (v & 63) / 63.f; return;
    default: c[0] = p[0] / 255.f; c[1] = p[1] / 255.f; c[2] = p[2] / 255.f; c[3] = p[3] / 255.f; *pp += 4; return;
    }
}

/* Where attribute data comes from: the stream (direct) or RAM (indexed, array n). */
static const uint8_t *attr_src(const uint8_t **pp, int mode, int arr) {
    if (mode == 1) return NULL;
    uint32_t i;
    if (mode == 2) { i = **pp; *pp += 1; }
    else { i = be16(*pp); *pp += 2; }
    return ram(cp_reg[0xA0 + arr] + i * (cp_reg[0xB0 + arr] & 0xFF));
}

static void unpack_rgba(uint32_t v, float *c) {
    c[0] = (v >> 24) / 255.f; c[1] = ((v >> 16) & 255) / 255.f; c[2] = ((v >> 8) & 255) / 255.f; c[3] = (v & 255) / 255.f;
}

/* The 8 lights as floats, loaded once per draw (XF memory 0x600 + 0x10 * n). */
static struct { float c[4], p[3], d[3], a[3], k[3]; } LT[8];
static void load_lights(void) {
    for (int l = 0; l < 8; l++) {
        uint32_t b = 0x600 + 0x10 * l;
        unpack_rgba(xf_mem[b + 3], LT[l].c);
        for (int i = 0; i < 3; i++) {
            LT[l].a[i] = xff(b + 4 + i); LT[l].k[i] = xff(b + 7 + i);
            LT[l].p[i] = xff(b + 10 + i); LT[l].d[i] = xff(b + 13 + i);
        }
    }
}

/* One lighting channel component set (rgb or alpha) per GX rules. */
static void light_chan(uint32_t ctrl, const float *vcol, uint32_t matreg, uint32_t ambreg,
                       const float *vpos, const float *nrm, int alpha, float *out) {
    float mat[4], amb[4], acc[4];
    if (ctrl & 1) memcpy(mat, vcol, 16); else unpack_rgba(matreg, mat);
    if (!(ctrl & 2)) { memcpy(out, mat, 16); return; }
    if (ctrl & 0x40) memcpy(amb, vcol, 16); else unpack_rgba(ambreg, amb);
    memcpy(acc, amb, 16);
    uint32_t mask = ((ctrl >> 2) & 15) | (((ctrl >> 11) & 15) << 4);
    int diff = (ctrl >> 7) & 3, atten = (ctrl >> 9) & 1, spot = (ctrl >> 10) & 1;
    for (int l = 0; l < 8; l++) {
        if (!(mask & (1u << l))) continue;
        const float *lc = LT[l].c, *lp = LT[l].p, *ld = LT[l].d;
        float dir[3] = {lp[0] - vpos[0], lp[1] - vpos[1], lp[2] - vpos[2]};
        float dist2 = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2], dist = sqrtf(dist2);
        float inv = dist > 0 ? 1.f / dist : 0;
        float dn[3] = {dir[0] * inv, dir[1] * inv, dir[2] * inv};
        float att = 1;
        if (atten) {
            float a0 = LT[l].a[0], a1 = LT[l].a[1], a2 = LT[l].a[2], k0 = LT[l].k[0], k1 = LT[l].k[1], k2 = LT[l].k[2];
            float cosv, d;
            if (spot) { cosv = fmaxf(0, dn[0] * ld[0] + dn[1] * ld[1] + dn[2] * ld[2]); d = dist; }
            else {   /* specular: angle between normal and the half-angle stored in the direction */
                float hl = sqrtf(ld[0] * ld[0] + ld[1] * ld[1] + ld[2] * ld[2]);
                cosv = hl > 0 ? fmaxf(0, (nrm[0] * ld[0] + nrm[1] * ld[1] + nrm[2] * ld[2]) / hl) : 0;
                d = cosv;
                memcpy(dn, lp, sizeof dn);   /* specular lights use the position as the direction */
                float pl = sqrtf(dn[0] * dn[0] + dn[1] * dn[1] + dn[2] * dn[2]);
                if (pl > 0) { dn[0] /= pl; dn[1] /= pl; dn[2] /= pl; }
            }
            float den = k0 + k1 * d + k2 * d * d;
            att = fmaxf(0, a0 + a1 * cosv + a2 * cosv * cosv) / (den != 0 ? den : 1);
        }
        float nd = nrm[0] * dn[0] + nrm[1] * dn[1] + nrm[2] * dn[2];
        float df = diff == 0 ? 1 : diff == 1 ? nd : fmaxf(0, nd);
        for (int k = 0; k < 4; k++) acc[k] += att * df * lc[k];
    }
    for (int k = 0; k < 4; k++) out[k] = mat[k] * fminf(1, fmaxf(0, acc[k]));
    (void)alpha;
}

/* ---------------------------------------------------------------- GPU transform and lighting
   Default path (--cpu-tl keeps the CPU path): vertices keep their model-space position, normal
   and vertex colours, and the vertex shader (VS_GPU) does the XF work. The XF state that a
   batch's draws need goes into a per-batch constant stream, uploaded as a uniform buffer:
   matrix snapshots keyed by matrix index (sent again only after the game rewrites them), one
   record per change of the per-draw XF registers, one light block per change of the lights.
   Each vertex carries its record and matrix slots (as floats: exact below 2^24). */
int gxr_cpu_tl;
typedef struct { float pos[4], nrm[4]; uint8_t c0[4], c1[4]; float tc[8][4]; } GG;   /* pos.w, nrm.w, tc.w: slots */
#define GG_STRIDE(ntex) (offsetof(GG, tc) + 16 * (size_t)(ntex))
#define CST_MAX 4096
#define CST_DRAW_WORST (64 * 6 + 64 * 3 + 12 + 40)   /* every matrix, post matrix, a record, lights */
static int cst_cap = 1024;   /* vec4s in the uniform block, from GL_MAX_UNIFORM_BLOCK_SIZE */
static float cst[CST_MAX][4]; static int cst_n;
static unsigned epoch = 1;   /* batch number: a slot from another batch is stale; 0 = invalid */
static unsigned m_ep[64], p_ep[64], l_ep, rec_ep; static int m_slot[64], p_slot[64], l_slot, rec_slot;
static float rec_last[12][4];
typedef struct { GLuint id; GLenum tgt; GLsizeiptr size, off; } Ring;   /* stream buffers: ring_put */
static Ring rv = {0, GL_ARRAY_BUFFER, 8 << 20, 0}, ri = {0, GL_ELEMENT_ARRAY_BUFFER, 2 << 20, 0},
            ru = {0, GL_UNIFORM_BUFFER, 4 << 20, 0};
static GLint ubo_align = 256;

void gxr_xf_touch(uint32_t a) {
    int k;
    if (a < 0x110) { k = (int)a / 4; for (int i = k - 2; i <= k; i++) if (i >= 0 && i < 64) m_ep[i] = 0; }   /* rows i*4 .. i*4+11 */
    else if (a >= 0x400 && a < 0x468) { k = (int)(a - 0x400) / 3; for (int i = k - 2; i <= k; i++) if (i >= 0 && i < 32) m_ep[i] = m_ep[i + 32] = 0; }
    if (a >= 0x500 && a < 0x60C) { k = (int)(a - 0x500) / 4; for (int i = k - 2; i <= k; i++) if (i >= 0 && i < 64) p_ep[i] = 0; }
    if (a >= 0x600 && a < 0x680) l_ep = 0;
}
/* Position matrix i (3 rows) and its normal matrix (3 rows, xyz), as decode_vertices reads them. */
static int m_get(uint32_t i) {
    if (m_ep[i] == epoch) return m_slot[i];
    int s = cst_n; cst_n += 6;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 4; c++) cst[s + r][c] = xff(i * 4 + 4 * r + c);
        for (int c = 0; c < 3; c++) cst[s + 3 + r][c] = xff(0x400 + (i & 31) * 3 + 3 * r + c);
        cst[s + 3 + r][3] = 0;
    }
    m_ep[i] = epoch; return m_slot[i] = s;
}
static int p_get(uint32_t i) {   /* dual-texgen post matrix */
    if (p_ep[i] == epoch) return p_slot[i];
    int s = cst_n; cst_n += 3;
    for (int r = 0; r < 3; r++) for (int c = 0; c < 4; c++) cst[s + r][c] = xff(0x500 + i * 4 + 4 * r + c);
    p_ep[i] = epoch; return p_slot[i] = s;
}
static int l_get(void) {   /* 8 lights x {colour, atten a, atten k, position, direction} */
    if (l_ep == epoch) return l_slot;
    load_lights();
    int s = cst_n; cst_n += 40;
    for (int l = 0; l < 8; l++) {
        float (*o)[4] = &cst[s + 5 * l];
        const float *src[4] = {LT[l].a, LT[l].k, LT[l].p, LT[l].d};
        memcpy(o[0], LT[l].c, 16);
        for (int r = 0; r < 4; r++) { memcpy(o[1 + r], src[r], 12); o[1 + r][3] = 0; }
    }
    l_ep = epoch; return l_slot = s;
}
/* The per-draw XF registers (layout read by VS_GPU), appended only when they changed. */
static int rec_get(int ntex, int lit) {
    float r[12][4]; memset(r, 0, sizeof r);
    int dual = xf_reg[0x12] & 1;
    for (int i = 0; i < 6; i++) r[i / 4][i % 4] = xrf(0x20 + i);
    r[1][2] = (float)(xf_reg[0x26] & 1); r[1][3] = (float)dual;
    r[2][0] = (float)(xf_reg[0x09] & 3); r[2][1] = (float)ntex; r[2][2] = lit ? (float)l_get() : 0;
    for (int i = 0; i < 4; i++) r[3][i] = (float)(xf_reg[0x0E + i] & 0xFFFFFF);
    unpack_rgba(xf_reg[0x0C], r[4]); unpack_rgba(xf_reg[0x0D], r[5]); unpack_rgba(xf_reg[0x0A], r[6]); unpack_rgba(xf_reg[0x0B], r[7]);
    for (int t = 0; t < ntex; t++) {
        uint32_t g = xf_reg[0x40 + t], pt = xf_reg[0x50 + t];
        r[8 + t / 4][t % 4] = (float)(g & 0xFFFFFF);
        if (dual && ((g >> 4) & 7) == 0) r[10 + t / 4][t % 4] = (float)(p_get(pt & 63) * 2 + ((pt >> 8) & 1));
    }
    if (rec_ep == epoch && !memcmp(r, rec_last, sizeof r)) return rec_slot;
    int s = cst_n; cst_n += 12;
    memcpy(cst[s], r, sizeof r); memcpy(rec_last, r, sizeof r);
    rec_ep = epoch; return rec_slot = s;
}

static int decode_vertices(int fmt, int cnt, const uint8_t *p, int base) {
    uint32_t lo = cp_reg[0x50], hi = cp_reg[0x60];
    uint32_t a = cp_reg[0x70 + fmt], b = cp_reg[0x80 + fmt], c = cp_reg[0x90 + fmt];
    uint32_t mia = cp_reg[0x30], mib = cp_reg[0x40];
    int pos_m = (lo >> 9) & 3, nrm_m = (lo >> 11) & 3, c0_m = (lo >> 13) & 3, c1_m = (lo >> 15) & 3;
    int byteq = (a >> 30) & 1;
    #define SC(f, sh) (((f) >= 2 || byteq) && (f) != 4 ? 1.f / (float)(1u << (sh)) : 1.f)
    int pfmt = (a >> 1) & 7, pcnt = a & 1, psh = (a >> 4) & 31;
    int nfmt = (a >> 10) & 7, nbt = (a >> 9) & 1, nidx3 = (a >> 31) & 1;
    float nsc = nfmt == 1 ? 1 / 64.f : nfmt == 3 ? 1 / 16384.f : nfmt == 0 ? 1 / 128.f : nfmt == 2 ? 1 / 32768.f : 1;
    int c0f = (a >> 14) & 7, c1f = (a >> 18) & 7;
    int tcnt[8] = {(a >> 21) & 1, b & 1, (b >> 9) & 1, (b >> 18) & 1, (b >> 27) & 1, (c >> 5) & 1, (c >> 14) & 1, (c >> 23) & 1};
    int tfmt[8] = {(a >> 22) & 7, (b >> 1) & 7, (b >> 10) & 7, (b >> 19) & 7, (b >> 28) & 7, (c >> 6) & 7, (c >> 15) & 7, (c >> 24) & 7};
    int tsh[8] = {(a >> 25) & 31, (b >> 4) & 31, (b >> 13) & 31, (b >> 22) & 31, c & 31, (c >> 9) & 31, (c >> 18) & 31, (c >> 27) & 31};

    uint32_t ntex = xf_reg[0x3F] & 15, ncol = xf_reg[0x09] & 3;
    int proj_ortho = xf_reg[0x26] & 1;
    float pr[6]; for (int i = 0; i < 6; i++) pr[i] = xrf(0x20 + i);
    int dual = xf_reg[0x12] & 1;

    int lit = ((xf_reg[0x0E] | xf_reg[0x0F] | xf_reg[0x10] | xf_reg[0x11]) & 2) != 0;
    if (ntex > 8) ntex = 8;
    int gpu = !gxr_cpu_tl, rec = gpu ? rec_get((int)ntex, lit) : 0;
    if (lit && !gpu) load_lights();
    if (gpu) {   /* 8-bit vertex colours reach the shader exactly; other formats are rounded to 8 bits */
        static int seen;
        int f565 = (c0_m && (c0f == 0 || c0f == 3 || c0f == 4)) || (c1_m && (c1f == 0 || c1f == 3 || c1f == 4));
        if (f565 && !seen) { seen = 1; logf_("gxr: vertex colours below 8 bits per channel (formats %d %d)\n", c0_m ? c0f : -1, c1_m ? c1f : -1); }
    }
    int tg_row[8], tg_abc[8], tg_mtx[8];   /* GPU path: texgen inputs, read once per draw */
    for (int t = 0; t < (int)ntex; t++) {
        uint32_t gr = xf_reg[0x40 + t];
        tg_row[t] = (gr >> 7) & 31; tg_abc[t] = (gr >> 2) & 1; tg_mtx[t] = ((gr >> 4) & 7) == 0;
    }
    uint32_t last_pidx = ~0u; float pm[12], nm[9];
    uint32_t last_tidx[8]; float tm[8][12];
    for (int t = 0; t < 8; t++) last_tidx[t] = ~0u;
    size_t stride = gpu ? GG_STRIDE(ntex) : GV_STRIDE(ntex), need = (size_t)(base + cnt) * stride;
    if (need > verts_cap) { verts_cap = need * 2; verts = realloc(verts, verts_cap); if (!verts) fatal("oom"); }
    uint8_t *dst = verts + (size_t)base * stride;
    const uint8_t *s = p;
    for (int v = 0; v < cnt; v++) {
        FV tmpv, *o = &tmpv;
        uint32_t pidx = mia & 63;
        uint32_t tidx[8] = {(mia >> 6) & 63, (mia >> 12) & 63, (mia >> 18) & 63, (mia >> 24) & 63,
                            mib & 63, (mib >> 6) & 63, (mib >> 12) & 63, (mib >> 18) & 63};
        if (lo & 1) pidx = *s++ & 63;
        for (int t = 0; t < 8; t++) if (lo & (2u << t)) tidx[t] = *s++ & 63;
        /* position */
        float pos[4] = {0, 0, 0, 1};
        if (pos_m) {
            const uint8_t *q = attr_src(&s, pos_m, 0), **qq = q ? &q : &s;
            pos[0] = rdc(qq, pfmt, SC(pfmt, psh)); pos[1] = rdc(qq, pfmt, SC(pfmt, psh));
            if (pcnt) pos[2] = rdc(qq, pfmt, SC(pfmt, psh));
        }
        /* normal (binormal/tangent read and dropped) */
        float nrm[3] = {0, 0, 1};
        if (nrm_m) {
            if (nrm_m >= 2 && nbt && nidx3) {
                for (int k = 0; k < 3; k++) {
                    const uint8_t *q = attr_src(&s, nrm_m, 1);
                    q += k * 3 * (nfmt >= 4 ? 4 : nfmt >= 2 ? 2 : 1);
                    if (k == 0) for (int j = 0; j < 3; j++) nrm[j] = rdc(&q, nfmt, nsc);
                }
            } else {
                const uint8_t *q = attr_src(&s, nrm_m, 1), **qq = q ? &q : &s;
                for (int j = 0; j < 3; j++) nrm[j] = rdc(qq, nfmt, nsc);
                if (nbt) for (int j = 0; j < 6; j++) rdc(qq, nfmt, nsc);
            }
        }
        float vc0[4] = {1, 1, 1, 1}, vc1[4] = {1, 1, 1, 1};
        if (c0_m) { const uint8_t *q = attr_src(&s, c0_m, 2), **qq = q ? &q : &s; rdcolor(qq, c0f, vc0); }
        if (c1_m) { const uint8_t *q = attr_src(&s, c1_m, 3), **qq = q ? &q : &s; rdcolor(qq, c1f, vc1); }
        float tin[8][2] = {{0}};
        for (int t = 0; t < 8; t++) {
            int m = (hi >> (2 * t)) & 3;
            if (!m) continue;
            const uint8_t *q = attr_src(&s, m, 4 + t), **qq = q ? &q : &s;
            tin[t][0] = rdc(qq, tfmt[t], SC(tfmt[t], tsh[t]));
            if (tcnt[t]) tin[t][1] = rdc(qq, tfmt[t], SC(tfmt[t], tsh[t]));
        }
        if (gpu) {   /* raw attributes + slots; VS_GPU does the rest. decode_gpu mirrors this: change both */
            GG *g = (GG *)dst;
            memcpy(g->pos, pos, 12); g->pos[3] = (float)m_get(pidx);
            memcpy(g->nrm, nrm, 12); g->nrm[3] = (float)rec;
            for (int k = 0; k < 4; k++) { g->c0[k] = u8c(vc0[k]); g->c1[k] = u8c(vc1[k]); }
            for (int t = 0; t < (int)ntex; t++) {   /* texgen input row, as the CPU path picks it */
                int row = tg_row[t];
                float *in = g->tc[t];
                in[0] = in[1] = 0; in[2] = 1;
                if (row == 0) { in[0] = pos[0]; in[1] = pos[1]; in[2] = pos[2]; }
                else if (row == 1) { in[0] = nrm[0]; in[1] = nrm[1]; in[2] = nrm[2]; }
                else if (row >= 5 && row <= 12) { in[0] = tin[row - 5][0]; in[1] = tin[row - 5][1]; }
                if (!tg_abc[t]) in[2] = 1;
                in[3] = tg_mtx[t] ? (float)m_get(tidx[t]) : 0;
            }
            dst += stride;
            continue;
        }
        /* transform */
        float vp[3], vn[3];
        if (pidx != last_pidx) {   /* consecutive vertices mostly share their matrix */
            last_pidx = pidx;
            for (int i = 0; i < 12; i++) pm[i] = xff(pidx * 4 + i);
            for (int i = 0; i < 9; i++) nm[i] = xff(0x400 + (pidx & 31) * 3 + i);
        }
        for (int r = 0; r < 3; r++) vp[r] = pm[4 * r] * pos[0] + pm[4 * r + 1] * pos[1] + pm[4 * r + 2] * pos[2] + pm[4 * r + 3] * pos[3];
        if (lit) {   /* the view-space normal only serves lighting */
            for (int r = 0; r < 3; r++) vn[r] = nm[3 * r] * nrm[0] + nm[3 * r + 1] * nrm[1] + nm[3 * r + 2] * nrm[2];
            float nl = sqrtf(vn[0] * vn[0] + vn[1] * vn[1] + vn[2] * vn[2]);
            if (nl > 0) { vn[0] /= nl; vn[1] /= nl; vn[2] /= nl; }
        }
        float cx, cy, cz, cw;
        if (proj_ortho) { cx = pr[0] * vp[0] + pr[1]; cy = pr[2] * vp[1] + pr[3]; cz = pr[4] * vp[2] + pr[5]; cw = 1; }
        else { cx = pr[0] * vp[0] + pr[1] * vp[2]; cy = pr[2] * vp[1] + pr[3] * vp[2]; cz = pr[4] * vp[2] + pr[5]; cw = -vp[2]; }
        o->pos[0] = cx; o->pos[1] = -cy; o->pos[2] = 2 * cz + cw; o->pos[3] = cw;
        /* lighting */
        float rgb[4], al[4];
        light_chan(xf_reg[0x0E], vc0, xf_reg[0x0C], xf_reg[0x0A], vp, vn, 0, rgb);
        if (xf_reg[0x10] == xf_reg[0x0E]) al[3] = rgb[3];   /* same setup: the same result */
        else light_chan(xf_reg[0x10], vc0, xf_reg[0x0C], xf_reg[0x0A], vp, vn, 1, al);
        o->c0[0] = rgb[0]; o->c0[1] = rgb[1]; o->c0[2] = rgb[2]; o->c0[3] = al[3];
        if (ncol > 1) {
            light_chan(xf_reg[0x0F], vc1, xf_reg[0x0D], xf_reg[0x0B], vp, vn, 0, rgb);
            if (xf_reg[0x11] == xf_reg[0x0F]) al[3] = rgb[3];
            else light_chan(xf_reg[0x11], vc1, xf_reg[0x0D], xf_reg[0x0B], vp, vn, 1, al);
            o->c1[0] = rgb[0]; o->c1[1] = rgb[1]; o->c1[2] = rgb[2]; o->c1[3] = al[3];
        } else memset(o->c1, 0, sizeof o->c1);   /* channel not generated */
        if (ncol == 0) { memcpy(o->c0, vc0, 16); memcpy(o->c1, vc1, 16); }
        if (debug_colors && v == 0) {
            static uint32_t seen[64][5]; static int ns;
            uint32_t key[5] = {xf_reg[0x0E], xf_reg[0x0C], xf_reg[0x0A], (uint32_t)(vc0[0] * 255), ncol};
            int found = 0; for (int i = 0; i < ns; i++) if (!memcmp(seen[i], key, sizeof key)) found = 1;
            if (!found && ns < 64) { memcpy(seen[ns++], key, sizeof key);
                logf_("colors: frame %u chan0 ctrl %03x mat %08x amb %08x vtx %.2f %.2f %.2f %.2f -> %.2f %.2f %.2f %.2f (ncol %u, c0 mode %d)\n", frame_no, key[0], key[1], key[2],
                      vc0[0], vc0[1], vc0[2], vc0[3], o->c0[0], o->c0[1], o->c0[2], o->c0[3], ncol, c0_m); }
        }
        /* texgen */
        for (int t = 0; t < (int)ntex; t++) {
            float *tc = o->tc[t];
            tc[0] = tc[1] = 0; tc[2] = 1;
            uint32_t g = xf_reg[0x40 + t];
            int stq = (g >> 1) & 1, abc1 = (g >> 2) & 1, type = (g >> 4) & 7, row = (g >> 7) & 31;
            float in[4] = {0, 0, 1, 1};
            if (row == 0) { in[0] = pos[0]; in[1] = pos[1]; in[2] = pos[2]; }
            else if (row == 1) { in[0] = nrm[0]; in[1] = nrm[1]; in[2] = nrm[2]; }
            else if (row >= 5 && row <= 12) { in[0] = tin[row - 5][0]; in[1] = tin[row - 5][1]; }
            if (!abc1) { in[2] = 1; in[3] = 1; }
            if (type == 0) {
                if (tidx[t] != last_tidx[t]) { last_tidx[t] = tidx[t]; for (int i = 0; i < 12; i++) tm[t][i] = xff(tidx[t] * 4 + i); }
                const float *m = tm[t];
                tc[0] = m[0] * in[0] + m[1] * in[1] + m[2] * in[2] + m[3] * in[3];
                tc[1] = m[4] * in[0] + m[5] * in[1] + m[6] * in[2] + m[7] * in[3];
                tc[2] = stq ? m[8] * in[0] + m[9] * in[1] + m[10] * in[2] + m[11] * in[3] : 1;
            } else if (type == 1) {   /* emboss: shortcut, copies its source coordinate */
                int src = (g >> 12) & 7;
                if (src < t) memcpy(tc, o->tc[src], 12);
            } else {                  /* colour texgen */
                tc[0] = o->c0[0]; tc[1] = o->c0[1]; tc[2] = 1;
            }
            if (dual && type == 0) {
                uint32_t pt = xf_reg[0x50 + t];
                float u[4] = {tc[0], tc[1], tc[2], 1};
                if (pt & 0x100) {
                    float l = sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
                    if (l > 0) { u[0] /= l; u[1] /= l; u[2] /= l; }
                }
                uint32_t m = 0x500 + (pt & 63) * 4;
                tc[0] = xff(m) * u[0] + xff(m + 1) * u[1] + xff(m + 2) * u[2] + xff(m + 3);
                tc[1] = xff(m + 4) * u[0] + xff(m + 5) * u[1] + xff(m + 6) * u[2] + xff(m + 7);
                tc[2] = stq ? xff(m + 8) * u[0] + xff(m + 9) * u[1] + xff(m + 10) * u[2] + xff(m + 11) : 1;
            }
        }
        GV *g = (GV *)dst;
        memcpy(g->pos, o->pos, 16);
        for (int k = 0; k < 4; k++) { g->c0[k] = u8c(o->c0[k]); g->c1[k] = u8c(o->c1[k]); }
        memcpy(g->tc, o->tc, 12 * ntex);
        dst += stride;
    }
    return (int)(s - p);
}

/* The GPU path of decode_vertices with the vertex format read once per draw instead of once per
   vertex. Must write the same bytes: --vtx-check runs both and compares. */
int gxr_vtx_check;
static uint8_t lut4[16], lut5[32], lut6[64], lut8[256];   /* u8c(i / (2^n - 1)), as rdcolor + u8c give */
static void luts(void) {
    for (int i = 0; i < 256; i++) { lut8[i] = u8c(i / 255.f); if (i < 64) lut6[i] = u8c(i / 63.f); if (i < 32) lut5[i] = u8c(i / 31.f); if (i < 16) lut4[i] = u8c(i / 15.f); }
}
static inline int fsz(int f) { return f < 2 ? 1 : f < 4 ? 2 : 4; }
static inline void rdn(const uint8_t *q, int f, int n, float sc, float *o) {   /* n components, as rdc */
    switch (f) {
    case 0: for (int k = 0; k < n; k++) o[k] = (float)q[k] * sc; break;
    case 1: for (int k = 0; k < n; k++) o[k] = (float)(int8_t)q[k] * sc; break;
    case 2: for (int k = 0; k < n; k++) o[k] = (float)be16(q + 2 * k) * sc; break;
    case 3: for (int k = 0; k < n; k++) o[k] = (float)(int16_t)be16(q + 2 * k) * sc; break;
    default: for (int k = 0; k < n; k++) { uint32_t u = be32(q + 4 * k); memcpy(&o[k], &u, 4); } break;
    }
}
static inline void rdc8(const uint8_t *q, int f, uint8_t *c) {   /* rdcolor + u8c */
    uint32_t v;
    switch (f) {
    case 0: v = be16(q); c[0] = lut5[v >> 11]; c[1] = lut6[(v >> 5) & 63]; c[2] = lut5[v & 31]; c[3] = 255; return;
    case 1: case 2: c[0] = lut8[q[0]]; c[1] = lut8[q[1]]; c[2] = lut8[q[2]]; c[3] = 255; return;
    case 3: v = be16(q); c[0] = lut4[v >> 12]; c[1] = lut4[(v >> 8) & 15]; c[2] = lut4[(v >> 4) & 15]; c[3] = lut4[v & 15]; return;
    case 4: v = (uint32_t)q[0] << 16 | q[1] << 8 | q[2]; c[0] = lut6[v >> 18]; c[1] = lut6[(v >> 12) & 63]; c[2] = lut6[(v >> 6) & 63]; c[3] = lut6[v & 63]; return;
    default: c[0] = lut8[q[0]]; c[1] = lut8[q[1]]; c[2] = lut8[q[2]]; c[3] = lut8[q[3]]; return;
    }
}
typedef struct { int m, f, n; float sc; uint32_t base, st, len; } Att;   /* len: bytes in the stream when direct */
static inline const uint8_t *fetch(const uint8_t **s, const Att *a) {   /* attr_src for one attribute */
    const uint8_t *q = *s; uint32_t i;
    if (a->m == 1) { *s += a->len; return q; }
    if (a->m == 2) { i = q[0]; *s += 1; } else { i = be16(q); *s += 2; }
    return ram(a->base + i * a->st);
}
static int decode_gpu(int fmt, int cnt, const uint8_t *p, int base) {
    if (!lut8[255]) luts();
    uint32_t lo = cp_reg[0x50], hi = cp_reg[0x60];
    uint32_t a = cp_reg[0x70 + fmt], b = cp_reg[0x80 + fmt], c = cp_reg[0x90 + fmt];
    uint32_t mia = cp_reg[0x30], mib = cp_reg[0x40];
    int byteq = (a >> 30) & 1;
    #define SCF(f, sh) (((f) >= 2 || byteq) && (f) != 4 ? 1.f / (float)(1u << (sh)) : 1.f)
    #define ARR(at, k) ((at).base = cp_reg[0xA0 + (k)], (at).st = cp_reg[0xB0 + (k)] & 0xFF)
    Att ap = {(lo >> 9) & 3, (a >> 1) & 7, 2 + (a & 1), 0, 0, 0, 0};
    ap.sc = SCF(ap.f, (a >> 4) & 31); ap.len = (uint32_t)(ap.n * fsz(ap.f)); ARR(ap, 0);
    int nbt = (a >> 9) & 1, nidx3 = (a >> 31) & 1;
    Att an = {(lo >> 11) & 3, (a >> 10) & 7, 3, 0, 0, 0, 0};
    an.sc = an.f == 1 ? 1 / 64.f : an.f == 3 ? 1 / 16384.f : an.f == 0 ? 1 / 128.f : an.f == 2 ? 1 / 32768.f : 1;
    an.len = (uint32_t)((nbt ? 9 : 3) * fsz(an.f)); ARR(an, 1);
    int n3 = an.m >= 2 && nbt && nidx3;
    static const int csz[8] = {2, 3, 4, 2, 3, 4, 4, 4};
    Att ac[2] = {{(lo >> 13) & 3, (a >> 14) & 7, 0, 0, 0, 0, 0}, {(lo >> 15) & 3, (a >> 18) & 7, 0, 0, 0, 0, 0}};
    for (int k = 0; k < 2; k++) { ac[k].len = (uint32_t)csz[ac[k].f]; ARR(ac[k], 2 + k); }
    int tcnt[8] = {(a >> 21) & 1, b & 1, (b >> 9) & 1, (b >> 18) & 1, (b >> 27) & 1, (c >> 5) & 1, (c >> 14) & 1, (c >> 23) & 1};
    int tfmt[8] = {(a >> 22) & 7, (b >> 1) & 7, (b >> 10) & 7, (b >> 19) & 7, (b >> 28) & 7, (c >> 6) & 7, (c >> 15) & 7, (c >> 24) & 7};
    int tsh[8] = {(a >> 25) & 31, (b >> 4) & 31, (b >> 13) & 31, (b >> 22) & 31, c & 31, (c >> 9) & 31, (c >> 18) & 31, (c >> 27) & 31};
    Att at[8]; int nt = 0, tslot[8];   /* the texture coordinates present, in stream order */
    for (int t = 0; t < 8; t++) {
        int m = (hi >> (2 * t)) & 3;
        if (!m) continue;
        Att *x = &at[nt]; tslot[nt++] = t;
        x->m = m; x->f = tfmt[t]; x->n = 1 + tcnt[t]; x->sc = SCF(tfmt[t], tsh[t]); x->len = (uint32_t)(x->n * fsz(x->f)); ARR(*x, 4 + t);
    }
    #undef SCF
    #undef ARR

    uint32_t ntex = xf_reg[0x3F] & 15;
    int lit = ((xf_reg[0x0E] | xf_reg[0x0F] | xf_reg[0x10] | xf_reg[0x11]) & 2) != 0;
    if (ntex > 8) ntex = 8;
    int rec = rec_get((int)ntex, lit);
    {
        static int seen;
        int c0f = ac[0].f, c1f = ac[1].f;
        int f565 = (ac[0].m && (c0f == 0 || c0f == 3 || c0f == 4)) || (ac[1].m && (c1f == 0 || c1f == 3 || c1f == 4));
        if (f565 && !seen) { seen = 1; logf_("gxr: vertex colours below 8 bits per channel (formats %d %d)\n", ac[0].m ? c0f : -1, ac[1].m ? c1f : -1); }
    }
    int tg_row[8], tg_abc[8], tg_mtx[8];
    for (int t = 0; t < (int)ntex; t++) {
        uint32_t gr = xf_reg[0x40 + t];
        tg_row[t] = (gr >> 7) & 31; tg_abc[t] = (gr >> 2) & 1; tg_mtx[t] = ((gr >> 4) & 7) == 0;
    }
    size_t stride = GG_STRIDE(ntex), need = (size_t)(base + cnt) * stride;
    if (need > verts_cap) { verts_cap = need * 2; verts = realloc(verts, verts_cap); if (!verts) fatal("oom"); }
    uint8_t *dst = verts + (size_t)base * stride;
    const uint8_t *s = p;
    uint32_t tidx0[8] = {(mia >> 6) & 63, (mia >> 12) & 63, (mia >> 18) & 63, (mia >> 24) & 63,
                         mib & 63, (mib >> 6) & 63, (mib >> 12) & 63, (mib >> 18) & 63};
    for (int v = 0; v < cnt; v++) {
        uint32_t pidx = mia & 63, tidx[8];
        memcpy(tidx, tidx0, sizeof tidx);
        if (lo & 1) pidx = *s++ & 63;
        if (lo & 0x1FE) for (int t = 0; t < 8; t++) if (lo & (2u << t)) tidx[t] = *s++ & 63;
        GG *g = (GG *)dst;
        g->pos[0] = g->pos[1] = g->pos[2] = 0;
        if (ap.m) rdn(fetch(&s, &ap), ap.f, ap.n, ap.sc, g->pos);
        g->nrm[0] = 0; g->nrm[1] = 0; g->nrm[2] = 1;
        if (an.m) {
            const uint8_t *q = fetch(&s, &an);
            if (n3) { fetch(&s, &an); fetch(&s, &an); }
            rdn(q, an.f, 3, an.sc, g->nrm);
        }
        if (ac[0].m) rdc8(fetch(&s, &ac[0]), ac[0].f, g->c0); else memset(g->c0, 255, 4);
        if (ac[1].m) rdc8(fetch(&s, &ac[1]), ac[1].f, g->c1); else memset(g->c1, 255, 4);
        float tin[8][2] = {{0}};
        for (int k = 0; k < nt; k++) rdn(fetch(&s, &at[k]), at[k].f, at[k].n, at[k].sc, tin[tslot[k]]);
        g->pos[3] = (float)m_get(pidx);
        g->nrm[3] = (float)rec;
        for (int t = 0; t < (int)ntex; t++) {
            int row = tg_row[t];
            float *in = g->tc[t];
            in[0] = in[1] = 0; in[2] = 1;
            if (row == 0) { in[0] = g->pos[0]; in[1] = g->pos[1]; in[2] = g->pos[2]; }
            else if (row == 1) { in[0] = g->nrm[0]; in[1] = g->nrm[1]; in[2] = g->nrm[2]; }
            else if (row >= 5 && row <= 12) { in[0] = tin[row - 5][0]; in[1] = tin[row - 5][1]; }
            if (!tg_abc[t]) in[2] = 1;
            in[3] = tg_mtx[t] ? (float)m_get(tidx[t]) : 0;
        }
        dst += stride;
    }
    return (int)(s - p);
}

/* ---------------------------------------------------------------- textures */
typedef struct { uint8_t r, g, b, a; } RGBA;

static RGBA c565(uint32_t v) { RGBA c = {(uint8_t)(((v >> 11) & 31) * 255 / 31), (uint8_t)(((v >> 5) & 63) * 255 / 63), (uint8_t)((v & 31) * 255 / 31), 255}; return c; }
static RGBA c5a3(uint32_t v) {
    RGBA c;
    if (v & 0x8000) { c.r = ((v >> 10) & 31) * 255 / 31; c.g = ((v >> 5) & 31) * 255 / 31; c.b = (v & 31) * 255 / 31; c.a = 255; }
    else { c.a = ((v >> 12) & 7) * 255 / 7; c.r = ((v >> 8) & 15) * 17; c.g = ((v >> 4) & 15) * 17; c.b = (v & 15) * 17; }
    return c;
}
static RGBA cia8(uint32_t v) { RGBA c = {(uint8_t)(v & 255), (uint8_t)(v & 255), (uint8_t)(v & 255), (uint8_t)(v >> 8)}; return c; }
static RGBA pal(const uint8_t *tl, int tfmt, uint32_t i) {
    if (tl + 2 * i + 2 > tmem + sizeof tmem) { RGBA z = {0, 0, 0, 0}; return z; }   /* palette past TMEM */
    uint32_t v = be16(tl + 2 * i);
    return tfmt == 1 ? c565(v) : tfmt == 2 ? c5a3(v) : cia8(v);
}

static const int blk_w[16] = {8, 8, 8, 4, 4, 4, 4, 0, 8, 8, 4, 0, 0, 0, 8, 0};
static const int blk_h[16] = {8, 4, 4, 4, 4, 4, 4, 0, 8, 4, 4, 0, 0, 0, 8, 0};
static const int blk_bytes[16] = {32, 32, 32, 32, 32, 32, 64, 0, 32, 32, 32, 0, 0, 0, 32, 0};

static uint32_t tex_bytes(int fmt, int w, int h) {
    if (!blk_w[fmt]) return 0;
    int bw = (w + blk_w[fmt] - 1) / blk_w[fmt], bh = (h + blk_h[fmt] - 1) / blk_h[fmt];
    return (uint32_t)(bw * bh * blk_bytes[fmt]);
}

static void decode_tex(RGBA *out, const uint8_t *src, int fmt, int w, int h, const uint8_t *tl, int tfmt) {
    int bw = blk_w[fmt], bh = blk_h[fmt];
    for (int by = 0; by < h; by += bh)
        for (int bx = 0; bx < w; bx += bw) {
            const uint8_t *b = src; src += blk_bytes[fmt];
            for (int y = 0; y < bh; y++)
                for (int x = 0; x < bw; x++) {
                    int px = bx + x, py = by + y, k = y * bw + x;
                    RGBA c = {0, 0, 0, 255};
                    switch (fmt) {
                    case 0: { int n = (b[k / 2] >> ((k & 1) ? 0 : 4)) & 15; uint8_t i = (uint8_t)(n * 17); c.r = c.g = c.b = c.a = i; break; }
                    case 1: c.r = c.g = c.b = c.a = b[k]; break;
                    case 2: { uint8_t i = (b[k] & 15) * 17; c.r = c.g = c.b = i; c.a = (b[k] >> 4) * 17; break; }
                    case 3: c = cia8(be16(b + 2 * k)); break;
                    case 4: c = c565(be16(b + 2 * k)); break;
                    case 5: c = c5a3(be16(b + 2 * k)); break;
                    case 6: c.a = b[2 * k]; c.r = b[2 * k + 1]; c.g = b[32 + 2 * k]; c.b = b[32 + 2 * k + 1]; break;
                    case 8: c = pal(tl, tfmt, (b[k / 2] >> ((k & 1) ? 0 : 4)) & 15); break;
                    case 9: c = pal(tl, tfmt, b[k]); break;
                    case 10: c = pal(tl, tfmt, be16(b + 2 * k) & 0x3FFF); break;
                    case 14: {   /* CMPR: four 4x4 DXT1 sub-blocks */
                        int sx = x >> 2, sy = y >> 2;
                        const uint8_t *d = b + 8 * (sy * 2 + sx);
                        uint32_t c0 = be16(d), c1 = be16(d + 2);
                        RGBA p0 = c565(c0), p1 = c565(c1), p2, p3;
                        if (c0 > c1) {
                            p2.r = (2 * p0.r + p1.r) / 3; p2.g = (2 * p0.g + p1.g) / 3; p2.b = (2 * p0.b + p1.b) / 3; p2.a = 255;
                            p3.r = (p0.r + 2 * p1.r) / 3; p3.g = (p0.g + 2 * p1.g) / 3; p3.b = (p0.b + 2 * p1.b) / 3; p3.a = 255;
                        } else {
                            p2.r = (p0.r + p1.r) / 2; p2.g = (p0.g + p1.g) / 2; p2.b = (p0.b + p1.b) / 2; p2.a = 255;
                            p3 = p2; p3.a = 0;
                        }
                        int sel = (d[4 + (y & 3)] >> (6 - 2 * (x & 3))) & 3;
                        c = sel == 0 ? p0 : sel == 1 ? p1 : sel == 2 ? p2 : p3;
                        break;
                    }
                    }
                    if (px < w && py < h) out[py * w + px] = c;
                }
        }
}

/* Shadow of the GL state that set_state, bind_textures and apply_state set: a value equal to the
   last one sent is not sent again (every call costs driver time, most on phones). Code that changes
   this state elsewhere (EFB copies, present, snapshots) calls gs_lost(); get_texture keeps tex[]. */
static struct { GLuint fbo, vao, prog, tex[8], smp[8]; GLint vp[4], sc[4]; double dr[2];
                int unit, scis, cull, zt, zf, zm, cm, bl, beq, bsf, bdf; } gs;
static void gs_lost(void) { memset(&gs, 0xFF, sizeof gs); }   /* matches no real value (doubles: NaN) */
#define GS(f, v) (gs.f != (v) ? (gs.f = (v), 1) : 0)

typedef struct { uint32_t addr, w, h, fmt, tlut, tfmt; uint64_t hash; GLuint tex; unsigned frame, checked; } TexEnt;
#define TEXN 4096
static TexEnt texc[TEXN];

/* Change detection for texture bytes: 8 bytes per step (not cryptographic). */
static uint64_t fnv(const uint8_t *p, uint32_t n, uint64_t h) {
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w; memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

/* EFB copies to texture, keyed by destination address. */
typedef struct { uint32_t addr, w, h; GLuint tex; unsigned frame; } CopyEnt;
#define COPYN 64
static CopyEnt copies[COPYN];

static GLuint get_texture(int map, int *tw, int *th) {
    uint32_t base = map < 4 ? 0x80 + map : 0xA0 + map - 4;
    uint32_t img0 = bp_reg[base + 8], img3 = bp_reg[base + 0x14], tlr = bp_reg[base + 0x18];
    uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 15;
    uint32_t addr = (img3 & 0xFFFFFF) << 5;
    *tw = w; *th = h;
    for (int i = 0; i < COPYN; i++)
        if (copies[i].tex && copies[i].addr == addr && copies[i].w == w && copies[i].h == h) return copies[i].tex;
    uint32_t tl_off = (tlr & 0x3FF) << 9, tfmt = (tlr >> 10) & 3;
    int paletted = fmt == 8 || fmt == 9 || fmt == 10;
    uint32_t n = tex_bytes(fmt, w, h);
    if (!n || (addr & 0x01FFFFFF) + n > 0x01800000) return 0;
    unsigned slot = (addr / 32 * 2654435761u ^ w * 31 ^ h * 17 ^ fmt) % TEXN;
    TexEnt *e = NULL;
    for (int k = 0; k < 8; k++) {
        TexEnt *c = &texc[(slot + k) % TEXN];
        if (c->tex && c->addr == addr && c->w == w && c->h == h && c->fmt == fmt &&
            (!paletted || (c->tlut == tl_off && c->tfmt == tfmt))) { e = c; break; }
    }
    if (e && e->checked == frame_no) { e->frame = frame_no; return e->tex; }
    uint64_t hs = fnv(ram(addr), n, 0xcbf29ce484222325ull);
    if (paletted) {
        uint32_t t = tl_off & 0xFFFFF, pn = fmt == 8 ? 32 : fmt == 9 ? 512 : 0x8000;
        if (t + pn > sizeof tmem) pn = (uint32_t)sizeof tmem - t;
        hs = fnv(tmem + t, pn, hs);
    }
    if (e && e->hash == hs) { e->checked = e->frame = frame_no; return e->tex; }
    if (!e) {   /* take the least recently used of the probe window */
        e = &texc[slot];
        for (int k = 1; k < 8; k++) { TexEnt *c = &texc[(slot + k) % TEXN]; if (!c->tex || c->frame < e->frame) e = c; if (!c->tex) break; }
        if (!e->tex) glGenTextures(1, &e->tex);
    }
    static RGBA *buf; static size_t cap;
    if ((size_t)w * h > cap) { cap = (size_t)w * h; buf = realloc(buf, cap * sizeof(RGBA)); if (!buf) fatal("oom"); }
    decode_tex(buf, ram(addr), fmt, w, h, tmem + (tl_off & 0xFFFFF), tfmt);
    glBindTexture(GL_TEXTURE_2D, e->tex);
    if (gs.unit >= 0 && gs.unit < 8) gs.tex[gs.unit] = e->tex;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
    /* shortcut: mip levels are made by the GPU from level 0, not decoded from the game's own levels */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1000);
    glGenerateMipmap(GL_TEXTURE_2D);
    e->addr = addr; e->w = w; e->h = h; e->fmt = fmt; e->tlut = tl_off; e->tfmt = tfmt; e->hash = hs;
    e->checked = e->frame = frame_no;
    return e->tex;
}

/* ---------------------------------------------------------------- TEV shaders */
typedef struct {
    uint32_t nstages, col[16], alp[16], tref[8], ksel[8], acomp, dstalpha, q, gpu;
} TevKey;
typedef struct { TevKey k; GLuint prog; GLint u_reg, u_konst, u_aref, u_dsta;
                 int sent; float reg[16], konst[16], dsta; GLint aref[2]; } Prog;   /* sent: uniform values below are the program's */
static Prog *progs; static int nprogs, progs_cap;
const char *shader_dump_dir;

static const char *VS =
    GLSL_HEADER
    "in vec4 a_pos; in vec4 a_c0; in vec4 a_c1;\n"
    "in vec3 a_t0; in vec3 a_t1; in vec3 a_t2; in vec3 a_t3; in vec3 a_t4; in vec3 a_t5; in vec3 a_t6; in vec3 a_t7;\n"
    "out vec4 v_c0; out vec4 v_c1;\n"
    "out vec3 v_t0; out vec3 v_t1; out vec3 v_t2; out vec3 v_t3; out vec3 v_t4; out vec3 v_t5; out vec3 v_t6; out vec3 v_t7;\n"
    "void main() { gl_Position = a_pos; v_c0 = a_c0; v_c1 = a_c1;\n"
    " v_t0 = a_t0; v_t1 = a_t1; v_t2 = a_t2; v_t3 = a_t3; v_t4 = a_t4; v_t5 = a_t5; v_t6 = a_t6; v_t7 = a_t7; }\n";

/* The CPU path of decode_vertices / light_chan, per vertex (constant stream layout: rec_get,
   m_get, p_get, l_get). Colours leave quantized to 8 bits as the CPU path stores them. */
static const char *VS_GPU_BODY =
    "layout(std140) uniform CST { vec4 cst[CSTN]; };\n"
    "in vec4 a_pos; in vec4 a_nrm; in vec4 a_c0; in vec4 a_c1;\n"
    "in vec4 a_t0; in vec4 a_t1; in vec4 a_t2; in vec4 a_t3; in vec4 a_t4; in vec4 a_t5; in vec4 a_t6; in vec4 a_t7;\n"
    "out vec4 v_c0; out vec4 v_c1;\n"
    "out vec3 v_t0; out vec3 v_t1; out vec3 v_t2; out vec3 v_t3; out vec3 v_t4; out vec3 v_t5; out vec3 v_t6; out vec3 v_t7;\n"
    "vec4 chan(int ctrl, vec4 vcol, vec4 matreg, vec4 ambreg, vec3 vp, vec3 n, int L) {\n"
    " vec4 mat = (ctrl & 1) != 0 ? vcol : matreg;\n"
    " if ((ctrl & 2) == 0) return mat;\n"
    " vec4 acc = (ctrl & 0x40) != 0 ? vcol : ambreg;\n"
    " int mask = ((ctrl >> 2) & 15) | (((ctrl >> 11) & 15) << 4);\n"
    " int diff = (ctrl >> 7) & 3; bool atten = ((ctrl >> 9) & 1) != 0, spot = ((ctrl >> 10) & 1) != 0;\n"
    " for (int l = 0; l < 8; l++) {\n"
    "  if ((mask & (1 << l)) == 0) continue;\n"
    "  int b = L + 5 * l;\n"
    "  vec4 lc = cst[b]; vec3 la = cst[b + 1].xyz, lk = cst[b + 2].xyz, lp = cst[b + 3].xyz, ld = cst[b + 4].xyz;\n"
    "  vec3 dir = lp - vp; float dist = sqrt(dot(dir, dir));\n"
    "  vec3 dn = dir * (dist > 0.0 ? 1.0 / dist : 0.0);\n"
    "  float att = 1.0;\n"
    "  if (atten) {\n"
    "   float cosv, d;\n"
    "   if (spot) { cosv = max(0.0, dot(dn, ld)); d = dist; }\n"
    "   else { float hl = sqrt(dot(ld, ld)); cosv = hl > 0.0 ? max(0.0, dot(n, ld) / hl) : 0.0; d = cosv;\n"
    "          float pl = sqrt(dot(lp, lp)); dn = pl > 0.0 ? lp / pl : lp; }\n"
    "   float den = lk.x + lk.y * d + lk.z * d * d;\n"
    "   att = max(0.0, la.x + la.y * cosv + la.z * cosv * cosv) / (den != 0.0 ? den : 1.0);\n"
    "  }\n"
    "  float nd = dot(n, dn);\n"
    "  float df = diff == 0 ? 1.0 : diff == 1 ? nd : max(0.0, nd);\n"
    "  acc += att * df * lc;\n"
    " }\n"
    " return mat * clamp(acc, 0.0, 1.0);\n"
    "}\n"
    "vec3 mul3(int s, vec4 v) { return vec3(dot(cst[s], v), dot(cst[s + 1], v), dot(cst[s + 2], v)); }\n"
    "void main() {\n"
    " int ps = int(a_pos.w), r = int(a_nrm.w);\n"
    " vec3 vp = mul3(ps, vec4(a_pos.xyz, 1.0));\n"
    " vec3 vn = vec3(dot(cst[ps + 3].xyz, a_nrm.xyz), dot(cst[ps + 4].xyz, a_nrm.xyz), dot(cst[ps + 5].xyz, a_nrm.xyz));\n"
    " float nl = sqrt(dot(vn, vn)); if (nl > 0.0) vn /= nl;\n"
    " vec4 pr = cst[r], pr2 = cst[r + 1];\n"
    " vec4 cp = pr2.z != 0.0 ? vec4(pr.x * vp.x + pr.y, pr.z * vp.y + pr.w, pr2.x * vp.z + pr2.y, 1.0)\n"
    "                        : vec4(pr.x * vp.x + pr.y * vp.z, pr.z * vp.y + pr.w * vp.z, pr2.x * vp.z + pr2.y, -vp.z);\n"
    " gl_Position = vec4(cp.x, -cp.y, 2.0 * cp.z + cp.w, cp.w);\n"
    " int ncol = int(cst[r + 2].x), ntex = int(cst[r + 2].y), L = int(cst[r + 2].z);\n"
    " ivec4 ctl = ivec4(cst[r + 3]);\n"
    " vec4 c0 = a_c0, c1 = a_c1;\n"
    " if (ncol > 0) {\n"
    "  vec4 rgb = chan(ctl.x, a_c0, cst[r + 4], cst[r + 6], vp, vn, L);\n"
    "  c0 = vec4(rgb.rgb, ctl.z == ctl.x ? rgb.a : chan(ctl.z, a_c0, cst[r + 4], cst[r + 6], vp, vn, L).a);\n"
    "  if (ncol > 1) { rgb = chan(ctl.y, a_c1, cst[r + 5], cst[r + 7], vp, vn, L);\n"
    "   c1 = vec4(rgb.rgb, ctl.w == ctl.y ? rgb.a : chan(ctl.w, a_c1, cst[r + 5], cst[r + 7], vp, vn, L).a); }\n"
    "  else c1 = vec4(0.0);\n"
    " }\n"
    " vec4 tin[8] = vec4[8](a_t0, a_t1, a_t2, a_t3, a_t4, a_t5, a_t6, a_t7);\n"
    " vec4 g4[2] = vec4[2](cst[r + 8], cst[r + 9]), p4[2] = vec4[2](cst[r + 10], cst[r + 11]);\n"
    " bool dual = pr2.w != 0.0;\n"
    " vec3 tcs[8]; for (int t = 0; t < 8; t++) tcs[t] = vec3(0.0);\n"
    " for (int t = 0; t < ntex; t++) {\n"
    "  int g = int(g4[t >> 2][t & 3]);\n"
    "  bool stq = ((g >> 1) & 1) != 0; int ty = (g >> 4) & 7;\n"
    "  vec3 tc = vec3(0.0, 0.0, 1.0);\n"
    "  if (ty == 0) { int ts = int(tin[t].w); vec4 i4 = vec4(tin[t].xyz, 1.0);\n"
    "   tc = vec3(dot(cst[ts], i4), dot(cst[ts + 1], i4), stq ? dot(cst[ts + 2], i4) : 1.0); }\n"
    "  else if (ty == 1) { int src = (g >> 12) & 7; if (src < t) tc = tcs[src]; }\n"
    "  else tc = vec3(c0.r, c0.g, 1.0);\n"
    "  if (dual && ty == 0) {\n"
    "   int pv = int(p4[t >> 2][t & 3]), pm = pv >> 1;\n"
    "   vec3 u = tc; float l = sqrt(dot(u, u));\n"
    "   if ((pv & 1) != 0 && l > 0.0) u /= l;\n"
    "   vec4 u4 = vec4(u, 1.0);\n"
    "   tc = vec3(dot(cst[pm], u4), dot(cst[pm + 1], u4), stq ? dot(cst[pm + 2], u4) : 1.0);\n"
    "  }\n"
    "  tcs[t] = tc;\n"
    " }\n"
    " v_c0 = floor(clamp(c0, 0.0, 1.0) * 255.0 + 0.5) / 255.0; v_c1 = floor(clamp(c1, 0.0, 1.0) * 255.0 + 0.5) / 255.0;\n"
    " v_t0 = tcs[0]; v_t1 = tcs[1]; v_t2 = tcs[2]; v_t3 = tcs[3]; v_t4 = tcs[4]; v_t5 = tcs[5]; v_t6 = tcs[6]; v_t7 = tcs[7];\n"
    "}\n";

static const char *ccin[16] = {"prev.rgb", "prev.aaa", "r0.rgb", "r0.aaa", "r1.rgb", "r1.aaa", "r2.rgb", "r2.aaa",
                               "tex.rgb", "tex.aaa", "ras.rgb", "ras.aaa", "vec3(1.0)", "vec3(0.5)", "kc", "vec3(0.0)"};
static const char *cain[8] = {"prev.a", "r0.a", "r1.a", "r2.a", "tex.a", "ras.a", "ka", "0.0"};
static const char *dreg[4] = {"prev", "r0", "r1", "r2"};
static const char *kfrac[8] = {"1.0", "0.875", "0.75", "0.625", "0.5", "0.375", "0.25", "0.125"};

static void kc_expr(char *o, uint32_t sel) {
    if (sel < 8) sprintf(o, "vec3(%s)", kfrac[sel]);
    else if (sel >= 12 && sel < 16) sprintf(o, "konst[%u].rgb", sel - 12);
    else if (sel >= 16) sprintf(o, "vec3(konst[%u].%c)", sel & 3, "rgba"[(sel - 16) >> 2]);
    else strcpy(o, "vec3(1.0)");
}
static void ka_expr(char *o, uint32_t sel) {
    if (sel < 8) strcpy(o, kfrac[sel]);
    else if (sel >= 16) sprintf(o, "konst[%u].%c", sel & 3, "rgba"[(sel - 16) >> 2]);
    else strcpy(o, "1.0");
}
static void swz(char *o, const TevKey *k, int table) {
    uint32_t a = k->ksel[2 * table], b = k->ksel[2 * table + 1];
    o[0] = "rgba"[a & 3]; o[1] = "rgba"[(a >> 2) & 3]; o[2] = "rgba"[b & 3]; o[3] = "rgba"[(b >> 2) & 3]; o[4] = 0;
}

static const char *cmpf[8] = {"false", "(%s < %d)", "(%s == %d)", "(%s <= %d)", "(%s > %d)", "(%s != %d)", "(%s >= %d)", "true"};

static GLuint compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[4096]; glGetShaderInfoLog(s, sizeof log, NULL, log); logf_("shader error:\n%s\n%s\n", log, src); }
    return s;
}

static Prog *get_prog(const TevKey *k) {
    static int recent;
    if (recent < nprogs && !memcmp(&progs[recent].k, k, sizeof *k)) return &progs[recent];
    for (int i = 0; i < nprogs; i++) if (!memcmp(&progs[i].k, k, sizeof *k)) { recent = i; return &progs[i]; }
    static char fs[32768];
    char *o = fs;
    o += sprintf(o, GLSL_HEADER
        "in vec4 v_c0; in vec4 v_c1;\n"
        "in vec3 v_t0; in vec3 v_t1; in vec3 v_t2; in vec3 v_t3; in vec3 v_t4; in vec3 v_t5; in vec3 v_t6; in vec3 v_t7;\n"
        "uniform sampler2D s0, s1, s2, s3, s4, s5, s6, s7;\n"
        "uniform vec4 reg[4]; uniform vec4 konst[4]; uniform ivec4 aref; uniform vec4 dsta;\n"
        "out vec4 o_col;\n"
        "vec3 tc(vec3 t) { return vec3(t.xy / (t.z == 0.0 ? 1.0 : t.z), 0.0); }\n"
        "void main() {\n"
        " vec4 prev = reg[0], r0 = reg[1], r1 = reg[2], r2 = reg[3];\n"
        " vec4 tex = vec4(1.0), ras = vec4(0.0); vec3 kc = vec3(1.0); float ka = 1.0;\n");
    uint32_t last = 0;
    for (uint32_t n = 0; n < k->nstages; n++) {
        uint32_t tr = k->tref[n / 2] >> ((n & 1) ? 12 : 0);
        uint32_t map = tr & 7, coord = (tr >> 3) & 7, en = (tr >> 6) & 1, chan = (tr >> 7) & 7;
        uint32_t ce = k->col[n], ae = k->alp[n];
        uint32_t ks = k->ksel[n / 2] >> ((n & 1) ? 10 : 0);
        char e1[64], e2[64], ts[5], rs[5];
        swz(ts, k, (ae >> 2) & 3); swz(rs, k, ae & 3);
        if (en) o += sprintf(o, " tex = texture(s%u, tc(v_t%u).xy).%s;\n", map, coord, ts);
        else o += sprintf(o, " tex = vec4(1.0);\n");
        if (chan == 0) o += sprintf(o, " ras = v_c0.%s;\n", rs);
        else if (chan == 1) o += sprintf(o, " ras = v_c1.%s;\n", rs);
        else o += sprintf(o, " ras = vec4(0.0);\n");
        kc_expr(e1, (ks >> 4) & 31); ka_expr(e2, (ks >> 9) & 31);
        o += sprintf(o, " kc = %s; ka = %s;\n", e1, e2);
        /* colour */
        {
            uint32_t d = ce & 15, c = (ce >> 4) & 15, b = (ce >> 8) & 15, a = (ce >> 12) & 15;
            uint32_t bias = (ce >> 16) & 3, op = (ce >> 18) & 1, clamp = (ce >> 19) & 1, scale = (ce >> 20) & 3, dest = (ce >> 22) & 3;
            if (bias == 3) {   /* compare mode */
                uint32_t m = (scale << 1) | op;
                static const char *cv[8] = {
                    "(A.r > B.r)", "(A.r == B.r)",
                    "(A.g * 256.0 + A.r > B.g * 256.0 + B.r)", "(A.g * 256.0 + A.r == B.g * 256.0 + B.r)",
                    "(A.b * 65536.0 + A.g * 256.0 + A.r > B.b * 65536.0 + B.g * 256.0 + B.r)",
                    "(A.b * 65536.0 + A.g * 256.0 + A.r == B.b * 65536.0 + B.g * 256.0 + B.r)",
                    "", ""};
                o += sprintf(o, " { vec3 A = floor(clamp(%s, 0.0, 1.0) * 255.0 + 0.5), B = floor(clamp(%s, 0.0, 1.0) * 255.0 + 0.5);\n", ccin[a], ccin[b]);
                if (m >= 6) o += sprintf(o, "   vec3 r = %s + mix(vec3(0.0), %s, vec3(%s(A, B)));\n", ccin[d], ccin[c], m == 6 ? "greaterThan" : "equal");
                else o += sprintf(o, "   vec3 r = %s + (%s ? %s : vec3(0.0));\n", ccin[d], cv[m], ccin[c]);
                o += sprintf(o, "   %s.rgb = %s; }\n", dreg[dest], clamp ? "clamp(r, 0.0, 1.0)" : "clamp(r, -4.0, 4.0)");
            } else {
                static const char *bs[3] = {"0.0", "0.5", "-0.5"}, *sc[4] = {"1.0", "2.0", "4.0", "0.5"};
                o += sprintf(o, " { vec3 r = (%s %c mix(clamp(%s, 0.0, 1.0), clamp(%s, 0.0, 1.0), clamp(%s, 0.0, 1.0)) + %s) * %s;\n",
                             ccin[d], op ? '-' : '+', ccin[a], ccin[b], ccin[c], bs[bias], sc[scale]);
                o += sprintf(o, "   %s.rgb = %s; }\n", dreg[dest], clamp ? "clamp(r, 0.0, 1.0)" : "clamp(r, -4.0, 4.0)");
            }
        }
        /* alpha */
        {
            uint32_t d = (ae >> 4) & 7, c = (ae >> 7) & 7, b = (ae >> 10) & 7, a = (ae >> 13) & 7;
            uint32_t bias = (ae >> 16) & 3, op = (ae >> 18) & 1, clamp = (ae >> 19) & 1, scale = (ae >> 20) & 3, dest = (ae >> 22) & 3;
            if (bias == 3) {
                uint32_t m = (scale << 1) | op;
                o += sprintf(o, " { float A = floor(clamp(%s, 0.0, 1.0) * 255.0 + 0.5), B = floor(clamp(%s, 0.0, 1.0) * 255.0 + 0.5);\n", cain[a], cain[b]);
                o += sprintf(o, "   float r = %s + (%s ? %s : 0.0);\n", cain[d], (m & 1) ? "A == B" : "A > B", cain[c]);
                o += sprintf(o, "   %s.a = %s; }\n", dreg[dest], clamp ? "clamp(r, 0.0, 1.0)" : "clamp(r, -4.0, 4.0)");
            } else {
                static const char *bs[3] = {"0.0", "0.5", "-0.5"}, *sc[4] = {"1.0", "2.0", "4.0", "0.5"};
                o += sprintf(o, " { float r = (%s %c mix(clamp(%s, 0.0, 1.0), clamp(%s, 0.0, 1.0), clamp(%s, 0.0, 1.0)) + %s) * %s;\n",
                             cain[d], op ? '-' : '+', cain[a], cain[b], cain[c], bs[bias], sc[scale]);
                o += sprintf(o, "   %s.a = %s; }\n", dreg[dest], clamp ? "clamp(r, 0.0, 1.0)" : "clamp(r, -4.0, 4.0)");
            }
        }
        last = (ce >> 22) & 3;
    }
    o += sprintf(o, " vec4 res = clamp(%s, 0.0, 1.0);\n", dreg[last]);
    /* alpha test */
    {
        uint32_t f0 = (k->acomp >> 16) & 7, f1 = (k->acomp >> 19) & 7, logic = (k->acomp >> 22) & 3;
        if (!(f0 == 7 && f1 == 7 && logic == 0)) {
            char t0[64], t1[64];
            sprintf(t0, cmpf[f0], "ia", 0); sprintf(t1, cmpf[f1], "ia", 0);
            /* refs come from the uniform */
            char *p;
            if ((p = strstr(t0, " 0)"))) sprintf(p, " aref.x)");
            if ((p = strstr(t1, " 0)"))) sprintf(p, " aref.y)");
            static const char *lg[4] = {"&&", "||", "!=", "=="};
            o += sprintf(o, " int ia = int(floor(res.a * 255.0 + 0.5));\n if (!(%s %s %s)) discard;\n", t0, lg[logic], t1);
        }
    }
    if (k->dstalpha) o += sprintf(o, " res.a = dsta.x;\n");
    sprintf(o, " o_col = res;\n}\n");

    if (shader_dump_dir) {
        char path[1024]; snprintf(path, sizeof path, "%s/fs_%03d.glsl", shader_dump_dir, nprogs);
        FILE *df = fopen(path, "w");
        if (df) { fprintf(df, "// frame %u stages %u col0 %06x alp0 %06x tref0 %06x\n", frame_no, k->nstages, k->col[0], k->alp[0], k->tref[0]); fputs(fs, df); fclose(df); }
    }
    GLuint p = glCreateProgram();
    static GLuint vs_obj[2];   /* compiled once per path, shared by every program */
    if (!vs_obj[k->gpu]) {
        static char vs_gpu[8192];
        if (k->gpu) snprintf(vs_gpu, sizeof vs_gpu, "%s#define CSTN %d\n%s", GLSL_HEADER, cst_cap, VS_GPU_BODY);
        vs_obj[k->gpu] = compile(GL_VERTEX_SHADER, k->gpu ? vs_gpu : VS);
    }
    glAttachShader(p, vs_obj[k->gpu]);
    glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs));
    static const char *an[12] = {"a_pos", "a_c0", "a_c1", "a_t0", "a_t1", "a_t2", "a_t3", "a_t4", "a_t5", "a_t6", "a_t7", "a_nrm"};
    for (int i = 0; i < 12; i++) glBindAttribLocation(p, i, an[i]);
    glLinkProgram(p);
    GLint ok; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[4096]; glGetProgramInfoLog(p, sizeof log, NULL, log); logf_("link error: %s\n", log); }
    if (k->gpu) { GLuint bi = glGetUniformBlockIndex(p, "CST"); if (bi != GL_INVALID_INDEX) glUniformBlockBinding(p, bi, 0); }
    glUseProgram(p);
    for (int i = 0; i < 8; i++) { char nm[4] = {'s', (char)('0' + i), 0}; glUniform1i(glGetUniformLocation(p, nm), i); }
    if (nprogs == progs_cap) { progs_cap = progs_cap ? progs_cap * 2 : 64; progs = realloc(progs, progs_cap * sizeof *progs); if (!progs) fatal("oom"); }
    Prog *r = &progs[nprogs++];
    r->k = *k; r->prog = p; r->sent = 0; gs.prog = p;
    r->u_reg = glGetUniformLocation(p, "reg"); r->u_konst = glGetUniformLocation(p, "konst");
    r->u_aref = glGetUniformLocation(p, "aref"); r->u_dsta = glGetUniformLocation(p, "dsta");
    return r;
}

/* ---------------------------------------------------------------- EFB and state */
static void make_efb(void) {
    glGenFramebuffers(1, &efb_fbo);
    glGenTextures(1, &efb_color); glGenTextures(1, &efb_depth);
    glBindTexture(GL_TEXTURE_2D, efb_color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, EFB_W * SCALE, EFB_H * SCALE, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_2D, efb_depth);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, EFB_W * SCALE, EFB_H * SCALE, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, efb_color, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, efb_depth, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fatal("EFB framebuffer incomplete");
    glClearColor(0, 0, 0, 1); glClearDepth(1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    for (int i = 0; i < 3; i++) glEnableVertexAttribArray(i);   /* the pointers follow the stride: set_layout */
    GLint mb = 0; glGetIntegerv(GL_MAX_UNIFORM_BLOCK_SIZE, &mb);
    cst_cap = mb / 16 < CST_MAX ? mb / 16 : CST_MAX;
    if (cst_cap < 1024) cst_cap = 1024;   /* GL 3.3 and ES 3.0 both guarantee 16 KB */
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &ubo_align);
    if (ubo_align < 16) ubo_align = 16;
    Ring *rs[3] = {&rv, &ri, &ru};
    for (int i = 0; i < 3; i++) {   /* the element buffer binding is the VAO's */
        glGenBuffers(1, &rs[i]->id); glBindBuffer(rs[i]->tgt, rs[i]->id);
        glBufferData(rs[i]->tgt, rs[i]->size, NULL, GL_STREAM_DRAW);
    }
    gs_lost();
    logf_("gxr: transform and lighting on the %s (constant stream %d vec4)\n", gxr_cpu_tl ? "CPU" : "GPU", cst_cap);
    { const char *v = (const char *)glGetString(GL_VENDOR), *r = (const char *)glGetString(GL_RENDERER);
      logf_("gxr: GL %s / %s\n", v ? v : "?", r ? r : "?"); }
}

void gxr_after_present(GLuint tex, int w, int h);
static int ready(void) {
    if (!video_on) return 0;
    video_bind();
    if (!efb_fbo) make_efb();
    return 1;
}

static void set_state(void) {
    if (GS(fbo, efb_fbo)) glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    if (GS(vao, vao)) glBindVertexArray(vao);
    /* viewport (XF regs 0x1a-0x1f: wd/2, -ht/2, zrange, xorig+342, yorig+342, far) */
    float sx = xrf(0x1A), sy = xrf(0x1B), sz = xrf(0x1C), ox = xrf(0x1D), oy = xrf(0x1E), oz = xrf(0x1F);
    float left = ox - 342 - fabsf(sx), top = oy - 342 - fabsf(sy);
    GLint vp[4] = {(GLint)lroundf(left * SCALE), (GLint)lroundf(top * SCALE), (GLsizei)lroundf(2 * fabsf(sx) * SCALE), (GLsizei)lroundf(2 * fabsf(sy) * SCALE)};
    if (memcmp(vp, gs.vp, sizeof vp)) { memcpy(gs.vp, vp, sizeof vp); glViewport(vp[0], vp[1], vp[2], vp[3]); }
    double n = (oz - sz) / 16777215.0, f = oz / 16777215.0;
    n = n < 0 ? 0 : n > 1 ? 1 : n; f = f < 0 ? 0 : f > 1 ? 1 : f;
    if (GS(dr[0], n) | GS(dr[1], f)) glDepthRange(n, f);
    /* scissor (BP 0x20/0x21, +342 offset; BP 0x59 offset in 2-pixel units) */
    uint32_t s0 = bp_reg[0x20], s1 = bp_reg[0x21], so = bp_reg[0x59];
    int offx = (int)(so & 0x3FF) * 2 - 342, offy = (int)((so >> 10) & 0x3FF) * 2 - 342;
    int st = (int)(s0 & 0x7FF) - 342, sl = (int)((s0 >> 12) & 0x7FF) - 342;
    int sb = (int)(s1 & 0x7FF) - 342, sr = (int)((s1 >> 12) & 0x7FF) - 342;
    (void)offx; (void)offy;
    if (GS(scis, 1)) glEnable(GL_SCISSOR_TEST);
    GLint sc[4] = {sl * SCALE, st * SCALE, (sr - sl + 1) * SCALE, (sb - st + 1) * SCALE};
    if (memcmp(sc, gs.sc, sizeof sc)) { memcpy(gs.sc, sc, sizeof sc); glScissor(sc[0], sc[1], sc[2], sc[3]); }
    /* cull: GENMODE bits 14-15, hardware values: 1 back, 2 front, 3 all */
    int cull = (int)((bp_reg[0x00] >> 14) & 3);
    if (GS(cull, cull)) {
        if (!cull) glDisable(GL_CULL_FACE);
        else { glEnable(GL_CULL_FACE); glFrontFace(GL_CCW); glCullFace(cull == 1 ? GL_BACK : cull == 2 ? GL_FRONT : GL_FRONT_AND_BACK); }
    }
    /* depth */
    uint32_t z = bp_reg[0x40];
    static const GLenum zf[8] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
    if (GS(zt, (int)(z & 1))) { if (z & 1) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST); }
    if ((z & 1) && GS(zf, (int)((z >> 1) & 7))) glDepthFunc(zf[(z >> 1) & 7]);
    if (GS(zm, (int)((z & 1) && (z & 0x10)))) glDepthMask((z & 1) && (z & 0x10));
    /* blend */
    uint32_t bm = bp_reg[0x41];
    int pfmt = bp_reg[0x43] & 7;
    int c = (bm >> 3) & 1, a = ((bm >> 4) & 1) && pfmt == 1;
    if (GS(cm, c | a << 1)) glColorMask(c, c, c, a);
    if (GS(bl, (int)(bm & 1))) { if (bm & 1) glEnable(GL_BLEND); else glDisable(GL_BLEND); }
    if (bm & 1) {
        static const GLenum sf[8] = {GL_ZERO, GL_ONE, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
        static const GLenum df[8] = {GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
        int sub = (bm & 0x800) != 0;
        int s = sub ? GL_ONE : (int)sf[(bm >> 8) & 7], d = sub ? GL_ONE : (int)df[(bm >> 5) & 7];
        if (GS(beq, sub)) glBlendEquation(sub ? GL_FUNC_REVERSE_SUBTRACT : GL_FUNC_ADD);
        if (GS(bsf, s) | GS(bdf, d)) glBlendFunc((GLenum)s, (GLenum)d);
    }
}

static void use_unit(int u) { if (GS(unit, u)) glActiveTexture(GL_TEXTURE0 + (GLenum)u); }
static void bind_tex(int u, GLuint t) { use_unit(u); if (GS(tex[u], t)) glBindTexture(GL_TEXTURE_2D, t); }

/* Wrap and filter live in sampler objects, one per used combination, bound per unit: setting them
   on the texture per batch made the driver re-check the texture every time. */
static GLuint sampler(uint32_t key) {   /* key: wrap s (2 bits), wrap t (2), mag (1), min (3) */
    static GLuint smp[256];
    if (!smp[key]) {
        static const GLenum wr[4] = {GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT, GL_REPEAT};
        static const GLenum mf[8] = {GL_NEAREST, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST_MIPMAP_LINEAR, GL_NEAREST,
                                     GL_LINEAR, GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR};
        glGenSamplers(1, &smp[key]);
        glSamplerParameteri(smp[key], GL_TEXTURE_WRAP_S, (GLint)wr[key & 3]);
        glSamplerParameteri(smp[key], GL_TEXTURE_WRAP_T, (GLint)wr[(key >> 2) & 3]);
        glSamplerParameteri(smp[key], GL_TEXTURE_MAG_FILTER, (key >> 4) & 1 ? GL_LINEAR : GL_NEAREST);
        glSamplerParameteri(smp[key], GL_TEXTURE_MIN_FILTER, (GLint)mf[key >> 5]);
    }
    return smp[key];
}

static void bind_textures(const TevKey *k) {
    for (uint32_t n = 0; n < k->nstages; n++) {
        uint32_t tr = k->tref[n / 2] >> ((n & 1) ? 12 : 0);
        if (!((tr >> 6) & 1)) continue;
        int map = tr & 7, w, h;
        use_unit(map);   /* before get_texture: an upload binds on the active unit */
        GLuint t = get_texture(map, &w, &h);
        bind_tex(map, t);
        if (!t) continue;
        uint32_t m0 = bp_reg[(map < 4 ? 0x80 + map : 0xA0 + map - 4)];
        /* GX min filter: 0 near, 1 near/mip near, 2 near/mip lin, 4 lin, 5 lin/mip near, 6 lin/mip lin;
           MODE1 bits 8-15 = max LOD in 1/16 (0: no mips) */
        uint32_t minf = (m0 >> 5) & 7, maxlod = (bp_reg[(map < 4 ? 0x84 + map : 0xA4 + map - 4)] >> 8) & 0xFF;
        if (!maxlod) minf = minf >= 4 ? 4 : 0;
        GLuint s = sampler((m0 & 0x1F) | minf << 5);
        if (GS(smp[map], s)) glBindSampler((GLuint)map, s);
    }
}

static void tev_regs(float *out, uint32_t (*r)[2], int konst) {
    for (int i = 0; i < 4; i++) {
        uint32_t ra = r[i][0], bg = r[i][1];
        int32_t R = ra & 0x7FF, A = (ra >> 12) & 0x7FF, B = bg & 0x7FF, G = (bg >> 12) & 0x7FF;
        if (!konst) { R = (R << 21) >> 21; A = (A << 21) >> 21; B = (B << 21) >> 21; G = (G << 21) >> 21; }
        else { R &= 255; A &= 255; B &= 255; G &= 255; }
        out[4 * i] = R / 255.f; out[4 * i + 1] = G / 255.f; out[4 * i + 2] = B / 255.f; out[4 * i + 3] = A / 255.f;
    }
}

static uint64_t t_decode, t_tex, t_gl;
int gxr_perf;   /* --perf: time decode/texture/GL per frame (clock calls are slow on the Android emulator) */
#define TNOW() (gxr_perf ? host_ticks_ns() : 0)

/* Batching: draws are appended to one buffer while no render state changed (gxr_dirty is set
   by any changed BP register and by XF viewport writes; matrices, lighting and texgen travel
   with the batch: applied on the CPU, or snapshotted in the constant stream on the GPU path).
   A state change, an EFB copy, a full buffer or a full constant stream flushes it. */
int gxr_dirty = 1;
static int bn_v, bn_i; static GLenum bmode;
#define BATCH_MAX_V 65535   /* 16-bit indices */

static int bn_tex = -1;   /* texture coordinates per vertex in this batch */
static void set_layout(int ntex, GLintptr at) {   /* at: the batch's offset in the vertex buffer */
    static int now = -1;
    int gpu = !gxr_cpu_tl;
    #define AT(o) (void *)(at + (GLintptr)(o))
    if (gpu) {
        GLsizei st = (GLsizei)GG_STRIDE(ntex);
        glVertexAttribPointer(0, 4, GL_FLOAT, 0, st, AT(offsetof(GG, pos)));
        glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, 1, st, AT(offsetof(GG, c0)));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, 1, st, AT(offsetof(GG, c1)));
        glVertexAttribPointer(11, 4, GL_FLOAT, 0, st, AT(offsetof(GG, nrm)));
        for (int t = 0; t < ntex; t++) glVertexAttribPointer(3 + t, 4, GL_FLOAT, 0, st, AT(offsetof(GG, tc) + 16 * t));
    } else {
        GLsizei st = (GLsizei)GV_STRIDE(ntex);
        glVertexAttribPointer(0, 4, GL_FLOAT, 0, st, AT(offsetof(GV, pos)));
        glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, 1, st, AT(offsetof(GV, c0)));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, 1, st, AT(offsetof(GV, c1)));
        for (int t = 0; t < ntex; t++) glVertexAttribPointer(3 + t, 3, GL_FLOAT, 0, st, AT(offsetof(GV, tc) + 12 * t));
    }
    #undef AT
    if (now == ntex * 2 + gpu) return;
    if (gpu) glEnableVertexAttribArray(11); else glDisableVertexAttribArray(11);
    for (int t = 0; t < 8; t++) if (t < ntex) glEnableVertexAttribArray(3 + t); else glDisableVertexAttribArray(3 + t);
    now = ntex * 2 + gpu;
}
/* Stream buffers: each batch appends its vertices, indices and constants. A buffer is orphaned only
   when it is full, so a range the GPU may still read is never written again (unsynchronized maps are
   safe), and the driver makes no new buffer per batch. keep: bytes from the offset that must fit
   (the uniform range bound for the batch is longer than what it writes; it reads only what it wrote). */
static GLintptr ring_put(Ring *r, const void *src, GLsizeiptr n, GLsizeiptr keep, GLsizeiptr align) {
    GLintptr o = (r->off + align - 1) / align * align;
    if (o + keep > r->size) {
        if (keep > r->size) r->size = keep * 2;
        glBufferData(r->tgt, r->size, NULL, GL_STREAM_DRAW);
        o = 0;
    }
    void *p = n > 0 ? glMapBufferRange(r->tgt, o, n, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT) : NULL;
    if (p) { memcpy(p, src, (size_t)n); if (!glUnmapBuffer(r->tgt)) p = NULL; }   /* unmap failed: the store was lost */
    if (!p && n > 0) glBufferSubData(r->tgt, o, n, src);
    r->off = o + n;
    return o;
}
static void flush(void) {
    if (bn_i) {
        uint64_t t = TNOW();
        GLsizeiptr vn = (GLsizeiptr)((gxr_cpu_tl ? GV_STRIDE(bn_tex) : GG_STRIDE(bn_tex)) * bn_v);
        glBindBuffer(GL_ARRAY_BUFFER, rv.id);
        set_layout(bn_tex, ring_put(&rv, verts, vn, vn, 16));
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ri.id);
        GLintptr io = ring_put(&ri, idx, (GLsizeiptr)2 * bn_i, (GLsizeiptr)2 * bn_i, 4);
        if (!gxr_cpu_tl) {
            glBindBuffer(GL_UNIFORM_BUFFER, ru.id);
            GLintptr uo = ring_put(&ru, cst, (GLsizeiptr)cst_n * 16, (GLsizeiptr)cst_cap * 16, ubo_align);
            glBindBufferRange(GL_UNIFORM_BUFFER, 0, ru.id, uo, (GLsizeiptr)cst_cap * 16);
        }
        glDrawElements(bmode, bn_i, GL_UNSIGNED_SHORT, (void *)io);
        gxr_draws++;
        t_gl += TNOW() - t;
    }
    bn_v = bn_i = 0;
    if (cst_n) {   /* every slot is stale now */
        cst_n = 0;
        if (!++epoch) { epoch = 1; memset(m_ep, 0, sizeof m_ep); memset(p_ep, 0, sizeof p_ep); l_ep = rec_ep = 0; }
    }
}

static void note_unhandled(void) {
    static int fog, ind, ztex;
    /* fog type: BP 0xF1 (FOG_PARAM3) bits 21-23 */
    if (!fog && ((bp_reg[0xF1] >> 21) & 7)) { fog = 1; logf_("gxr: game uses fog (type %u), not drawn yet\n", (bp_reg[0xF1] >> 21) & 7); }
    if (!ind && ((bp_reg[0x00] >> 16) & 7)) { ind = 1; logf_("gxr: game uses %u indirect stages, not drawn yet\n", (bp_reg[0x00] >> 16) & 7); }
    if (!ztex && (bp_reg[0xF5] & 3)) { ztex = 1; logf_("gxr: game uses Z textures (op %u), not drawn yet\n", bp_reg[0xF5] & 3); }
}

static void apply_state(void) {
    uint64_t t1 = TNOW();
    note_unhandled();
    TevKey k; memset(&k, 0, sizeof k);
    k.nstages = ((bp_reg[0x00] >> 10) & 15) + 1;
    for (uint32_t n = 0; n < k.nstages; n++) { k.col[n] = bp_reg[0xC0 + 2 * n] & 0xFFFFFF; k.alp[n] = bp_reg[0xC1 + 2 * n] & 0xFFFFFF; }
    for (int i = 0; i < 8; i++) { k.tref[i] = bp_reg[0x28 + i] & 0xFFFFFF; k.ksel[i] = bp_reg[0xF6 + i] & 0xFFFFFF; }
    k.acomp = bp_reg[0xF3] & 0xFF0000;
    k.dstalpha = (bp_reg[0x42] >> 8) & 1;
    k.gpu = !gxr_cpu_tl;
    Prog *pr = get_prog(&k);
    set_state();
    uint64_t t2 = TNOW();
    bind_textures(&k);
    uint64_t t3 = TNOW(); t_tex += t3 - t2; t_gl += t2 - t1;
    if (GS(prog, pr->prog)) glUseProgram(pr->prog);
    /* uniforms are program state: compared with what this program last got */
    float f[16];
    tev_regs(f, creg, 0); if (!pr->sent || memcmp(f, pr->reg, sizeof f)) { memcpy(pr->reg, f, sizeof f); glUniform4fv(pr->u_reg, 4, f); }
    tev_regs(f, kreg, 1); if (!pr->sent || memcmp(f, pr->konst, sizeof f)) { memcpy(pr->konst, f, sizeof f); glUniform4fv(pr->u_konst, 4, f); }
    GLint ar[4] = {(GLint)(bp_reg[0xF3] & 255), (GLint)((bp_reg[0xF3] >> 8) & 255), 0, 0};
    if (!pr->sent || memcmp(ar, pr->aref, sizeof pr->aref)) { memcpy(pr->aref, ar, sizeof pr->aref); glUniform4iv(pr->u_aref, 1, ar); }
    float da[4] = {(bp_reg[0x42] & 255) / 255.f, 0, 0, 0};
    if (!pr->sent || da[0] != pr->dsta) { pr->dsta = da[0]; glUniform4fv(pr->u_dsta, 1, da); }
    pr->sent = 1;
    t_gl += TNOW() - t3;
}

void gxr_draw(int op, int cnt, const uint8_t *p) {
    if (!ready() || cnt <= 0) return;
    int prim = (op >> 3) & 7;
    GLenum mode = prim == 5 || prim == 6 ? GL_LINES : prim == 7 ? GL_POINTS : GL_TRIANGLES;
    int ntex = xf_reg[0x3F] & 15; if (ntex > 8) ntex = 8;
    if (gxr_dirty || mode != bmode || ntex != bn_tex || bn_v + cnt > BATCH_MAX_V ||
        (!gxr_cpu_tl && cst_n + CST_DRAW_WORST > cst_cap)) {
        flush();
        if (gxr_dirty) { apply_state(); gxr_dirty = 0; }
        bmode = mode; bn_tex = ntex;
    }
    uint64_t t0 = TNOW();
    int base = bn_v;
    if (!gxr_cpu_tl && !gxr_vtx_check) decode_gpu(op & 7, cnt, p, base);
    else {
        int n0 = decode_vertices(op & 7, cnt, p, base);
        if (!gxr_cpu_tl) {   /* --vtx-check: decode_gpu must write the same bytes */
            static uint8_t *ref; static size_t ref_cap; static uint64_t nd, nbad;
            size_t st = GG_STRIDE(ntex), len = st * (size_t)cnt;
            if (len > ref_cap) { ref_cap = len * 2; ref = realloc(ref, ref_cap); if (!ref) fatal("oom"); }
            memcpy(ref, verts + st * (size_t)base, len);
            memset(verts + st * (size_t)base, 0xA5, len);   /* a byte decode_gpu skips shows up */
            int cn = cst_n, n1 = decode_gpu(op & 7, cnt, p, base);   /* slots are cached now: no new ones */
            nd++;
            if (n1 != n0 || cst_n != cn || memcmp(ref, verts + st * (size_t)base, len)) {
                if (nbad++ < 8) logf_("vtx-check: MISMATCH draw %llu fmt %d cnt %d bytes %d/%d vcd %08x %08x vat %08x %08x %08x\n",
                                      (unsigned long long)nd, op & 7, cnt, n0, n1, cp_reg[0x50], cp_reg[0x60], cp_reg[0x70 + (op & 7)], cp_reg[0x80 + (op & 7)], cp_reg[0x90 + (op & 7)]);
            }
            if ((nd & 0xFFFF) == 0) logf_("vtx-check: %llu draws, %llu mismatches\n", (unsigned long long)nd, (unsigned long long)nbad);
        }
    }
    t_decode += TNOW() - t0;
    if (bn_i + cnt * 3 + 6 > idx_cap) { idx_cap = (bn_i + cnt * 3 + 6) * 2; idx = realloc(idx, (size_t)idx_cap * sizeof *idx); if (!idx) fatal("oom"); }
    uint16_t *o = idx + bn_i; uint32_t b = (uint32_t)base;
    switch (prim) {
    case 0: case 1:   /* quads */
        for (int q = 0; q + 3 < cnt; q += 4) { *o++ = b + q; *o++ = b + q + 1; *o++ = b + q + 2; *o++ = b + q; *o++ = b + q + 2; *o++ = b + q + 3; }
        break;
    case 2: for (int i = 0; i + 2 < cnt; i += 3) { *o++ = b + i; *o++ = b + i + 1; *o++ = b + i + 2; } break;
    case 3: for (int i = 0; i + 2 < cnt; i++) {   /* strip: keep the winding */
                if (i & 1) { *o++ = b + i + 1; *o++ = b + i; *o++ = b + i + 2; }
                else { *o++ = b + i; *o++ = b + i + 1; *o++ = b + i + 2; } }
            break;
    case 4: for (int i = 1; i + 1 < cnt; i++) { *o++ = b; *o++ = b + i; *o++ = b + i + 1; } break;
    case 5: for (int i = 0; i + 1 < cnt; i += 2) { *o++ = b + i; *o++ = b + i + 1; } break;
    case 6: for (int i = 0; i + 1 < cnt; i++) { *o++ = b + i; *o++ = b + i + 1; } break;
    default: for (int i = 0; i < cnt; i++) *o++ = b + i; break;
    }
    bn_i = (int)(o - idx);
    bn_v += cnt;
}

/* ---------------------------------------------------------------- --tl-compare N
   Every Nth frame: the GX state and the EFB are saved at the frame's start and its commands
   recorded (gx.c); at its XFB copy the frame is replayed from the start state through the CPU
   path and then the GPU path, both EFBs are compared (and written to --shot DIR), and the end
   state is put back. Both replays read the same RAM, so the game's timing does not matter.
   Run with --gx-sync so the game waits while the replays read its RAM. */
int tlc_every;
extern const char *shot_dir;
static struct GxSnap { uint32_t cp[256], bp[256], xm[0x1000], xr[0x100], cr[4][2], kr[4][2]; uint8_t tm[sizeof tmem]; GLuint fbo, col, dep; } *snap0, *snap1;
static int tlc_armed;
void gx_rec_start(void); void gx_rec_stop(void); void gx_replay(void);
static void efb_blit(GLuint from, GLuint to) {
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, from); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, to);
    glBlitFramebuffer(0, 0, EFB_W * SCALE, EFB_H * SCALE, 0, 0, EFB_W * SCALE, EFB_H * SCALE, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    gxr_dirty = 1; gs_lost();   /* scissor and framebuffer state go back on the next draw */
}
static void snap_save(struct GxSnap **sp) {
    if (!*sp) {
        struct GxSnap *s = calloc(1, sizeof **sp); if (!s) fatal("oom");
        glGenFramebuffers(1, &s->fbo); glGenTextures(1, &s->col); glGenTextures(1, &s->dep);
        glBindTexture(GL_TEXTURE_2D, s->col);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, EFB_W * SCALE, EFB_H * SCALE, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glBindTexture(GL_TEXTURE_2D, s->dep);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, EFB_W * SCALE, EFB_H * SCALE, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
        glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->col, 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, s->dep, 0);
        *sp = s;
    }
    struct GxSnap *s = *sp;
    memcpy(s->cp, cp_reg, sizeof s->cp); memcpy(s->bp, bp_reg, sizeof s->bp); memcpy(s->xm, xf_mem, sizeof s->xm);
    memcpy(s->xr, xf_reg, sizeof s->xr); memcpy(s->cr, creg, sizeof creg); memcpy(s->kr, kreg, sizeof kreg); memcpy(s->tm, tmem, sizeof tmem);
    efb_blit(efb_fbo, s->fbo);
}
static void snap_load(const struct GxSnap *s) {
    memcpy(cp_reg, s->cp, sizeof s->cp); memcpy(bp_reg, s->bp, sizeof s->bp); memcpy(xf_mem, s->xm, sizeof s->xm);
    memcpy(xf_reg, s->xr, sizeof s->xr); memcpy(creg, s->cr, sizeof creg); memcpy(kreg, s->kr, sizeof kreg); memcpy(tmem, s->tm, sizeof tmem);
    efb_blit(s->fbo, efb_fbo);
    memset(m_ep, 0, sizeof m_ep); memset(p_ep, 0, sizeof p_ep); l_ep = rec_ep = 0;   /* xf_mem changed under the caches */
}
static void write_ppm(const char *path, const uint8_t *px, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) fwrite(px + 4 * (size_t)i, 1, 3, f);
    fclose(f);
}
static void tl_compare(void) {
    int w = EFB_W * SCALE, h = EFB_H * SCALE, keep = gxr_cpu_tl;
    uint8_t *img[2] = {malloc((size_t)w * h * 4), malloc((size_t)w * h * 4)};
    if (!img[0] || !img[1]) fatal("oom");
    uint64_t keep_t[4] = {t_decode, t_tex, t_gl, gxr_draws};   /* replays stay out of the fps line */
    gx_rec_stop();
    snap_save(&snap1);
    for (int m = 0; m < 2; m++) {   /* 0: CPU path, 1: GPU path */
        snap_load(snap0);
        gxr_cpu_tl = !m; gxr_dirty = 1;
        gx_replay();
        flush();
        glBindFramebuffer(GL_READ_FRAMEBUFFER, efb_fbo);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, img[m]);
    }
    int maxd = 0; size_t over2 = 0, any = 0; double sum = 0;
    for (size_t i = 0; i < (size_t)w * h * 4; i++) {
        if ((i & 3) == 3) continue;   /* alpha is not shown */
        int d = abs(img[0][i] - img[1][i]);
        if (d > maxd) maxd = d;
        over2 += d > 2; any += d > 0; sum += d;
    }
    logf_("tl-compare frame %llu: max %d, channels over 2: %zu, differing: %zu of %d, mean %.4f\n",
          (unsigned long long)gxr_frames, maxd, over2, any, w * h * 3, sum / ((double)w * h * 3));
    if (shot_dir) {
        char p[1024];
        snprintf(p, sizeof p, "%s/tlc_%05llu_cpu.ppm", shot_dir, (unsigned long long)gxr_frames); write_ppm(p, img[0], w, h);
        snprintf(p, sizeof p, "%s/tlc_%05llu_gpu.ppm", shot_dir, (unsigned long long)gxr_frames); write_ppm(p, img[1], w, h);
    }
    free(img[0]); free(img[1]);
    snap_load(snap1);
    gxr_cpu_tl = keep; gxr_dirty = 1;
    t_decode = keep_t[0]; t_tex = keep_t[1]; t_gl = keep_t[2]; gxr_draws = keep_t[3];
}

/* ---------------------------------------------------------------- BP side effects */
static void efb_copy(uint32_t cmd) {
    flush();
    if ((cmd >> 14) & 1) {
        extern int gx_replaying;
        extern int gx_dl_depth;
        if (gx_replaying) return;   /* a replay ends before the frame's XFB copy */
        if (tlc_armed) {
            int in_use = 0;   /* shortcut: copy textures are not saved, so a frame that may sample one is not compared */
            for (int i = 0; i < COPYN; i++) in_use |= copies[i].tex != 0;
            tlc_armed = 0;
            if (gx_dl_depth || in_use) { gx_rec_stop(); logf_("tl-compare frame %llu: skipped (%s)\n", (unsigned long long)gxr_frames, in_use ? "EFB copy textures in use" : "XFB copy inside a display list"); }
            else tl_compare();
        }
    }
    uint32_t tl = bp_reg[0x49], wh = bp_reg[0x4A];
    int x = tl & 0x3FF, y = (tl >> 10) & 0x3FF, w = (wh & 0x3FF) + 1, h = ((wh >> 10) & 0x3FF) + 1;
    uint32_t dst = (bp_reg[0x4B] & 0xFFFFFF) << 5;
    int to_xfb = (cmd >> 14) & 1, half = (cmd >> 9) & 1;
    { static uint32_t seen; uint32_t g = (cmd >> 7) & 3; if (to_xfb && !(seen & (1u << g))) { seen |= 1u << g; logf_("gxr: XFB copy gamma setting %u\n", g); } }
    {   static uint32_t seen[8]; uint32_t f = ((cmd >> 4) & 7) | ((cmd >> 12) & 8);   /* texture copy format, bit 3 = intensity flag (bit 15) */
        if (!to_xfb && !(seen[f & 7] & (1u << (f >> 3)))) { seen[f & 7] |= 1u << (f >> 3); logf_("gxr: EFB copy to texture, format %u%s, %dx%d at %08x\n", f & 7, f & 8 ? " (intensity)" : "", w, h, (bp_reg[0x4B] & 0xFFFFFF) << 5); } }
    int ow = to_xfb ? w : (half ? w / 2 : w), oh = to_xfb ? h : (half ? h / 2 : h);
    CopyEnt *e = NULL;
    if (to_xfb) {
        static CopyEnt xfb;
        e = &xfb;
    } else {
        for (int i = 0; i < COPYN; i++) if (copies[i].tex && copies[i].addr == dst) { e = &copies[i]; break; }
        if (!e) { e = &copies[0]; for (int i = 1; i < COPYN; i++) if (!copies[i].tex || copies[i].frame < e->frame) { e = &copies[i]; if (!e->tex) break; } }
    }
    if (!e->tex || e->w != (uint32_t)ow || e->h != (uint32_t)oh) {
        if (!e->tex) glGenTextures(1, &e->tex);
        glBindTexture(GL_TEXTURE_2D, e->tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ow * SCALE, oh * SCALE, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    }
    e->addr = dst; e->w = ow; e->h = oh; e->frame = frame_no;
    static GLuint cfbo;
    if (!cfbo) glGenFramebuffers(1, &cfbo);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, efb_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, cfbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, e->tex, 0);
    glBlitFramebuffer(x * SCALE, y * SCALE, (x + w) * SCALE, (y + h) * SCALE, 0, 0, ow * SCALE, oh * SCALE, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    if (cmd & 0x800) {   /* clear the copied rectangle with the clear colour / Z, as the update masks allow */
        uint32_t ar = bp_reg[0x4F], gb = bp_reg[0x50], bm = bp_reg[0x41];
        glEnable(GL_SCISSOR_TEST);
        glScissor(x * SCALE, y * SCALE, w * SCALE, h * SCALE);
        glColorMask((bm >> 3) & 1, (bm >> 3) & 1, (bm >> 3) & 1, (bm >> 4) & 1);
        glDepthMask((bp_reg[0x40] >> 4) & 1);
        glClearColor((ar & 255) / 255.f, ((gb >> 8) & 255) / 255.f, (gb & 255) / 255.f, ((ar >> 8) & 255) / 255.f);
        glClearDepth((bp_reg[0x51] & 0xFFFFFF) / 16777215.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }
    if (to_xfb) {
        video_present(e->tex, ow * SCALE, oh * SCALE);
        frame_no++; gxr_frames++;
        {   /* frame rate once every 300 presents */
            static uint64_t t0; uint64_t t = host_ticks_ns();
            static uint64_t d0;
            if (gxr_frames % 300 == 0) {
                if (t0 && gxr_perf) logf_("fps %.1f at frame %llu: draws/frame %llu, ms/frame decode %.2f tex %.2f gl %.2f, programs %d\n", 300e9 / (double)(t - t0),
                              (unsigned long long)gxr_frames, (unsigned long long)((gxr_draws - d0) / 300), t_decode / 300e6, t_tex / 300e6, t_gl / 300e6, nprogs);
                else if (t0) logf_("fps %.1f at frame %llu: draws/frame %llu, programs %d\n", 300e9 / (double)(t - t0),
                                   (unsigned long long)gxr_frames, (unsigned long long)((gxr_draws - d0) / 300), nprogs);
                t0 = t; d0 = gxr_draws; t_decode = t_tex = t_gl = 0;
            }
        }
        gxr_after_present(e->tex, ow * SCALE, oh * SCALE);
        extern int gx_dl_depth;
        if (tlc_every && !gx_dl_depth && gxr_frames % (unsigned)tlc_every == 0) { snap_save(&snap0); gx_rec_start(); tlc_armed = 1; }
    }
    gxr_dirty = 1; gs_lost();   /* the copy and the present left other framebuffer, scissor and texture state bound */
}

/* --shot DIR: every shot_every-th presented frame is written as DIR/frame_NNNNN.ppm (at most shot_max). */
const char *shot_dir; int shot_every = 60, shot_max = 40;
void gxr_after_present(GLuint tex, int w, int h) {
    static int saved; static GLuint fbo;
    if (!shot_dir || saved >= shot_max || gxr_frames % (unsigned)shot_every) return;
    if (!fbo) glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    uint8_t *px = malloc((size_t)w * h * 4);
    if (!px) return;
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, efb_fbo);
    char path[1024]; snprintf(path, sizeof path, "%s/frame_%05llu.ppm", shot_dir, (unsigned long long)gxr_frames);
    FILE *f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) fwrite(px + 4 * ((size_t)y * w + x), 1, 3, f);   /* row 0 is the top */
        fclose(f);
        saved++;
    }
    free(px);
}

void gxr_bp(uint32_t reg, uint32_t val) {
    if (reg >= 0xE0 && reg <= 0xE7) {
        int i = (reg - 0xE0) / 2, half = (reg - 0xE0) & 1;
        uint32_t *r = (val & (1u << 23)) ? &kreg[i][half] : &creg[i][half];
        if (*r != val) { *r = val; gxr_dirty = 1; }
        return;
    }
    if (reg == 0x65) {   /* TLUT load: BP 0x64 = RAM >> 5; this: tmem >> 9 (bits 0-9), lines of 32 bytes (10-20) */
        uint32_t src = (bp_reg[0x64] & 0x1FFFFF) << 5, t = (val & 0x3FF) << 9, n = ((val >> 10) & 0x7FF) * 32;
        if (t + n <= sizeof tmem && (src & 0x01FFFFFF) + n <= 0x01800000) memcpy(tmem + t, ram(src), n);
        gxr_dirty = 1;
        return;
    }
    if (reg == 0x52) { if (ready()) efb_copy(val); return; }
}
