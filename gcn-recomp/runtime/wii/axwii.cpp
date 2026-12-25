// High-level emulation of the Wii's AX audio ucode: the GameCube's mixer (hw/ax.cpp) with a
// third auxiliary bus, 3 ms frames, voices played straight from main memory and a command
// list of its own. The Wii Remote speakers' outputs are written as silence.
#include "../runtime.h"
#ifdef GCN_WII
#include <algorithm>
#include <cstring>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#include <map>
#include <string>
namespace {
constexpr int SPMS = 32, SPF = 3 * SPMS, WM_SPF = 18;
enum { MAIN = 0, AUXA = 1, AUXB = 2, AUXC = 3 };
int32_t g_bus[4][3][SPF];              // [bus][left, right, surround]
uint16_t g_last_main = 0x8000, g_last_aux[3] = {0x8000, 0x8000, 0x8000};

// Word indices into a voice's parameter block.
enum {
    PB_NEXT = 0, PB_SRC_TYPE = 4, PB_MIXER_CONTROL = 6, PB_RUNNING = 8, PB_IS_STREAM = 9, PB_MIXER = 10,
    PB_VOL = 53, PB_VOL_DELTA = 54, PB_LOOPING = 55, PB_FORMAT = 56, PB_LOOP = 57, PB_END = 59, PB_CUR = 61,
    PB_COEFS = 63, PB_PRED_SCALE = 80, PB_YN1 = 81, PB_YN2 = 82, PB_RATIO = 83, PB_FRAC = 85, PB_LAST = 86,
    PB_LOOP_PRED_SCALE = 90, PB_LOOP_YN1 = 91, PB_LOOP_YN2 = 92, PB_LPF_ON = 93, PB_LPF_YN1 = 94, PB_LPF_A0 = 95, PB_LPF_B0 = 96,
    PB_WORDS = 97,
};
struct PB {
    uint16_t w[PB_WORDS];
    uint32_t get32(int i) const { return ((uint32_t)w[i] << 16) | w[i + 1]; }
    void set32(int i, uint32_t v) { w[i] = (uint16_t)(v >> 16); w[i + 1] = (uint16_t)v; }
};
// The lists' addresses are physical, or cached ones; both fold the same way.
uint32_t ga(uint32_t a) { a &= DMA_MASK; return a < RAM_SIZE ? 0x80000000u | a : 0x80000000u; }

// Big-endian arrays in main memory. The buffers of a list lie in one piece of it.
inline uint32_t sw32(uint32_t v) { return __builtin_bswap32(v); }
void read32(const uint8_t* p, int32_t* to, int n) {
    int i = 0;
#ifdef __ARM_NEON
    for (; i + 4 <= n; i += 4) vst1q_s32(to + i, vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(p + 4 * i))));
#endif
    for (; i < n; i++) { uint32_t v; memcpy(&v, p + 4 * i, 4); to[i] = (int32_t)sw32(v); }
}
void swap16(const void* from, void* to, int n) {
    int i = 0;
#ifdef __ARM_NEON
    for (; i + 8 <= n; i += 8) vst1q_u8((uint8_t*)to + 2 * i, vrev16q_u8(vld1q_u8((const uint8_t*)from + 2 * i)));
#endif
    for (; i < n; i++) { uint16_t v; memcpy(&v, (const uint8_t*)from + 2 * i, 2); v = __builtin_bswap16(v); memcpy((uint8_t*)to + 2 * i, &v, 2); }
}
// in[i] * vol[i] >> 15, held between -32767 and 32767
void scale(const int16_t* in, const uint16_t* vol, int32_t* out, int n) {
    int i = 0;
#ifdef __ARM_NEON
    const int32x4_t lo = vdupq_n_s32(-32767), hi = vdupq_n_s32(32767);
    for (; i + 4 <= n; i += 4) {
        const int32x4_t v = vmulq_s32(vmovl_s16(vld1_s16(in + i)), vreinterpretq_s32_u32(vmovl_u16(vld1_u16(vol + i))));
        vst1q_s32(out + i, vminq_s32(vmaxq_s32(vshrq_n_s32(v, 15), lo), hi));
    }
#endif
    for (; i < n; i++) out[i] = std::clamp((int32_t)in[i] * vol[i] >> 15, -32767, 32767);
}

struct Accel {
    PB& pb;
    uint32_t cur, end, loop;
    uint16_t fmt;
    bool stopped = false;
    // The memory the sample lies in, from the byte `from` on: looked up once, not for every byte
    const uint8_t* piece = nullptr;
    uint32_t from = 0, room = 0;
    uint8_t sample_byte(uint32_t a) {
        if (a - from >= room) {
            if (!phys_room(a)) return 0;
            from = a; room = phys_room(a); piece = phys_ptr(a);
        }
        return piece[a - from];
    }
    explicit Accel(PB& p) : pb(p), cur(p.get32(PB_CUR)), end(p.get32(PB_END)), loop(p.get32(PB_LOOP)), fmt(p.w[PB_FORMAT]) {}
    int16_t sample() {
        if (stopped) return 0;
        int32_t val = 0;
        switch (fmt) {
        case 0x00: {
            if ((cur & 15) == 0) { pb.w[PB_PRED_SCALE] = sample_byte(cur >> 1); cur += 2; }
            const uint16_t ps = pb.w[PB_PRED_SCALE];
            const int scale = 1 << (ps & 0xF), ci = (ps >> 4) & 7;
            const int32_t c1 = (int16_t)pb.w[PB_COEFS + ci * 2], c2 = (int16_t)pb.w[PB_COEFS + ci * 2 + 1];
            const uint8_t b = sample_byte(cur >> 1);
            int t = (cur & 1) ? (b & 0xF) : (b >> 4);
            if (t >= 8) t -= 16;
            val = scale * t + ((0x400 + c1 * (int16_t)pb.w[PB_YN1] + c2 * (int16_t)pb.w[PB_YN2]) >> 11);
            val = std::clamp(val, -0x7FFF, 0x7FFF);
            break;
        }
        case 0x0A: val = (int16_t)((sample_byte(cur * 2) << 8) | sample_byte(cur * 2 + 1)); break;
        case 0x19: val = (int16_t)(sample_byte(cur) << 8); break;
        default: stopped = true; return 0;
        }
        pb.w[PB_YN2] = pb.w[PB_YN1];
        pb.w[PB_YN1] = (uint16_t)val;
        if (++cur > end) {
            if (pb.w[PB_LOOPING]) {
                cur = loop;
                pb.w[PB_PRED_SCALE] = pb.w[PB_LOOP_PRED_SCALE];
                if (!pb.w[PB_IS_STREAM]) { pb.w[PB_YN1] = pb.w[PB_LOOP_YN1]; pb.w[PB_YN2] = pb.w[PB_LOOP_YN2]; }
            } else {
                // The accelerator goes on at the loop address either way, which for a sound
                // played once is a block of silence; NW4R knows a voice is done by that.
                cur = loop;
                pb.w[PB_RUNNING] = 0;
                stopped = true;
            }
        }
        return (int16_t)val;
    }
};
void mix_add(int32_t* out, const int16_t* in, PB& pb, int vol_idx, bool ramp) {
    uint16_t vol = pb.w[vol_idx];
    const uint16_t delta = ramp ? pb.w[vol_idx + 1] : 0;
    if (!vol && !delta) return;
    uint16_t v[SPMS];
    int32_t add[SPMS];
    for (int i = 0; i < SPMS; i++, vol += delta) v[i] = vol;
    scale(in, v, add, SPMS);
    for (int i = 0; i < SPMS; i++) out[i] += add[i];
    pb.w[vol_idx] = vol;
}
int g_stat_voices, g_stat_frames, g_stat_peak;

void process_voice(PB& pb, int offset) {
    if (!pb.w[PB_RUNNING]) return;
    if (!offset) g_stat_voices++;
    int16_t s[SPMS];
    Accel acc(pb);
    const uint32_t ratio = pb.get32(PB_RATIO);
    uint32_t pos = pb.w[PB_FRAC];
    int16_t* last = (int16_t*)&pb.w[PB_LAST];
    for (int i = 0; i < SPMS; i++) {
        s[i] = pb.w[PB_SRC_TYPE] == 2 ? last[3] : (int16_t)(last[2] + (((last[3] - last[2]) * (int32_t)(pos & 0xFFFF)) >> 16));
        pos += ratio;
        while (pos >= 0x10000) { last[0] = last[1]; last[1] = last[2]; last[2] = last[3]; last[3] = acc.sample(); pos -= 0x10000; }
    }
    pb.w[PB_FRAC] = (uint16_t)pos;
    pb.set32(PB_CUR, acc.cur);
    uint16_t vol[SPMS], now = pb.w[PB_VOL];
    int32_t louder[SPMS];
    for (int i = 0; i < SPMS; i++, now += pb.w[PB_VOL_DELTA]) vol[i] = now;
    pb.w[PB_VOL] = now;
    scale(s, vol, louder, SPMS);
    for (int i = 0; i < SPMS; i++) s[i] = (int16_t)louder[i];
    if (pb.w[PB_LPF_ON]) {
        int32_t y = (int16_t)pb.w[PB_LPF_YN1];
        for (int i = 0; i < SPMS; i++) {
            y = std::clamp((int32_t)(((int64_t)s[i] * pb.w[PB_LPF_A0] + (int64_t)y * pb.w[PB_LPF_B0]) >> 15), -32767, 32767);
            s[i] = (int16_t)y;
        }
        pb.w[PB_LPF_YN1] = (uint16_t)y;
    }
    const uint32_t mc = pb.get32(PB_MIXER_CONTROL);
    // Per bus: the bits for left, right, their ramp, surround and its ramp follow each other.
    static const int shift[4] = {0, 16, 21, 26};
    for (int b = 0; b < 4; b++) {
        const uint32_t m = mc >> shift[b];
        const int v = PB_MIXER + 4 * b, vs = PB_MIXER + 16 + 2 * b;
        if (m & 1) mix_add(g_bus[b][0] + offset, s, pb, v, m & 4);
        if (m & 2) mix_add(g_bus[b][1] + offset, s, pb, v + 2, m & 4);
        if (m & 8) mix_add(g_bus[b][2] + offset, s, pb, vs, m & 16);
    }
}
void process_list(uint32_t addr) {
    PB pb;
    for (int guard = 0; addr && guard < 256; guard++) {
        const uint32_t a = ga(addr);
        swap16(HOST(a), pb.w, PB_WORDS);
        // GCN_AXLOG=1: each voice whenever its sample or its state changes, to follow a sound.
        static const bool log = getenv("GCN_AXLOG") != nullptr;
        static std::map<uint32_t, std::pair<uint64_t, uint32_t>> seen;
        if (log) {
            auto& s = seen[a];
            const uint64_t id = ((uint64_t)pb.get32(PB_END) << 32 | pb.get32(PB_LOOP)) * 4 + pb.w[PB_RUNNING] * 2 + pb.w[PB_LOOPING];
            if (id != s.first)
                fprintf(stderr, "[voice] %u ms %08X run %u loop %u fmt %X type %u cur %08X end %08X loop to %08X ratio %08X\n", g_stat_frames * 3, a, pb.w[PB_RUNNING],
                        pb.w[PB_LOOPING], pb.w[PB_FORMAT], pb.w[PB_IS_STREAM], pb.get32(PB_CUR), pb.get32(PB_END), pb.get32(PB_LOOP), pb.get32(PB_RATIO));
            s.first = id;
        }
        const bool ran = pb.w[PB_RUNNING];
        for (int ms = 0; ms < 3; ms++) process_voice(pb, ms * SPMS);
        if (log && ran && !pb.w[PB_RUNNING]) fprintf(stderr, "[voice] %u ms %08X ended at %08X\n", g_stat_frames * 3, a, pb.get32(PB_CUR));
        swap16(pb.w, HOST_W(a), PB_WORDS);
        addr = pb.get32(PB_NEXT);
    }
}
void setup(uint32_t addr) {
    addr = ga(addr);
    for (auto& bus : g_bus)
        for (auto& ch : bus) {
            int32_t v = (int32_t)mem_r32(addr);
            const int16_t d = (int16_t)mem_r16(addr + 4);
            addr += 6;
            for (int32_t& x : ch) { x = v; v += d; }
        }
}
void upload(uint32_t addr, const int32_t* b) {
    uint8_t* const p = HOST_W(ga(addr));
    int i = 0;
#ifdef __ARM_NEON
    for (; i + 4 <= SPF; i += 4) vst1q_u8(p + 4 * i, vrev32q_u8(vreinterpretq_u8_s32(vld1q_s32(b + i))));
#endif
    for (; i < SPF; i++) { const uint32_t v = sw32((uint32_t)b[i]); memcpy(p + 4 * i, &v, 4); }
}
void ramp(uint16_t& last, uint16_t to, uint16_t* out) {
    const float step = ((float)to - last) / SPF;
    for (int i = 0; i < SPF; i++) out[i] = (uint16_t)(last + step * (i + 1));
    last = to;
}
void download(uint32_t addr, const uint16_t* vol, int32_t* b) {
    int32_t in[SPF];
    read32(HOST(ga(addr)), in, SPF);
    int i = 0;
#ifdef __ARM_NEON
    for (; i + 4 <= SPF; i += 4) {
        const int32x4_t v = vld1q_s32(in + i), k = vreinterpretq_s32_u32(vmovl_u16(vld1_u16(vol + i)));
        const int32x2_t l = vshrn_n_s64(vmull_s32(vget_low_s32(v), vget_low_s32(k)), 15), h = vshrn_n_s64(vmull_s32(vget_high_s32(v), vget_high_s32(k)), 15);
        vst1q_s32(b + i, vaddq_s32(vld1q_s32(b + i), vcombine_s32(l, h)));
    }
#endif
    for (; i < SPF; i++) b[i] += (int32_t)(((int64_t)in[i] * vol[i]) >> 15);
}
void mix_aux(int aux, uint16_t volume, uint32_t up, uint32_t down) {
    uint16_t vol[SPF];
    ramp(g_last_aux[aux], volume, vol);
    for (int c = 0; c < 3; c++) if (up) upload(up + 4 * SPF * c, g_bus[1 + aux][c]);
    for (int c = 0; c < 3; c++) if (down) download(down + 4 * SPF * c, vol, g_bus[MAIN][c]);
}
void mix_aux_lrsc(int aux, uint16_t volume, const uint32_t* a) {
    uint16_t vol[SPF];
    ramp(g_last_aux[aux], volume, vol);
    for (int c = 0; c < 3; c++) upload(a[0] + 4 * SPF * c, g_bus[1 + aux][c]);
    upload(a[1], g_bus[AUXC][aux]);
    for (int c = 0; c < 3; c++) download(a[2 + c], vol, g_bus[MAIN][c]);
    download(a[5], vol, g_bus[AUXC][aux]);
}
void output(uint16_t volume, uint32_t surround, uint32_t lr, bool with_auxc) {
    uint16_t vol[SPF];
    ramp(g_last_main, volume, vol);
    upload(surround, g_bus[MAIN][2]);
    if (with_auxc) upload(surround + 4 * SPF, g_bus[AUXC][2]);
    int16_t pairs[2 * SPF];   // right, left
    for (int c = 0; c < 2; c++) {
        const int32_t* const b = g_bus[MAIN][c];
        for (int i = 0; i < SPF; i++) pairs[2 * i + 1 - c] = (int16_t)std::clamp<int64_t>(((int64_t)b[i] * vol[i]) >> 15, -32767, 32767);
    }
    static const bool stats = getenv("GCN_AXSTATS") != nullptr;
    if (stats) for (int16_t s : pairs) g_stat_peak = std::max(g_stat_peak, std::abs((int)s));
    swap16(pairs, HOST_W(ga(lr)), 2 * SPF);
    if (++g_stat_frames % 600 == 0 && stats) {
        fprintf(stderr, "[ax] frames=%d voices=%d peak=%d\n", g_stat_frames, g_stat_voices, g_stat_peak);
        g_stat_peak = 0;
    }
    g_stat_voices = 0;
}
}  // namespace

void axwii_process_cmdlist(uint32_t addr, uint16_t size) {
    addr = ga(addr);
    uint32_t p = addr;
    const uint32_t end = addr + 2 * size + 64;
    auto rd = [&] { const uint16_t v = mem_r16(p); p += 2; return v; };
    auto rd32 = [&] { const uint32_t hi = rd(); return (hi << 16) | rd(); };
    for (int guard = 0; guard < 256 && p < end; guard++) {
        const uint16_t cmd = rd();
        switch (cmd) {
        case 0x0: setup(rd32()); break;
        case 0x1: case 0x2: case 0x3: {      // add to left and right, subtract, or add and subtract
            const uint32_t a = ga(rd32());
            int32_t in[SPF];
            read32(HOST(a), in, SPF);
            for (int i = 0; i < SPF; i++) {
                const int32_t v = in[i];
                g_bus[MAIN][0][i] += cmd == 2 ? -v : v;
                g_bus[MAIN][1][i] += cmd == 1 ? v : -v;
            }
            break;
        }
        case 0x4: process_list(rd32()); break;
        case 0x5: case 0x6: case 0x7: { const uint16_t v = rd(); const uint32_t up = rd32(), down = rd32(); mix_aux(cmd - 5, v, up, down); break; }
        case 0x8: case 0x9: { const uint16_t v = rd(); uint32_t a[6]; for (uint32_t& x : a) x = rd32(); mix_aux_lrsc(cmd - 8, v, a); break; }
        case 0xA: p += 8; break;             // the compressor: only acts on peaks above full scale
        case 0xB: case 0xC: { const uint16_t v = rd(); const uint32_t s = rd32(), lr = rd32(); output(v, s, lr, cmd == 0xC); break; }
        case 0xD: for (int i = 0; i < 4; i++) { const uint32_t a = ga(rd32()); for (int k = 0; k < WM_SPF; k++) mem_w16(a + 2 * k, 0); } break;
        case 0xE: return;
        default: {
            static int reported;
            if (reported++ < 2) {
                std::string words;
                for (uint32_t q = addr; q < addr + 2 * size && q < addr + 160; q += 2) { char b[8]; snprintf(b, sizeof b, "%04X ", mem_r16(q)); words += b; }
                fprintf(stderr, "[ax] unknown Wii command %04X at +%X (%u words): %s\n", cmd, (unsigned)(p - 2 - addr), size, words.c_str());
            }
            return;
        }
        }
    }
}
#endif
