// transform_vertex for four vertices at a time, writing the packed layout directly.
// Included by xf.cpp, whose per-draw tables it reads. transform_vertex stays the reference:
// GCN_XF_CHECK=1 runs both and reports where they differ (see transform_packed).
#if defined(__ARM_NEON)
#include <arm_neon.h>
#else
#include <immintrin.h>
#endif

typedef float V4 __attribute__((vector_size(16)));
typedef int32_t I4 __attribute__((vector_size(16)));

static inline V4 sp(float f) { return V4{f, f, f, f}; }
static inline V4 pick(I4 m, V4 a, V4 b) { return (V4)((m & (I4)a) | (~m & (I4)b)); }

#if defined(__ARM_NEON)
static inline V4 ld4(const float* p) { return (V4)vld1q_f32(p); }
static inline void st3(void* p, V4 v) {
    const float32x4_t f = (float32x4_t)v;
    vst1_u8((uint8_t*)p, vreinterpret_u8_f32(vget_low_f32(f)));
    vst1q_lane_f32((float*)((uint8_t*)p + 8), f, 2);
}
static inline void st4(void* p, V4 v) { vst1q_u8((uint8_t*)p, vreinterpretq_u8_f32((float32x4_t)v)); }
static inline V4 max4(V4 a, V4 b) { return (V4)vmaxq_f32((float32x4_t)a, (float32x4_t)b); }
static inline V4 min4(V4 a, V4 b) { return (V4)vminq_f32((float32x4_t)a, (float32x4_t)b); }
static inline I4 toint(V4 a) { return (I4)vcvtq_s32_f32((float32x4_t)a); }
static inline V4 tofloat(I4 a) { return (V4)vcvtq_f32_s32((int32x4_t)a); }
// The core has no vector division or square root: an estimate and two refinements.
static inline V4 rsqrt4(V4 a) {
    const float32x4_t x = (float32x4_t)a;
    float32x4_t e = vrsqrteq_f32(x);
    e = vmulq_f32(e, vrsqrtsq_f32(vmulq_f32(x, e), e));
    e = vmulq_f32(e, vrsqrtsq_f32(vmulq_f32(x, e), e));
    return (V4)e;
}
static inline V4 recip4(V4 a) {
    const float32x4_t x = (float32x4_t)a;
    float32x4_t e = vrecpeq_f32(x);
    e = vmulq_f32(e, vrecpsq_f32(x, e));
    e = vmulq_f32(e, vrecpsq_f32(x, e));
    return (V4)e;
}
static inline void tr4(V4& a, V4& b, V4& c, V4& d) {
    const float32x4x2_t p = vtrnq_f32((float32x4_t)a, (float32x4_t)b), q = vtrnq_f32((float32x4_t)c, (float32x4_t)d);
    a = (V4)vcombine_f32(vget_low_f32(p.val[0]), vget_low_f32(q.val[0]));
    b = (V4)vcombine_f32(vget_low_f32(p.val[1]), vget_low_f32(q.val[1]));
    c = (V4)vcombine_f32(vget_high_f32(p.val[0]), vget_high_f32(q.val[0]));
    d = (V4)vcombine_f32(vget_high_f32(p.val[1]), vget_high_f32(q.val[1]));
}
#else
static inline V4 ld4(const float* p) { return (V4)_mm_loadu_ps(p); }
static inline void st3(void* p, V4 v) { memcpy(p, &v, 12); }
static inline void st4(void* p, V4 v) { memcpy(p, &v, 16); }
static inline V4 max4(V4 a, V4 b) { return (V4)_mm_max_ps((__m128)a, (__m128)b); }
static inline V4 min4(V4 a, V4 b) { return (V4)_mm_min_ps((__m128)a, (__m128)b); }
static inline I4 toint(V4 a) { return (I4)_mm_cvttps_epi32((__m128)a); }
static inline V4 tofloat(I4 a) { return (V4)_mm_cvtepi32_ps((__m128i)a); }
static inline V4 rsqrt4(V4 a) { return sp(1.0f) / (V4)_mm_sqrt_ps((__m128)a); }
static inline V4 recip4(V4 a) { return sp(1.0f) / a; }
static inline void tr4(V4& a, V4& b, V4& c, V4& d) {
    __m128 x = (__m128)a, y = (__m128)b, z = (__m128)c, w = (__m128)d;
    _MM_TRANSPOSE4_PS(x, y, z, w);
    a = (V4)x; b = (V4)y; c = (V4)z; d = (V4)w;
}
#endif

struct V4x3 { V4 x, y, z; };
static inline V4 dot4(const V4x3& a, const V4x3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline V4 dotc(const V4x3& a, Vec3 b) { return a.x * sp(b.x) + a.y * sp(b.y) + a.z * sp(b.z); }
static inline V4 quad4(Vec3 k, V4 x) { return sp(k.x) + x * (sp(k.y) + x * sp(k.z)); }
// 1/sqrt(a), and zero where a is not above zero: a null vector stays null.
static inline V4 inv_len(V4 d2) {
    const I4 ok = d2 > sp(0);
    return pick(ok, rsqrt4(pick(ok, d2, sp(1.0f))), sp(0));
}
static inline V4 ratio(V4 num, V4 den) {
    const I4 ok = den != sp(0);
    return pick(ok, num * recip4(pick(ok, den, sp(1.0f))), sp(0));
}

// How much of light i reaches each vertex, for one channel's diffuse and attenuation modes.
static inline V4 light_factor(uint32_t ctrl, int i, const V4x3& pos, const V4x3& nrm) {
    const uint32_t diff = (ctrl >> 7) & 3, attn = (ctrl >> 9) & 3;
    if (!(g_lights_loaded & (1u << i))) { load_light(i); g_lights_loaded |= 1u << i; }
    const LightParams& L = g_lights[i];
    const V4x3 d = {sp(L.pos.x) - pos.x, sp(L.pos.y) - pos.y, sp(L.pos.z) - pos.z};
    const V4 d2 = dot4(d, d), inv = inv_len(d2);
    const V4 nd = dot4(d, nrm) * inv;
    V4 a = sp(1.0f);
    if (attn == 1) {
        const V4 h = pick(nd >= sp(0), max4(sp(0), dotc(nrm, L.dir)), sp(0));
        a = ratio(max4(sp(0), quad4(L.cosatt, h)), quad4(diff == 0 ? L.distatt : L.distatt_n, h));
    } else if (attn == 3) {
        const V4 c = max4(sp(0), dotc(d, L.dir) * inv);
        const V4 den = sp(L.distatt.x) + sp(L.distatt.y) * (d2 * inv) + sp(L.distatt.z) * d2;
        a = ratio(max4(sp(0), quad4(L.cosatt, c)), den);
    }
    if (diff == 1) return a * nd;
    if (diff == 2) return a * max4(sp(0), nd);
    return a;
}

static inline uint32_t light_mask(uint32_t ctrl) { return ((ctrl >> 2) & 0xF) | (((ctrl >> 11) & 0xF) << 4); }
static inline V4 unit4(V4 v) { return min4(max4(v, sp(0)), sp(1.0f)); }

// One colour channel of four vertices, as the bytes R, G, B, A in memory order.
static inline I4 color4(int ch, const InVertex* const v[4], const V4x3& pos, const V4x3& nrm) {
    const ChanParams& C = g_chan[ch];
    const uint32_t cc = C.cctrl, ac = C.actrl;
    if (!((cc | ac) & 2)) {
        const uint32_t m = tw(XF_REGS, 0x0C + ch);
        const uint32_t from_v = (cc & 1 ? 0xFFFFFF00u : 0) | (ac & 1 ? 0xFFu : 0);
        I4 r;
        for (int i = 0; i < 4; i++) r[i] = (int32_t)__builtin_bswap32((v[i]->col[ch] & from_v) | (m & ~from_v));
        return r;
    }
    V4 vc[4] = {};
    if ((cc | ac) & 0x41) {
        const I4 w = {(int32_t)v[0]->col[ch], (int32_t)v[1]->col[ch], (int32_t)v[2]->col[ch], (int32_t)v[3]->col[ch]};
        const I4 ff = {255, 255, 255, 255};
        const V4 k = sp(1.0f / 255.0f);
        vc[0] = tofloat((w >> 24) & ff) * k; vc[1] = tofloat((w >> 16) & ff) * k;
        vc[2] = tofloat((w >> 8) & ff) * k;  vc[3] = tofloat(w & ff) * k;
    }
    V4 out[4], acc[4];
    for (int k = 0; k < 4; k++) {
        const uint32_t c = k < 3 ? cc : ac;
        out[k] = c & 1 ? vc[k] : sp(C.mat[k]);
        acc[k] = c & 0x40 ? vc[k] : sp(C.amb[k]);
    }
    const uint32_t cm = cc & 2 ? light_mask(cc) : 0, am = ac & 2 ? light_mask(ac) : 0;
    const bool same = !((cc ^ ac) & 0x780);
    for (uint32_t m = cm | am; m; m &= m - 1) {
        const int i = __builtin_ctz(m);
        V4 f = sp(0);
        if ((cm >> i) & 1) {
            f = light_factor(cc, i, pos, nrm);
            const float* col = g_lights[i].col;
            for (int k = 0; k < 3; k++) acc[k] += f * sp(col[k]);
        }
        if ((am >> i) & 1) {
            if (!same || !((cm >> i) & 1)) f = light_factor(ac, i, pos, nrm);
            acc[3] += f * sp(g_lights[i].col[3]);
        }
    }
    if (cc & 2) for (int k = 0; k < 3; k++) out[k] *= unit4(acc[k]);
    if (ac & 2) out[3] *= unit4(acc[3]);
    I4 r = {};
    for (int k = 0; k < 4; k++) r |= toint(unit4(out[k]) * sp(255.0f) + sp(0.5f)) << (8 * k);
    return r;
}

static inline V4x3 load3(const float* a, const float* b, const float* c, const float* d) {
    V4 x = ld4(a), y = ld4(b), z = ld4(c), w = ld4(d);
    tr4(x, y, z, w);
    return {x, y, z};
}
static inline V4x3 rows3(const float* M, const V4x3& s) {   // a 3x4 matrix
    return {sp(M[0]) * s.x + sp(M[1]) * s.y + sp(M[2]) * s.z + sp(M[3]),
            sp(M[4]) * s.x + sp(M[5]) * s.y + sp(M[6]) * s.z + sp(M[7]),
            sp(M[8]) * s.x + sp(M[9]) * s.y + sp(M[10]) * s.z + sp(M[11])};
}

// Four vertices that share their matrices; `n` of them are written.
static inline void transform4(const InVertex* const v[4], uint32_t n, uint8_t* dst, uint32_t stride, uint32_t npack, bool has_nrm) {
    if (v[0]->pnmtx != g_mtx_cached) load_matrices(v[0]->pnmtx);
    const V4x3 mpos = load3(v[0]->pos, v[1]->pos, v[2]->pos, v[3]->pos);
    const V4x3 pos = rows3(g_posmtx, mpos);
    V4x3 nrm = {sp(0), sp(0), sp(1.0f)}, mnrm = nrm;
    if (has_nrm) {
        mnrm = load3(v[0]->nrm, v[1]->nrm, v[2]->nrm, v[3]->nrm);
        const float* m = g_nrmmtx;
        nrm = {sp(m[0]) * mnrm.x + sp(m[1]) * mnrm.y + sp(m[2]) * mnrm.z,
               sp(m[3]) * mnrm.x + sp(m[4]) * mnrm.y + sp(m[5]) * mnrm.z,
               sp(m[6]) * mnrm.x + sp(m[7]) * mnrm.y + sp(m[8]) * mnrm.z};
        const V4 inv = inv_len(dot4(nrm, nrm));
        nrm = {nrm.x * inv, nrm.y * inv, nrm.z * inv};
    }
    I4 col[2] = {{-1, -1, -1, -1}, {-1, -1, -1, -1}};
    for (uint32_t ch = 0; ch < g_numcol && ch < 2; ch++) col[ch] = color4((int)ch, v, pos, nrm);

    V4 a = pos.x, b = pos.y, c = pos.z, d = (V4)col[0];
    tr4(a, b, c, d);
    const V4 pv[4] = {a, b, c, d};
    for (uint32_t i = 0; i < n; i++) {
        st4(dst + i * stride, pv[i]);
        const int32_t c1 = col[1][i];
        memcpy(dst + i * stride + 16, &c1, 4);
    }
    for (uint32_t t = 0; t < npack; t++) {
        V4x3 o = {sp(0), sp(0), sp(1.0f)};
        if (t < g_ntex) {
            const GenParams& G = g_gen[t];
            if (G.type == 0) {
                V4x3 s = {sp(0), sp(0), sp(1.0f)};
                if (G.row == 0) s = mpos;
                else if (G.row == 1) s = has_nrm ? mnrm : load3(v[0]->nrm, v[1]->nrm, v[2]->nrm, v[3]->nrm);
                else if (G.row == 3) s = load3(v[0]->bin, v[1]->bin, v[2]->bin, v[3]->bin);
                else if (G.row == 4) s = load3(v[0]->tan, v[1]->tan, v[2]->tan, v[3]->tan);
                else if (G.row >= 5 && G.row <= 12) {
                    const uint32_t k = G.row - 5, k0 = k & 6;   // a pair, so that the load stays inside the vertex
                    V4 p = ld4(v[0]->tex[k0]), q = ld4(v[1]->tex[k0]), r = ld4(v[2]->tex[k0]), w = ld4(v[3]->tex[k0]);
                    tr4(p, q, r, w);
                    s.x = k & 1 ? r : p;
                    s.y = k & 1 ? w : q;
                }
                if (G.form == 0) s.z = sp(1.0f);
                const float* M = texgen_matrix(t, v[0]->texmtx[t]);
                o.x = sp(M[0]) * s.x + sp(M[1]) * s.y + sp(M[2]) * s.z + sp(M[3]);
                o.y = sp(M[4]) * s.x + sp(M[5]) * s.y + sp(M[6]) * s.z + sp(M[7]);
                if (G.proj) o.z = sp(M[8]) * s.x + sp(M[9]) * s.y + sp(M[10]) * s.z + sp(M[11]);
                if (g_dualtex) {
                    if (G.postnorm) {
                        const V4 l2 = dot4(o, o), inv = inv_len(l2);
                        o = {o.x * inv, o.y * inv, o.z * inv};
                    }
                    o = rows3(post_matrix(t, G.post), o);
                }
            } else {   // a colour as a coordinate
                const I4 w = col[G.type == 2 ? 0 : 1], ff = {255, 255, 255, 255};
                o.x = tofloat(w & ff) * sp(1.0f / 255.0f);
                o.y = tofloat((w >> 8) & ff) * sp(1.0f / 255.0f);
            }
        }
        V4 e = o.z;
        tr4(o.x, o.y, o.z, e);
        const V4 tv[4] = {o.x, o.y, o.z, e};
        for (uint32_t i = 0; i < n; i++) st3(dst + i * stride + 20 + 12 * t, tv[i]);
    }
}

static inline bool same8(const uint8_t* a, const uint8_t* b) {
    uint32_t x[2], y[2];
    memcpy(x, a, 8);
    memcpy(y, b, 8);
    return x[0] == y[0] && x[1] == y[1];
}

static void transform_packed(const InSlot* in0, uint32_t slots, uint32_t count, uint8_t* dst, uint32_t stride, bool has_nrm) {
    const uint32_t npack = (stride - 20) / 12;
    uint8_t* const first = dst;
    auto in = [&](size_t i) -> const InVertex& { return in_at(in0, slots, i); };
    for (uint32_t i = 0; i < count;) {
        // A run of up to four under the same matrices; a short one repeats its last vertex.
        const InVertex* v[4] = {&in(i), &in(i), &in(i), &in(i)};
#ifdef __vita__
        // A vertex is far enough from the next that the core's own prefetcher never sees a
        // run: ask for the ones after this group, and for where they go.
        for (uint32_t k = i + 8; k < i + 12 && k < count; k++) {
            const char* q = (const char*)&in(k);
            __builtin_prefetch(q);
            __builtin_prefetch(q + 32);
            if (slots != kInHot) __builtin_prefetch(q + 64);
        }
        for (uint32_t k = 0; k < 4 * stride; k += 32) __builtin_prefetch(dst + 8 * stride + k, 1);
#endif
        uint32_t n = 1;
        while (n < 4 && i + n < count && in(i + n).pnmtx == in(i).pnmtx &&
               same8(in(i + n).texmtx, in(i).texmtx)) {
            for (uint32_t k = n; k < 4; k++) v[k] = &in(i + n);
            n++;
        }
        transform4(v, n, dst, stride, npack, has_nrm);
        dst += n * stride;
        i += n;
    }
    static const bool check = getenv("GCN_XF_CHECK") != nullptr;
    if (!check) return;
    static std::atomic<uint64_t> total{0}, bad{0};
    static std::atomic<int> shown{0};
    for (uint32_t i = 0; i < count; i++) {
        GpuVertex r, g;
        transform_vertex(in(i), r, has_nrm);
        memcpy(&g, &r, sizeof g);
        memcpy(&g, first + i * stride, stride);
        bool ok = true;
        auto near = [&](float x, float y, float scale) {
            if (x == y || (x != x && y != y)) return;
            if (!(fabsf(x - y) <= 1e-4f * std::max({1.0f, fabsf(x), scale}))) ok = false;
        };
        const float ps = std::max({fabsf(r.pos[0]), fabsf(r.pos[1]), fabsf(r.pos[2])});
        for (int k = 0; k < 3; k++) near(r.pos[k], g.pos[k], ps);
        for (int k = 0; k < 8; k++) if (abs((int)r.col[k / 4][k % 4] - (int)g.col[k / 4][k % 4]) > 1) ok = false;
        for (uint32_t t = 0; t < npack; t++) for (int k = 0; k < 3; k++) near(r.tex[t][k], g.tex[t][k], 1.0f);
        const uint64_t seen = ++total;
        if (!ok) {
            ++bad;
            if (shown++ < 12)
                fprintf(stderr, "[xfcheck] vertex %u of %u: pos %g %g %g / %g %g %g  col %08X %08X / %08X %08X  tex0 %g %g %g / %g %g %g  ctrl %X %X gens %u type %u row %u\n",
                        i, count, r.pos[0], r.pos[1], r.pos[2], g.pos[0], g.pos[1], g.pos[2], *(uint32_t*)r.col[0], *(uint32_t*)r.col[1],
                        *(uint32_t*)g.col[0], *(uint32_t*)g.col[1], r.tex[0][0], r.tex[0][1], r.tex[0][2], g.tex[0][0], g.tex[0][1], g.tex[0][2],
                        g_chan[0].cctrl, g_chan[0].actrl, g_ntex, g_gen[0].type, g_gen[0].row);
        }
        if (seen % 20000000 == 0) fprintf(stderr, "[xfcheck] %llu vertices checked, %llu differ\n", (unsigned long long)seen, (unsigned long long)bad.load());
    }
}
