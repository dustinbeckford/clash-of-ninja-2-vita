// The game's reverb (GAME_REVERB: one channel, 160 samples, called for each channel every
// 5 ms), the most expensive single function of a fight. The original goes sample by sample
// through three combs, two all-passes, a low-pass and a third all-pass; here each stage does
// the whole block, four samples at a time. Single precision throughout: the console rounds a
// multiply-add once and this twice, so a sample may differ in its last bit.
// GCN_REVERB_OLD=1 leaves the game's own code in; GCN_REVERB_CHECK=1 runs both and compares.
#include "game.h"
// game.h names the functions of the game that these stand in for. A game without one of them has nothing to compare with.
#ifdef GAME_ECHO
#define ECHO_OF_THE_GAME GAME_ECHO
extern "C" void GAME_ECHO(struct CPU* c);
#else
#define ECHO_OF_THE_GAME [](struct CPU*) {}
#endif
#include "runtime.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#ifndef GAME_REVERB_SCALE
#define GAME_REVERB_SCALE (GAME_REVERB_K + 4)
#endif
extern "C" void GAME_REVERB(CPU* c);
extern "C" int g_reverb_native;
int g_reverb_native = 1;

namespace {
constexpr int N = 160;

#ifdef __ARM_NEON
typedef float32x4_t V;
inline V ld_be(const uint8_t* p) { return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p))); }
inline void st_be(uint8_t* p, V v) { vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v))); }
inline V ld(const float* p) { return vld1q_f32(p); }
inline void st(float* p, V v) { vst1q_f32(p, v); }
inline V dup(float f) { return vdupq_n_f32(f); }
inline V add(V a, V b) { return vaddq_f32(a, b); }
inline V sub(V a, V b) { return vsubq_f32(a, b); }
inline V mul(V a, V b) { return vmulq_f32(a, b); }
inline V shift_in(V last, V v) { return vextq_f32(last, v, 3); }   // last[3], v[0..2]
inline float top(V v) { return vgetq_lane_f32(v, 3); }
#else
struct V { float f[4]; };
inline uint32_t sw(uint32_t v) { return __builtin_bswap32(v); }
inline V ld_be(const uint8_t* p) { V v; uint32_t u[4]; memcpy(u, p, 16); for (auto& x : u) x = sw(x); memcpy(&v, u, 16); return v; }
inline void st_be(uint8_t* p, V v) { uint32_t u[4]; memcpy(u, &v, 16); for (auto& x : u) x = sw(x); memcpy(p, u, 16); }
inline V ld(const float* p) { V v; memcpy(&v, p, 16); return v; }
inline void st(float* p, V v) { memcpy(p, &v, 16); }
inline V dup(float f) { return {{f, f, f, f}}; }
#define OP(n, o) inline V n(V a, V b) { V r; for (int i = 0; i < 4; i++) r.f[i] = a.f[i] o b.f[i]; return r; }
OP(add, +) OP(sub, -) OP(mul, *)
#undef OP
inline V shift_in(V l, V v) { return {{l.f[3], v.f[0], v.f[1], v.f[2]}}; }
inline float top(V v) { return v.f[3]; }
#endif

inline uint32_t be(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
inline void put(uint8_t* p, uint32_t v) { v = __builtin_bswap32(v); memcpy(p, &v, 4); }
inline float bef(const uint8_t* p) { uint32_t v = be(p); float f; memcpy(&f, &v, 4); return f; }
inline void putf(uint8_t* p, float f) { uint32_t v; memcpy(&v, &f, 4); put(p, v); }

// A delay line as the game keeps it: write and read positions and length in bytes, the
// buffer's address, and the sample last read.
struct Line {
    uint8_t* at; uint8_t* buf; uint32_t w, r, len; float last;
    bool open(uint8_t* p) {
        at = p; w = be(p); r = be(p + 4); len = be(p + 8);
        const uint32_t a = be(p + 12);
        last = bef(p + 16);
        if ((w | r | len | a) & 3 || len < 32 || len > 0x40000 || w >= len || r >= len) return false;
        if ((a & 0xFE000000u) != 0x80000000u || (a & 0x01FFFFFFu) + len > 0x01800000u) return false;
        const uint32_t d = w >= r ? w - r : w + len - r;
        if (d < 16) return false;       // what is read would have been written in the same four
        buf = HOST_W(a);
        return true;
    }
    void close() const { put(at, w); put(at + 4, r); putf(at + 16, last); }
    int run(int left) const {
        const int a = (int)((len - w) >> 2), b = (int)((len - r) >> 2);
        int n = a < b ? a : b;
        return n < left ? n : left;
    }
    void step(uint32_t bytes) { w += bytes; r += bytes; if (w == len) w = 0; if (r == len) r = 0; }
};

// out += what comes out of the comb; what goes in is the input and the last output, scaled.
void comb(Line& l, float k, const float* in, float* out, bool first) {
    for (int i = 0; i < N;) {
        int n = l.run(N - i);
        const int e = i + (n & ~3);
        V last = dup(l.last); const V kv = dup(k);
        const int from = i;
        for (; i < e; i += 4) {
            const V x = ld_be(l.buf + l.r);
            st_be(l.buf + l.w, add(mul(kv, shift_in(last, x)), ld(in + i)));
            st(out + i, first ? x : add(ld(out + i), x));
            last = x;
            l.w += 16; l.r += 16;
        }
        if (e != from) l.last = top(last);
        for (n &= 3; n; n--, i++) {
            putf(l.buf + l.w, k * l.last + in[i]);
            l.last = bef(l.buf + l.r);
            out[i] = first ? l.last : out[i] + l.last;
            l.w += 4; l.r += 4;
        }
        l.step(0);
    }
}

void allpass(Line& l, float g, float* x) {
    for (int i = 0; i < N;) {
        int n = l.run(N - i);
        const int e = i + (n & ~3), from = i;
        V last = dup(l.last); const V gv = dup(g);
        for (; i < e; i += 4) {
            const V rd = ld_be(l.buf + l.r), prev = shift_in(last, rd);
            const V in = add(mul(gv, prev), ld(x + i));
            st_be(l.buf + l.w, in);
            st(x + i, sub(prev, mul(gv, in)));
            last = rd;
            l.w += 16; l.r += 16;
        }
        if (e != from) l.last = top(last);
        for (n &= 3; n; n--, i++) {
            const float in = g * l.last + x[i];
            putf(l.buf + l.w, in);
            x[i] = l.last - g * in;
            l.last = bef(l.buf + l.r);
            l.w += 4; l.r += 4;
        }
        l.step(0);
    }
}

bool in_ram(uint32_t a, uint32_t size) {
    return (a & 3) == 0 && (a & 0xFE000000u) == 0x80000000u && (a & 0x01FFFFFFu) + size <= 0x01800000u;
}

bool reverb(CPU* c) {
    const uint32_t samples = c->r[3], state = c->r[4], ch = c->r[5];
    if (ch > 2 || !in_ram(samples, N * 4) || !in_ram(state, 456)) return false;
    uint8_t *p = HOST_W(state), *s = HOST_W(samples);
    Line cb[3], ap[3];
    for (int k = 0; k < 3; k++)
        if (!cb[k].open(p + 180 + ch * 60 + k * 20) || !ap[k].open(p + ch * 60 + k * 20)) return false;
    const int32_t pre = (int32_t)be(p + 420);
    uint32_t pbase = 0, ppos = 0;
    if (pre) {
        pbase = be(p + 428 + ch * 4); ppos = be(p + 440 + ch * 4);
        if (pre < 112 || pre > 0x10000 || ppos == pbase + 440 || !in_ram(pbase, (uint32_t)pre * 4) || (ppos & 3) || ppos < pbase || ppos >= pbase + (uint32_t)(pre - 1) * 4) return false;
    }
    const float g = bef(p + 360), damp = bef(p + 416);
    const float unit = bef(HOST(GAME_REVERB_K)), scale = bef(HOST(GAME_REVERB_SCALE));
    const float wet = bef(p + 412) * unit, dry = unit - wet;

    alignas(16) float in[N], delayed[N], x[N];
#ifdef __ARM_NEON
    for (int i = 0; i < N; i += 4) vst1q_f32(in + i, vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(s + i * 4)))));
#else
    for (int i = 0; i < N; i++) in[i] = (float)(int32_t)be(s + i * 4);
#endif
    const float* src = in;
    if (pre) {
        // The game's library saves the advanced position 440 bytes into the buffer and not in
        // the state, so the position never moves and the delay is one sample, whatever was
        // asked for. That is how the game sounds: kept, the stray store included.
        uint8_t* q = HOST_W(ppos);
        delayed[0] = bef(q);
        memcpy(delayed + 1, in, (N - 1) * 4);
        putf(q, in[N - 1]);
        const uint32_t next = ppos + 4;
        put(HOST_W(pbase + 440), next == pbase + (uint32_t)(pre - 1) * 4 ? pbase : next);
        src = delayed;
    }
    for (int k = 0; k < 3; k++) { comb(cb[k], bef(p + 364 + ch * 12 + k * 4), src, x, k == 0); cb[k].close(); }
    allpass(ap[0], g, x); ap[0].close();
    allpass(ap[1], g, x); ap[1].close();
    float low = bef(p + 400 + ch * 4);
    for (int i = 0; i < N; i++) x[i] = low = damp * low + x[i] * scale;
    putf(p + 400 + ch * 4, low);
    allpass(ap[2], g, x); ap[2].close();
#ifdef __ARM_NEON
    const V wv = dup(wet), dv = dup(dry);
    for (int i = 0; i < N; i += 4)
        vst1q_u8(s + i * 4, vrev32q_u8(vreinterpretq_u8_s32(vcvtq_s32_f32(add(mul(wv, ld(x + i)), mul(dv, ld(in + i)))))));
#else
    for (int i = 0; i < N; i++) {
        const float v = wet * x[i] + dry * in[i];
        put(s + i * 4, (uint32_t)(v != v ? 0 : v >= 2147483648.0f ? INT32_MAX : v < -2147483648.0f ? INT32_MIN : (int32_t)v));
    }
#endif
    return true;
}

// Both on the same input. The game's own result is the one kept, so differences do not add up.
void check(CPU* c) {
    static uint32_t blocks, refused, differ; static int32_t worst; static uint32_t state_bad; static int64_t peak;
    static uint8_t saved[6][0x40000], state0[456], mine[N * 4], state1[456], in0[N * 4];
    const uint32_t samples = c->r[3], st_a = c->r[4], ch = c->r[5];
    uint8_t *s = HOST_W(samples), *p = HOST_W(st_a);
    Line l[6]; bool ok = true;
    for (int k = 0; k < 3; k++) ok = l[k].open(p + 180 + ch * 60 + k * 20) && l[k + 3].open(p + ch * 60 + k * 20) && ok;
    const uint32_t pre = be(p + 420), pbase = be(p + 428 + ch * 4);
    static uint8_t pred[0x40000], pre_after[0x40000], after[6][0x40000];
    static float line_worst, line_peak; static uint32_t pre_bad;
    if (ok) {
        for (int k = 0; k < 6; k++) memcpy(saved[k], l[k].buf, l[k].len);
        memcpy(state0, p, 456); memcpy(in0, s, N * 4);
        if (pre && pre <= 0x10000) memcpy(pred, HOST(pbase), pre * 4);
        ok = reverb(c);
    }
    if (!ok) refused++;
    else {
        memcpy(mine, s, N * 4); memcpy(state1, p, 456);
        for (int k = 0; k < 6; k++) memcpy(after[k], l[k].buf, l[k].len);
        if (pre) memcpy(pre_after, HOST(pbase), pre * 4);
        for (int k = 0; k < 6; k++) memcpy(l[k].buf, saved[k], l[k].len);
        memcpy(p, state0, 456); memcpy(s, in0, N * 4);
        if (pre && pre <= 0x10000) memcpy(HOST_W(pbase), pred, pre * 4);
    }
    g_reverb_native = 0; GAME_REVERB(c); g_reverb_native = 2;
    blocks++;
    if (ok) {
        for (int i = 0; i < N; i++) {
            const int32_t a = (int32_t)be(mine + i * 4), b = (int32_t)be(s + i * 4), d = abs(a - b);
            if (d) differ++;
            if (d > worst) worst = d;
            if (llabs((int64_t)b) > peak) peak = llabs((int64_t)b);
        }
        for (int k = 0; k < 6; k++) { const int o = (int)(l[k].at - p); if (memcmp(state1 + o, p + o, 16) || !(fabsf(bef(state1 + o + 16) - bef(p + o + 16)) < 0.01f)) state_bad++; }
        if (memcmp(state1 + 440, p + 440, 12)) state_bad++;
        // What went into the delay lines: heard blocks later, so the samples above do not show it.
        for (int k = 0; k < 6; k++)
            for (uint32_t o = 0; o < l[k].len; o += 4) {
                const float a = bef(after[k] + o), b = bef(l[k].buf + o), d = fabsf(a - b);
                if (!(d <= line_worst)) line_worst = d;
                if (fabsf(b) > line_peak) line_peak = fabsf(b);
            }
        if (pre && memcmp(pre_after, HOST(pbase), pre * 4)) pre_bad++;
    }
    if (blocks % 3000 == 0) {
        fprintf(stderr, "[reverb] %u blocks: %u refused, %u samples differ, by at most %d of a peak of %lld; positions wrong %u; delay lines off by at most %g of %g, pre-delay wrong %u; delays %u %u %u %u %u %u, pre-delay %u\n",
                blocks, refused, differ, worst, (long long)peak, state_bad, line_worst, line_peak, pre_bad, l[0].len / 4, l[1].len / 4, l[2].len / 4, l[3].len / 4, l[4].len / 4, l[5].len / 4, pre);
        fflush(stderr);
    }
}
}  // namespace

namespace {
int mode() {
    static const int m = getenv("GCN_REVERB_OLD") ? 0 : getenv("GCN_REVERB_CHECK") ? 2 : 1;
    return m;
}
void turns(CPU* c, uint32_t n) {   // the original's loop counts these toward the next interrupt
    g_vclock.count += n;
    if (g_vclock.count >= g_vclock.limit) irq_poll(c);
}

#ifdef GAME_CROSS
// GAME_CROSS: each side of the reverb gets some of the other. f1 and f2 are the shares.
bool cross(CPU* c) {
    if (!in_ram(c->r[3], N * 4) || !in_ram(c->r[4], N * 4) || (c->fpscr & 3)) return false;
    uint8_t *l = HOST_W(c->r[3]), *r = HOST_W(c->r[4]);
    const float a = (float)c->f[2].d, b = (float)c->f[1].d, k = bef(HOST(GAME_REVERB_K));
    const float a2 = b * k, b2 = a * k;
#ifdef __ARM_NEON
    const V av = dup(a), bv = dup(b), a2v = dup(a2), b2v = dup(b2);
    // To the nearest: this unit only converts toward zero, so half is added first.
    auto put4 = [](uint8_t* p, V v) {
        const V half = vreinterpretq_f32_u32(vorrq_u32(vandq_u32(vreinterpretq_u32_f32(v), vdupq_n_u32(0x80000000u)), vreinterpretq_u32_f32(vdupq_n_f32(0.5f))));
        vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_s32(vcvtq_s32_f32(vaddq_f32(v, half)))));
    };
    for (int i = 0; i < N * 4; i += 16) {
        const V x = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(l + i)))), y = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(r + i))));
        put4(l + i, add(mul(x, av), mul(y, bv)));
        put4(r + i, add(mul(x, a2v), mul(y, b2v)));
    }
#else
    for (int i = 0; i < N * 4; i += 4) {
        const float x = (float)(int32_t)be(l + i), y = (float)(int32_t)be(r + i);
        put(l + i, (uint32_t)FCTIWZ(nearbyint(x * a + y * b)));
        put(r + i, (uint32_t)FCTIWZ(nearbyint(x * a2 + y * b2)));
    }
#endif
    return true;
}
#endif

// GAME_ECHO: an echo of each of three channels. All integers, so exactly the game's.
bool echo(CPU* c) {
    if (c->r[3] & 0xFF) return false;
    const uint32_t chans = c->r[4], st_a = c->r[5];
    if (!in_ram(chans, 12) || !in_ram(st_a, 60)) return false;
    uint8_t* st = HOST_W(st_a);
    uint8_t *line[3], *io[3];
    for (int k = 0; k < 3; k++) {
        const uint32_t len = be(st + k * 4), pos = be(st + 12 + k * 4), a = be(st + 48 + k * 4) + pos * 640, b = be(HOST(chans + k * 4));
        if (!len || len > 4096 || pos >= len || !in_ram(a, N * 4) || !in_ram(b, N * 4)) return false;
        line[k] = HOST_W(a); io[k] = HOST_W(b);
    }
    for (int k = 0; k < 3; k++) {
        const int32_t back = (int32_t)be(st + 24 + k * 4), out = (int32_t)be(st + 36 + k * 4);
#ifdef __ARM_NEON
        for (int i = 0; i < N * 4; i += 16) {
            const int32x4_t d = vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(line[k] + i))), x = vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(io[k] + i)));
            vst1q_u8(line[k] + i, vrev32q_u8(vreinterpretq_u8_s32(vaddq_s32(x, vshrq_n_s32(vmulq_n_s32(d, back), 7)))));
            vst1q_u8(io[k] + i, vrev32q_u8(vreinterpretq_u8_s32(vshrq_n_s32(vmulq_n_s32(d, out), 7))));
        }
#else
        for (int i = 0; i < N * 4; i += 4) {
            const uint32_t d = be(line[k] + i), x = be(io[k] + i);
            put(line[k] + i, x + (uint32_t)((int32_t)(d * (uint32_t)back) >> 7));
            put(io[k] + i, (uint32_t)((int32_t)(d * (uint32_t)out) >> 7));
        }
#endif
        const uint32_t len = be(st + k * 4), pos = be(st + 12 + k * 4) + 1;
        put(st + 12 + k * 4, pos % len);
    }
    return true;
}

// Ours, then the game's from the same start; the game's is kept.
template <size_t R> void check_against(CPU* c, const char* name, bool (*ours)(CPU*), void (*game)(CPU*), const uint32_t (&at)[R], uint32_t size, uint32_t* n) {
    static uint8_t before[R][640], mine[R][640];
    static uint32_t refused, differ; static int32_t worst;
    for (size_t k = 0; k < R; k++) memcpy(before[k], HOST(at[k]), size);
    const bool ok = ours(c);
    for (size_t k = 0; k < R; k++) { memcpy(mine[k], HOST(at[k]), size); memcpy(HOST_W(at[k]), before[k], size); }
    g_reverb_native = 0; game(c); g_reverb_native = 2;
    if (!ok) refused++;
    else for (size_t k = 0; k < R; k++) for (uint32_t i = 0; i < size; i += 4) {
        const int32_t d = abs((int32_t)(be(mine[k] + i) - be(HOST(at[k] + i))));
        if (d) differ++;
        if (d > worst) worst = d;
    }
    if (++*n % 3000 == 0) { fprintf(stderr, "[%s] %u blocks: %u refused, %u words differ, by at most %d\n", name, *n, refused, differ, worst); fflush(stderr); }
}
}  // namespace

#ifdef GAME_CROSS
extern "C" void GAME_CROSS(CPU* c);
#endif

extern "C" int native_reverb(CPU* c) {
    if (!mode()) { g_reverb_native = 0; return 0; }
    if (mode() == 2) { check(c); return 1; }
    if (!reverb(c)) return 0;
    turns(c, N - 1);
    return 1;
}
#ifdef GAME_CROSS
extern "C" int native_cross(CPU* c) {
    if (!mode()) { g_reverb_native = 0; return 0; }
    if (mode() == 2) {
        static uint32_t n; const uint32_t at[] = {c->r[3], c->r[4]};
        check_against(c, "cross", cross, GAME_CROSS, at, 640, &n);
        return 1;
    }
    if (!cross(c)) return 0;
    turns(c, N / 2 - 1);
    return 1;
}
#endif
extern "C" int native_echo(CPU* c) {
    if (!mode()) { g_reverb_native = 0; return 0; }
    if (mode() == 2) {
        if ((c->r[3] & 0xFF) || !in_ram(c->r[5], 60)) return 0;
        static uint32_t n, was[3], ours[3], pos_bad;
        uint32_t at[6]; const uint32_t pos = c->r[5] + 12;
        for (int k = 0; k < 3; k++) {
            was[k] = LD32(pos + k * 4);
            at[k] = LD32(c->r[4] + k * 4);
            at[k + 3] = LD32(c->r[5] + 48 + k * 4) + was[k] * 640;
        }
        check_against(c, "echo", [](CPU* x) {
            const bool ok = echo(x);
            for (int k = 0; k < 3; k++) { ours[k] = LD32(x->r[5] + 12 + k * 4); ST32(x->r[5] + 12 + k * 4, was[k]); }
            return ok;
        }, ECHO_OF_THE_GAME, at, 640, &n);
        for (int k = 0; k < 3; k++) if (ours[k] != LD32(pos + k * 4) && !(pos_bad++ % 1000)) fprintf(stderr, "[echo] position %d: %u, the game's %u\n", k, ours[k], LD32(pos + k * 4));
        return 1;
    }
    if (!echo(c)) return 0;
    turns(c, N - 1);
    return 1;
}

// Once a frame a fight runs a step of the game for each controller reading that has come in
// since, all but the last undrawn, to keep to real time. GCN_MAX_CATCHUP=<n> lets it make up at
// most n: more frames, in slow motion. Off unless asked for.
extern "C" uint32_t catchup_limit(uint32_t readings) {
    static const char* e = getenv("GCN_MAX_CATCHUP");
    static const uint32_t most = e ? (uint32_t)atoi(e) : 0xFFu;
    const uint32_t n = readings & 0xFF;
    return n > most ? most : n;
}
