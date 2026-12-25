// Video Interface: retrace interrupts and framebuffer registers.
#if __has_include("game.h")
#include "game.h"
#endif
#include "../runtime.h"
#include "../gecko.h"
#include <algorithm>
#include <atomic>

static uint16_t g_vi[0x80];
static uint64_t g_frame_start;
// Two fields make a frame: 59.94 fields a second on NTSC, 50 exactly on PAL. The console's
// format is the disc's, so a PAL release is timed as it was on a PAL console (vi_set_tv_mode).
static double g_fields_per_second = 60000.0 / 1001.0;
static uint32_t g_field_half_lines = 525;
std::atomic<uint32_t> g_vi_retrace_count{0};
std::atomic<uint32_t> g_vi_xfb_addr{0};

static uint64_t field_ticks() { return (uint64_t)(TB_FREQ / g_fields_per_second); }

static void vi_update_irq() {
    bool any = false;
    for (int i = 0; i < 4; i++) {
        uint16_t hi = g_vi[(0x30 + 4 * i) >> 1];
        if ((hi & 0x8000) && (hi & 0x1000)) any = true;
    }
    pi_set_interrupt(INT_VI, any);
}

// Which field of an interlaced frame is being scanned out: 0 the first, 1 the second.
static int g_field;

static bool vi_progressive() { return (g_vi[0x02 >> 1] >> 2) & 1; }

#ifdef GCN_COVER
extern "C" { uint8_t g_cover[0x400000]; }
static void cover_dump() {
    if (g_vi_retrace_count % 60) return;
    char name[64];
    snprintf(name, sizeof(name), "t/cover_%04u.txt", (unsigned)g_vi_retrace_count / 60);
    if (FILE* f = fopen(name, "w")) {
        for (uint32_t i = 0; i < 0x400000; i++) if (g_cover[i]) fprintf(f, "%08X\n", 0x80000000u + i * 4);
        fclose(f);
    }
    memset(g_cover, 0, sizeof(g_cover));
    if (const char* m = getenv("GCN_COVER_MEM")) {   // <address>,<bytes>, hex: that memory, beside it
        unsigned at = 0, n = 0;
        snprintf(name, sizeof(name), "t/mem_%04u.bin", (unsigned)g_vi_retrace_count / 60);
        if (sscanf(m, "%x,%x", &at, &n) == 2)
            if (FILE* f = fopen(name, "wb")) { fwrite(mem_ptr(at), 1, n, f); fclose(f); }
    }
}
#endif
#ifdef GCN_CALLS
extern "C" { uint32_t g_calls[0x400000]; }
namespace gx { extern std::atomic<uint32_t> g_frames_submitted; }
static void calls_dump() {
    static uint32_t from = 0, to = 0; static int stage = -1;
    if (stage < 0) { const char* e = getenv("GCN_CALLS_AT"); stage = e && sscanf(e, "%u-%u", &from, &to) == 2 ? 0 : 2; }
    const uint32_t f = gx::g_frames_submitted.load();
    if (stage == 0 && f >= from) { memset(g_calls, 0, sizeof g_calls); stage = 1; }
    if (stage == 1 && f >= to) {
        stage = 2;
        if (FILE* o = fopen("calls.txt", "w")) {
            for (uint32_t i = 0; i < 0x400000; i++) if (g_calls[i]) fprintf(o, "%08X %u\n", 0x80000000u + i * 4, g_calls[i]);
            fclose(o);
        }
    }
}
#endif
// When the next retrace is due. On the host clock an event runs when the guest next polls,
// a little after it was due; timing each field from when its retrace ran added that delay to
// every field, and on a slow host (the Vita, 40 ms late a field) VI ran at 17 Hz instead of
// 60. Fields are timed from when they were due instead; one more than a field behind
// starts over from now rather than firing a burst. The virtual clock runs events on time.
static uint64_t g_retrace_due;

void (*g_retrace_hook)();                // called with every retrace, also while the game draws nothing (menu_row.cpp)
static void vi_retrace() {
#ifdef GCN_COVER
    cover_dump();
#endif
#ifdef GCN_CALLS
    calls_dump();
#endif
    const uint64_t now = now_ticks();
    g_frame_start = now;
    if (!clock_is_virtual() && g_retrace_due && now >= g_retrace_due && now - g_retrace_due < field_ticks())
        g_frame_start = g_retrace_due;
    g_field = vi_progressive() ? 0 : g_field ^ 1;
    g_vi_retrace_count++;
    // A mod's Gecko codes run once a frame, as they do on a console: on the first field,
    // and on every field of a progressive display, where a field is the whole frame.
    if (g_field == 0) gecko_frame();
    uint32_t tfbl = ((uint32_t)g_vi[0x1C >> 1] << 16) | g_vi[0x1E >> 1];
    g_vi_xfb_addr = (tfbl & 0x10000000) ? ((tfbl & 0xFFFFFF) << 5) : (tfbl & 0xFFFFFF);
    if (g_retrace_hook) g_retrace_hook();
    // Raise display interrupts 0 and 1 if enabled.
    for (int i = 0; i < 2; i++) {
        uint16_t& hi = g_vi[(0x30 + 4 * i) >> 1];
        if (hi & 0x1000) hi |= 0x8000;
    }
    vi_update_irq();
    g_retrace_due = g_frame_start + field_ticks();
    event_schedule(g_retrace_due, vi_retrace);
}

void vi_set_tv_mode(uint32_t mode) {
    // MPAL is a 60 Hz field like NTSC; only PAL scans 625 half-lines.
    const bool pal = mode == 1;
    g_fields_per_second = pal ? 50.0 : 60000.0 / 1001.0;
    g_field_half_lines = pal ? 625 : 525;
}

void vi_init() {
#ifdef GCN_WII
    // The system menu had the display on, in the console's own format, before the game.
    // Only a PAL one matters: the SDK starts a display that is off as NTSC by itself.
    if (g_field_half_lines == 625) {
        static const uint16_t pal[][2] = {
            {0x00, 6}, {0x04, 75 << 8 | 106}, {0x06, 432}, {0x08, 380 << 1}, {0x0A, 64 | 172 << 7},
            {0x0C, 3}, {0x0E, 35 + 287 * 2 - 2}, {0x10, 2}, {0x12, 36 + 287 * 2 - 2},
            {0x14, (uint16_t)(11 | 617 << 5)}, {0x16, (uint16_t)(13 | 619 << 5)},
            {0x18, (uint16_t)(10 | 616 << 5)}, {0x1A, (uint16_t)(12 | 618 << 5)},
            {0x30, 0x1000 | 313}, {0x32, 433}, {0x34, 0x1001}, {0x36, 1}, {0x48, 0x2828}, {0x02, 1 | 1 << 8}};
        for (auto& r : pal) g_vi[r[0] >> 1] = r[1];
    }
#endif
    event_schedule_in(field_ticks(), vi_retrace);
}

// The lines the VI scans out: ACV per field, two fields unless progressive (DCR.NIN).
uint32_t vi_display_height() {
    uint32_t acv = (g_vi[0x00 >> 1] >> 4) & 0x3FF;
    return vi_progressive() ? acv : acv * 2;
}

// Where the beam is, as the VI counts it: (vertical << 16) | horizontal, both from 1. A
// line is two half-lines of HLW (HTR0) horizontal counts each, and a field is 525 half-lines
// (524 progressive), 625 on PAL. An interlaced frame counts its lines through both fields,
// 1..525, so the second field starts half way along line 263 -- where the SDK puts the
// display interrupt that marks it, and how VIGetNextField tells the fields apart. Counting
// each field from line 1 with the horizontal count fixed at 1 made every field the first,
// and a movie player that waits for the second to start never did.
static uint32_t beam_position() {
    uint32_t hlw = g_vi[0x06 >> 1] & 0x1FF;
    if (!hlw) hlw = 429;
    uint64_t ticks = field_ticks();
    uint64_t per_field = (uint64_t)(vi_progressive() ? g_field_half_lines - 1
                                                     : g_field_half_lines) * hlw;
    uint64_t t = std::min<uint64_t>(now_ticks() - g_frame_start, ticks - 1);
    uint64_t pos = g_field * per_field + t * per_field / ticks;
    return (uint32_t)((pos / (2 * hlw) + 1) << 16 | (pos % (2 * hlw) + 1));
}

uint16_t vi_read16(uint32_t off) {
    off &= 0xFF;
    switch (off) {
    case 0x2C: return (uint16_t)(beam_position() >> 16);  // DPV: vertical count, 1-based
    case 0x2E: return (uint16_t)beam_position();          // DPH: horizontal count, 1-based
#ifdef GAME_JAPANESE
    case 0x6E: return 2;  // DTV status: no component cable; a Japanese console, whose ROM has the Shift JIS font
#else
    case 0x6E: return 0;  // DTV status: no component cable
#endif
    default: return g_vi[off >> 1];
    }
}

void vi_write16(uint32_t off, uint16_t v) {
    off &= 0xFF;
    if (getenv("GCN_VILOG") && off < 0x40 && g_vi[off >> 1] != v) fprintf(stderr, "[vi] reg %02X = %04X\n", off, v);
    g_vi[off >> 1] = v;
    if (off >= 0x30 && off < 0x40) vi_update_irq();
}
