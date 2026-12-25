// THPVideoDecode, the picture decoder of the Wii's film library (GAME_THP): one 640x480 picture, stored as a JPEG, into the
// three planes the game draws it from. Translated, the original managed one picture every two seconds on the Vita.
// GCN_THP_OLD=1 leaves the game's own code in; GCN_THP_CHECK=1 runs both and compares the pictures.
#include "game.h"
#include "../runtime.h"
#ifdef GAME_THP
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
extern "C" void GAME_THP(CPU* c);
extern "C" int g_thp_native;
int g_thp_native = 1;

namespace {
#ifdef __ARM_NEON
typedef float32x4_t F;
inline F add(F a, F b) { return vaddq_f32(a, b); }
inline F sub(F a, F b) { return vsubq_f32(a, b); }
inline F mul(F a, float b) { return vmulq_n_f32(a, b); }
inline F load(const float* p) { return vld1q_f32(p); }
inline void turn(F& a, F& b, F& c, F& d) {
    const float32x4x2_t x = vtrnq_f32(a, b), y = vtrnq_f32(c, d);
    a = vcombine_f32(vget_low_f32(x.val[0]), vget_low_f32(y.val[0])); b = vcombine_f32(vget_low_f32(x.val[1]), vget_low_f32(y.val[1]));
    c = vcombine_f32(vget_high_f32(x.val[0]), vget_high_f32(y.val[0])); d = vcombine_f32(vget_high_f32(x.val[1]), vget_high_f32(y.val[1]));
}
inline void store(uint8_t* p, F a, F b) {
    const float32x4_t half = vdupq_n_f32(128.0f);
    vst1_u8(p, vqmovun_s16(vcombine_s16(vqmovn_s32(vcvtq_s32_f32(vaddq_f32(a, half))), vqmovn_s32(vcvtq_s32_f32(vaddq_f32(b, half))))));
}
inline void fill(uint8_t* p, uint8_t v) { vst1q_u8(p, vdupq_n_u8(v)); vst1q_u8(p + 16, vdupq_n_u8(v)); }
#else
struct F { float v[4]; };
inline F add(F a, F b) { for (int i = 0; i < 4; i++) a.v[i] += b.v[i]; return a; }
inline F sub(F a, F b) { for (int i = 0; i < 4; i++) a.v[i] -= b.v[i]; return a; }
inline F mul(F a, float b) { for (int i = 0; i < 4; i++) a.v[i] *= b; return a; }
inline F load(const float* p) { F f; memcpy(f.v, p, 16); return f; }
inline void turn(F& a, F& b, F& c, F& d) {
    F* r[4] = {&a, &b, &c, &d};
    for (int i = 0; i < 4; i++) for (int j = 0; j < i; j++) std::swap(r[i]->v[j], r[j]->v[i]);
}
inline void store(uint8_t* p, F a, F b) {
    for (int i = 0; i < 8; i++) { const float x = (i < 4 ? a.v[i] : b.v[i - 4]) + 128.0f; p[i] = x <= 0 ? 0 : x >= 255 ? 255 : (uint8_t)x; }
}
inline void fill(uint8_t* p, uint8_t v) { memset(p, v, 32); }
#endif

struct Huff {
    uint16_t look[512];     // by the next 9 bits: length << 8 | symbol, 0 for a longer code
    int32_t last[18], delta[17];
    uint8_t sym[256];
    bool build(const uint8_t* bits, const uint8_t* s, int n) {
        memcpy(sym, s, n);
        memset(look, 0, sizeof look);
        int code = 0, k = 0;
        for (int l = 1; l <= 16; l++) {
            delta[l] = k - code;
            for (int i = 0; i < bits[l - 1]; i++, k++, code++)
                if (l <= 9) {
                    const int at = code << (9 - l);
                    if (at + (1 << (9 - l)) > 512) return false;
                    for (int j = 0; j < 1 << (9 - l); j++) look[at + j] = (uint16_t)(l << 8 | sym[k]);
                }
            last[l] = bits[l - 1] ? code - 1 : -1;
            code <<= 1;
        }
        last[17] = INT32_MAX;
        return true;
    }
};
// The codes run on without the 0 a JPEG file puts behind each FF.
struct Bits {
    const uint8_t* base;
    uint32_t at;             // in bits
    uint32_t top() const { uint32_t v; memcpy(&v, base + (at >> 3), 4); return __builtin_bswap32(v) << (at & 7); }   // 25 of them count
    int symbol(const Huff& h) {
        const uint32_t v = top(), e = h.look[v >> 23];
        if (e) { at += e >> 8; return e & 255; }
        for (int l = 10; l <= 16; l++) {
            const int32_t code = (int32_t)(v >> (32 - l));
            if (code <= h.last[l]) { at += l; return h.sym[(code + h.delta[l]) & 255]; }
        }
        return -1;
    }
    int value(int n) {
        if (!n) return 0;
        const uint32_t v = top();
        at += n;
        const int x = (int)(v >> (32 - n));
        return v >> 31 ? x : x - (1 << n) + 1;
    }
};
// Where each coefficient goes, rows and columns exchanged: the transform turns the block once.
const uint8_t ZIGZAG[64] = {0, 8, 1, 2, 9, 16, 24, 17, 10, 3, 4, 11, 18, 25, 32, 40, 33, 26, 19, 12, 5, 6, 13, 20, 27, 34, 41, 48, 56, 49, 42, 35,
                            28, 21, 14, 7, 15, 22, 29, 36, 43, 50, 57, 58, 51, 44, 37, 30, 23, 31, 38, 45, 52, 59, 60, 53, 46, 39, 47, 54, 61, 62, 55, 63};
const float SCALE[8] = {1.0f, 1.387039845f, 1.306562965f, 1.175875602f, 1.0f, 0.785694958f, 0.541196100f, 0.275899379f};

inline void eight(F* v) {    // the AAN inverse transform of four columns
    const F a = add(v[0], v[4]), b = sub(v[0], v[4]), c = add(v[2], v[6]), d = sub(mul(sub(v[2], v[6]), 1.414213562f), c);
    const F e0 = add(a, c), e3 = sub(a, c), e1 = add(b, d), e2 = sub(b, d);
    const F z13 = add(v[5], v[3]), z10 = sub(v[5], v[3]), z11 = add(v[1], v[7]), z12 = sub(v[1], v[7]);
    const F o7 = add(z11, z13), t = mul(sub(z11, z13), 1.414213562f), z5 = mul(add(z10, z12), 1.847759065f);
    const F t10 = sub(mul(z12, 1.082392200f), z5), t12 = add(mul(z10, -2.613125930f), z5);
    const F o6 = sub(t12, o7), o5 = sub(t, o6), o4 = add(t10, o5);
    v[0] = add(e0, o7); v[7] = sub(e0, o7); v[1] = add(e1, o6); v[6] = sub(e1, o6);
    v[2] = add(e2, o5); v[5] = sub(e2, o5); v[4] = add(e3, o4); v[3] = sub(e3, o4);
}
inline uint8_t level(float dc) { dc += 128.0f; return dc <= 0 ? 0 : dc >= 255 ? 255 : (uint8_t)dc; }

struct Comp { uint8_t* plane; uint32_t row; float q[64]; const Huff *dc, *ac; int pred, tq, h; };

// A block into the two tiles of 8 x 4 it covers.
bool block(Bits& b, Comp& c, uint32_t bx, uint32_t by) {
    uint8_t* lo = c.plane + by * 2 * c.row + bx * 32;
    uint8_t* hi = lo + c.row;
    const int n = b.symbol(*c.dc);
    if (n < 0 || n > 11) return false;
    c.pred += b.value(n);
    alignas(16) float x[64];
    uint32_t seen = 0;
    for (int k = 1; k < 64; k++) {
        const int s = b.symbol(*c.ac);
        if (s < 0) return false;
        const int size = s & 15;
        if (!size) { if (s != 0xF0) break; k += 15; continue; }
        k += s >> 4;
        if (k > 63) return false;
        if (!seen) memset(x, 0, sizeof x);
        const int at = ZIGZAG[k];
        seen |= at & 4 ? 3 : 1;
        x[at] = (float)b.value(size) * c.q[k];
    }
    const float dc = (float)c.pred * c.q[0];
    if (!seen) { const uint8_t v = level(dc); fill(lo, v); fill(hi, v); return true; }
    x[0] = dc;
    F l[8], r[8];
    for (int i = 0; i < 8; i++) l[i] = load(x + 8 * i);
    eight(l);
    if (seen & 2) { for (int i = 0; i < 8; i++) r[i] = load(x + 8 * i + 4); eight(r); }
    else { static const float none[4] = {}; for (int i = 0; i < 8; i++) r[i] = load(none); }
    // turned: the picture's left and right halves, a row to a vector
    turn(l[0], l[1], l[2], l[3]); turn(l[4], l[5], l[6], l[7]);
    turn(r[0], r[1], r[2], r[3]); turn(r[4], r[5], r[6], r[7]);
    F p[8] = {l[0], l[1], l[2], l[3], r[0], r[1], r[2], r[3]}, q[8] = {l[4], l[5], l[6], l[7], r[4], r[5], r[6], r[7]};
    eight(p); eight(q);
    for (int i = 0; i < 4; i++) { store(lo + 8 * i, p[i], q[i]); store(hi + 8 * i, p[i + 4], q[i + 4]); }
    return true;
}

uint32_t room(uint32_t a) {   // bytes of the console's memory from there on
    a &= 0x3FFFFFFF;
    return a < MEM1_SIZE ? MEM1_SIZE - a : a >= 0x10000000 && a < 0x10000000 + MEM2_SIZE ? 0x10000000 + MEM2_SIZE - a : 0;
}

uint32_t g_w, g_h;           // of the last picture

bool picture(CPU* c) {
    const uint32_t left = room(c->r[3]);
    if (left < 4096) return false;
    const uint8_t *file = HOST(c->r[3]), *end = file + std::min(left, 1u << 20) - 1024, *p = file;
    static float q[4][64];
    static Huff huff[8];
    static bool have_q[4], have_h[8];
    Comp comp[3];
    uint32_t w = 0, h = 0, every = 0;
    int id[3] = {};
    for (bool data = false; !data;) {
        if (p >= end || *p++ != 0xFF) return false;
        while (p < end && *p == 0xFF) p++;
        const uint8_t m = *p++;
        if (m == 0xD8) continue;
        const uint32_t len = p[0] << 8 | p[1];
        const uint8_t *s = p + 2, *e = p + len;
        if (len < 2 || e > end) return false;
        p = e;
        if (m == 0xDB)
            for (; s + 65 <= e; s += 65) {
                if (*s > 3) return false;
                for (int k = 0; k < 64; k++) q[*s][k] = (float)s[k + 1] * SCALE[ZIGZAG[k] >> 3] * SCALE[ZIGZAG[k] & 7] * 0.125f;
                have_q[*s] = true;
            }
        else if (m == 0xC4)
            while (s + 17 <= e) {
                const int t = (*s & 3) | (*s >> 4 & 1) << 2;
                int n = 0;
                for (int i = 1; i <= 16; i++) n += s[i];
                if (n > 256 || s + 17 + n > e || !huff[t].build(s + 1, s + 17, n)) return false;
                have_h[t] = true;
                s += 17 + n;
            }
        else if (m == 0xC0) {
            h = s[1] << 8 | s[2]; w = s[3] << 8 | s[4];
            if (s[0] != 8 || s[5] != 3) return false;
            for (int i = 0; i < 3; i++) {
                id[i] = s[6 + 3 * i];
                if (s[7 + 3 * i] != (i ? 0x11 : 0x22) || s[8 + 3 * i] > 3) return false;
                comp[i].tq = s[8 + 3 * i];
            }
        } else if (m == 0xDD) every = s[0] << 8 | s[1];
        else if (m == 0xDA) {
            if (s[0] != 3 || !w) return false;
            for (int i = 0; i < 3; i++) {
                const int d = s[2 + 2 * i] >> 4 & 3, a = (s[2 + 2 * i] & 3) | 4;
                if (s[1 + 2 * i] != id[i] || !have_h[d] || !have_h[a] || !have_q[comp[i].tq]) return false;
                comp[i].dc = &huff[d]; comp[i].ac = &huff[a];
            }
            data = true;
        } else if (m < 0xE0) return false;
    }
    if (!w || !h || (w & 15) || (h & 15) || w > 1024 || h > 1024) return false;
    for (int i = 0; i < 3; i++) {
        const uint32_t size = i ? w * h / 4 : w * h;
        if (room(c->r[4 + i]) < size) return false;
        comp[i].plane = HOST_W(c->r[4 + i]);
        comp[i].row = (i ? w / 2 : w) * 4;
        memcpy(comp[i].q, q[comp[i].tq], sizeof q[0]);
        comp[i].pred = 0;
    }
    Bits b{p, 0};
    const uint32_t limit = (uint32_t)(end - p) * 8;
    uint32_t left_in = every;
    for (uint32_t y = 0; y < h / 16; y++)
        for (uint32_t x = 0; x < w / 16; x++) {
            if (every && !left_in--) {
                b.at = (b.at + 7) & ~7u;
                if (b.base[b.at >> 3] == 0xFF && (b.base[(b.at >> 3) + 1] & 0xF8) == 0xD0) b.at += 16;
                left_in = every - 1;
                for (auto& k : comp) k.pred = 0;
            }
            if (b.at > limit) return false;
            if (!block(b, comp[0], 2 * x, 2 * y) || !block(b, comp[0], 2 * x + 1, 2 * y) || !block(b, comp[0], 2 * x, 2 * y + 1) ||
                !block(b, comp[0], 2 * x + 1, 2 * y + 1) || !block(b, comp[1], x, y) || !block(b, comp[2], x, y)) return false;
        }
    g_w = w; g_h = h;
    return true;
}

void check(CPU* c) {
    static uint32_t n, refused, over;
    static uint64_t px, off;
    static int worst;
    const uint32_t to[3] = {c->r[4], c->r[5], c->r[6]};
    std::vector<uint8_t> ours[3];
    const bool ok = picture(c);
    if (ok) for (int i = 0; i < 3; i++) ours[i].assign(HOST(to[i]), HOST(to[i]) + (i ? g_w * g_h / 4 : g_w * g_h));
    else refused++;
    g_thp_native = 0; GAME_THP(c); g_thp_native = 1;
    if (ok && c->r[3] == 0) for (int i = 0; i < 3; i++) for (size_t k = 0; k < ours[i].size(); k++) {
        const int d = abs((int)ours[i][k] - (int)*HOST(to[i] + (uint32_t)k));
        px++; off += d != 0; over += d > 1; worst = std::max(worst, d);
    }
    if (++n % 50 == 0 || n == 1 || n == 10) {
        fprintf(stderr, "[thp] %u pictures %ux%u: %u refused; %.4f %% of the pixels differ, %u by more than 1, at most by %d\n", n, g_w, g_h, refused,
                px ? 100.0 * off / px : 0.0, over, worst);
        fflush(stderr);
    }
}
}  // namespace

extern "C" int native_thp(CPU* c) {
    static const int mode = getenv("GCN_THP_OLD") ? 0 : getenv("GCN_THP_CHECK") ? 2 : 1;
    if (!mode) { g_thp_native = 0; return 0; }
    if (mode == 2) { check(c); return 1; }
    if (!picture(c)) return 0;      // the game's own code then says what is wrong with it
    c->r[3] = 0;
    g_vclock.count += g_w * g_h / 64;
    return 1;
}
#endif
