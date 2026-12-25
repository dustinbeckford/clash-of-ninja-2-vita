// The standard reverb of the Wii's sound library (GAME_AXFX: three channels of 96 samples, called every 3 ms), which costs a
// tenth of the game's thread. The original goes sample by sample, channel by channel; here a channel does four samples at a time.
// The same sums in the same order, in single precision as on the console, so the result is the same to the bit (NEON
// takes numbers below 1e-38 for 0). GCN_AXFX_OLD=1 leaves the game's own code in; GCN_AXFX_CHECK=1 runs both and compares.
#include "game.h"
#include "../runtime.h"
#ifdef GAME_AXFX
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
extern "C" void GAME_AXFX(CPU* c);
extern "C" int g_axfx_native;
int g_axfx_native = 1;

namespace {
constexpr uint32_t N = 96;
inline uint32_t be(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
inline void put(uint8_t* p, uint32_t v) { v = __builtin_bswap32(v); memcpy(p, &v, 4); }
inline float bef(const uint8_t* p) { uint32_t v = be(p); float f; memcpy(&f, &v, 4); return f; }
inline void putf(uint8_t* p, float f) { uint32_t v; memcpy(&v, &f, 4); put(p, v); }
// fctiwz: towards 0, held at the ends
inline int32_t whole(float f) { return f != f ? INT32_MIN : f >= 2147483648.0f ? INT32_MAX : f <= -2147483648.0f ? INT32_MIN : (int32_t)f; }

struct One {   // one sample
    typedef float F;
    static constexpr uint32_t W = 1;
    static F ld(const uint8_t* p) { return bef(p); }
    static void st(uint8_t* p, F v) { putf(p, v); }
    static F ldi(const uint8_t* p) { return (float)(int32_t)be(p); }
    static F ldi2(const uint8_t* p, const uint8_t* q) { return (float)(int32_t)(be(p) + be(q)); }
    static void sti(uint8_t* p, F v) { put(p, (uint32_t)whole(v)); }
    static F get(const float* p) { return *p; }
    static void set(float* p, F v) { *p = v; }
    static F dup(float f) { return f; }
    static F add(F a, F b) { return a + b; }
    static F sub(F a, F b) { return a - b; }
    static F mul(F a, F b) { return a * b; }
};
#ifdef __ARM_NEON
struct Four {
    typedef float32x4_t F;
    static constexpr uint32_t W = 4;
    static uint32x4_t raw(const uint8_t* p) { return vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p))); }
    static F ld(const uint8_t* p) { return vreinterpretq_f32_u32(raw(p)); }
    static void st(uint8_t* p, F v) { vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v))); }
    static F ldi(const uint8_t* p) { return vcvtq_f32_s32(vreinterpretq_s32_u32(raw(p))); }
    static F ldi2(const uint8_t* p, const uint8_t* q) { return vcvtq_f32_s32(vreinterpretq_s32_u32(vaddq_u32(raw(p), raw(q)))); }
    static void sti(uint8_t* p, F v) { vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_s32(vcvtq_s32_f32(v)))); }
    static F get(const float* p) { return vld1q_f32(p); }
    static void set(float* p, F v) { vst1q_f32(p, v); }
    static F dup(float f) { return vdupq_n_f32(f); }
    static F add(F a, F b) { return vaddq_f32(a, b); }
    static F sub(F a, F b) { return vsubq_f32(a, b); }
    static F mul(F a, F b) { return vmulq_f32(a, b); }
};
#else
typedef One Four;
#endif

struct Gains { float early, comb[2], pass, damp, bright, to_early, to_late, out, out2; };
// A channel's lines at the present position (pre: null without a pre-delay) and its samples
struct Channel { uint8_t *early, *pre, *comb[2], *pass[2]; uint8_t *io, *out2; const uint8_t* also; };

// Up to the first all-pass; `first` gets its output, `tap` the early reflection
template <class S> inline void front(const Channel& h, const Gains& g, uint32_t i, float* first, float* tap) {
    const uint32_t o = i * 4;
    typedef typename S::F F;
    const F in = h.also ? S::ldi2(h.io + o, h.also + o) : S::ldi(h.io + o);
    const F early = S::ld(h.early + o);
    S::st(h.early + o, S::add(in, S::mul(early, S::dup(g.early))));
    F x = in;
    if (h.pre) { x = S::ld(h.pre + o); S::st(h.pre + o, in); }
    S::set(tap + i, S::mul(early, S::dup(g.to_early)));
    const F a = S::ld(h.comb[0] + o), b = S::ld(h.comb[1] + o);
    S::st(h.comb[0] + o, S::add(x, S::mul(a, S::dup(g.comb[0]))));
    S::st(h.comb[1] + o, S::add(x, S::mul(b, S::dup(g.comb[1]))));
    const F p = S::ld(h.pass[0] + o), k = S::dup(g.pass);
    const F in_line = S::add(S::add(a, b), S::mul(p, k));
    S::st(h.pass[0] + o, in_line);
    S::set(first + i, S::sub(p, S::mul(in_line, k)));
}
// From the second all-pass to the output; `low` is the low-pass's
template <class S> inline void back(const Channel& h, const Gains& g, uint32_t i, const float* low, const float* tap) {
    const uint32_t o = i * 4;
    typedef typename S::F F;
    const F p = S::ld(h.pass[1] + o), k = S::dup(g.pass);
    const F in_line = S::add(S::get(low + i), S::mul(p, k));
    S::st(h.pass[1] + o, in_line);
    const F y = S::add(S::get(tap + i), S::mul(S::sub(p, S::mul(in_line, k)), S::dup(g.to_late)));
    S::sti(h.io + o, S::mul(y, S::dup(g.out)));
    if (h.out2) S::sti(h.out2 + o, S::mul(y, S::dup(g.out2)));
}

bool in_ram(uint32_t a, uint32_t len) { return !(a & 3) && (a >> 30) == 2 && phys_room(a) >= len; }

// What the call works on: 3 x (samples, also, out2) and 3 x (early, pre, comb 0 and 1, pass 0 and 1)
struct Lines { uint32_t P, io[3], also[3], out2[3], line[6][3], at[6], len[6]; bool pre; };
bool look(CPU* c, Lines& l) {
    const uint32_t P = l.P = c->r[4], ptrs = c->r[3];
    if (!in_ram(P, 232) || !in_ram(ptrs, 12) || mem_r32(P + 176)) return false;   // +176: the effect is being changed
    const uint32_t also = mem_r32(P + 216), out2 = mem_r32(P + 220);
    if ((also && !in_ram(also, 12)) || (out2 && !in_ram(out2, 12))) return false;
    static const uint8_t at[6] = {12, 40, 76, 80, 132, 136}, len[6] = {16, 44, 84, 88, 140, 144}, first[6] = {0, 28, 52, 56, 108, 112}, step[6] = {4, 4, 8, 8, 8, 8};
    l.pre = mem_r32(P + 44) != 0;
    for (int k = 0; k < 6; k++) {
        l.at[k] = mem_r32(P + at[k]); l.len[k] = mem_r32(P + len[k]);
        if (k == 1 && !l.pre) continue;
        if (l.at[k] >= l.len[k] || l.len[k] > 0x40000) return false;
        for (int ch = 0; ch < 3; ch++) {
            l.line[k][ch] = mem_r32(P + first[k] + step[k] * ch);
            if (!in_ram(l.line[k][ch], l.len[k] * 4)) return false;
        }
    }
    for (int ch = 0; ch < 3; ch++) {
        l.io[ch] = mem_r32(ptrs + 4 * ch);
        l.also[ch] = also ? mem_r32(also + 4 * ch) : 0;
        l.out2[ch] = out2 ? mem_r32(out2 + 4 * ch) : 0;
        if (!in_ram(l.io[ch], N * 4) || (also && !in_ram(l.also[ch], N * 4)) || (out2 && !in_ram(l.out2[ch], N * 4))) return false;
    }
    return true;
}

bool reverb(CPU* c) {
    Lines l;
    if (!look(c, l)) return false;
    uint8_t* const P = HOST_W(l.P);
    const float one = bef(HOST(c->r[2] + (uint32_t)GAME_AXFX_K)), mix = bef(HOST(c->r[2] + (uint32_t)GAME_AXFX_K + 4));
    Gains g;
    g.early = bef(P + 24); g.comb[0] = bef(P + 100); g.comb[1] = bef(P + 104); g.pass = bef(P + 156);
    g.damp = bef(P + 172); g.bright = one - g.damp; g.to_early = mix * bef(P + 208); g.to_late = mix * bef(P + 212);
    g.out = bef(P + 224); g.out2 = bef(P + 228);
    float low[3];
    for (int ch = 0; ch < 3; ch++) low[ch] = bef(P + 160 + 4 * ch);
    for (uint32_t done = 0; done < N;) {
        uint32_t n = N - done;      // as far as no line comes to its end
        for (int k = 0; k < 6; k++) if (k != 1 || l.pre) n = std::min(n, l.len[k] - l.at[k]);
        float first[N], tap[N];
        for (int ch = 0; ch < 3; ch++) {
            auto line = [&](int k) { return HOST_W(l.line[k][ch] + 4 * l.at[k]); };
            const Channel h = {line(0), l.pre ? line(1) : nullptr, {line(2), line(3)}, {line(4), line(5)}, HOST_W(l.io[ch] + 4 * done),
                               l.out2[ch] ? HOST_W(l.out2[ch] + 4 * done) : nullptr, l.also[ch] ? HOST(l.also[ch] + 4 * done) : nullptr};
            uint32_t i = 0;
            for (; i + Four::W <= n; i += Four::W) front<Four>(h, g, i, first, tap);
            for (; i < n; i++) front<One>(h, g, i, first, tap);
            float y = low[ch];
            for (i = 0; i < n; i++) { const float a = g.bright * first[i], b = g.damp * y; first[i] = y = a + b; }
            low[ch] = y;
            for (i = 0; i + Four::W <= n; i += Four::W) back<Four>(h, g, i, first, tap);
            for (; i < n; i++) back<One>(h, g, i, first, tap);
        }
        for (int k = 0; k < 6; k++) if (k != 1 || l.pre) { l.at[k] += n; if (l.at[k] >= l.len[k]) l.at[k] = 0; }
        done += n;
    }
    for (int ch = 0; ch < 3; ch++) putf(P + 160 + 4 * ch, low[ch]);
    static const uint8_t at[6] = {12, 40, 76, 80, 132, 136};
    for (int k = 0; k < 6; k++) if (k != 1 || l.pre) put(P + at[k], l.at[k]);
    return true;
}

void check(CPU* c) {
    static uint32_t n, refused, words, worst;
    Lines l;
    std::vector<std::pair<uint32_t, uint32_t>> part;
    if (look(c, l)) {
        part.push_back({l.P, 232});
        for (int ch = 0; ch < 3; ch++) {
            part.push_back({l.io[ch], N * 4});
            if (l.out2[ch]) part.push_back({l.out2[ch], N * 4});
            for (int k = 0; k < 6; k++) if (k != 1 || l.pre) part.push_back({l.line[k][ch], l.len[k] * 4});
        }
    }
    std::vector<std::vector<uint8_t>> was, ours;
    for (auto& p : part) was.emplace_back(HOST(p.first), HOST(p.first) + p.second);
    if (!reverb(c)) refused++;
    for (auto& p : part) ours.emplace_back(HOST(p.first), HOST(p.first) + p.second);
    for (size_t k = 0; k < part.size(); k++) memcpy(HOST_W(part[k].first), was[k].data(), was[k].size());
    g_axfx_native = 0; GAME_AXFX(c); g_axfx_native = 1;
    if (!part.empty()) for (size_t k = 0; k < part.size(); k++) for (uint32_t i = 0; i < part[k].second; i += 4) {
        const uint32_t a = be(ours[k].data() + i), b = be(HOST(part[k].first + i));
        if (a != b) { words++; worst = std::max(worst, a > b ? a - b : b - a); }
    }
    if (++n % 1000 == 0) { fprintf(stderr, "[axfx] %u blocks: %u refused, %u words differ, by at most %u\n", n, refused, words, worst); fflush(stderr); }
}
}  // namespace

extern "C" int native_axfx(CPU* c) {
    static const int mode = getenv("GCN_AXFX_OLD") ? 0 : getenv("GCN_AXFX_CHECK") ? 2 : 1;
    if (!mode) { g_axfx_native = 0; return 0; }
    if (mode == 2) { check(c); return 1; }
    if (!reverb(c)) return 0;
    g_vclock.count += N * 3 - 1;   // the loop turns the original's clock would have counted
    return 1;
}
#endif
