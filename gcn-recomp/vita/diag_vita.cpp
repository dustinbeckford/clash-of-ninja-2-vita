// Where a frame's time goes, for the overlay: a photo of the screen then says what a log
// would. And, once at start, what this console's memory, clock and locks really cost.
#include "render_vita.h"
#include "runtime.h"
#include <arm_neon.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/power.h>

void vita_stage_times(uint64_t out[5]);   // platform_vita.cpp: microseconds run by the game, command, vertex, screen and other threads
extern std::atomic<uint64_t> g_xf_wall_us, g_draw_wall_us, g_swap_wall_us;
namespace gx { extern std::atomic<uint64_t> g_stall_total[5]; }

static unsigned s_usclock_ns, s_alloc_ns;
static unsigned s_mhz, s_mem_ns, s_l2_ns, s_copy_mbs, s_lock_ns, s_clock_ns;
static uint64_t us() { return sceKernelGetProcessTimeWide(); }

static unsigned chase_ns(uint32_t bytes, uint32_t steps) {
    const uint32_t n = bytes / 64;
    std::vector<uint32_t> m(n * 16), order(n);
    for (uint32_t i = 0; i < n; i++) order[i] = i;
    uint32_t r = 12345;
    for (uint32_t i = n - 1; i; i--) { r = r * 1664525u + 1013904223u; std::swap(order[i], order[(uint64_t)r * (i + 1) >> 32]); }
    for (uint32_t i = 0; i < n; i++) m[order[i] * 16] = order[(i + 1) % n] * 16;
    uint32_t at = 0;
    for (uint32_t i = 0; i < (n < steps ? n : steps); i++) at = m[at];
    const uint64_t t = us();
    for (uint32_t i = 0; i < steps; i++) at = m[at];
    const uint64_t d = us() - t;
    asm volatile("" : : "r"(at));
    return (unsigned)(d * 1000 / steps);
}

void vita_diag_measure() {
    uint32_t x = 0;
    uint64_t t = us();
    for (int i = 0; i < 400000; i++)
        asm volatile(".rept 32\n add %0, %0, #1\n .endr" : "+r"(x));
    s_mhz = (unsigned)(400000ull * 33 / (us() - t));
    s_mem_ns = chase_ns(8 << 20, 150000);
    s_l2_ns = chase_ns(256 << 10, 200000);
    std::vector<uint8_t> a(4 << 20, 1), b(4 << 20, 2);
    t = us();
    for (int i = 0; i < 4; i++) { memcpy(a.data(), b.data(), a.size()); asm volatile("" : : "r"(a.data()) : "memory"); }
    s_copy_mbs = (unsigned)(16ull * 1048576 / (us() - t));
    static std::mutex m;
    t = us();
    for (int i = 0; i < 20000; i++) { m.lock(); m.unlock(); }
    s_lock_ns = (unsigned)((us() - t) / 20);
    t = us();
    for (int i = 0; i < 5000; i++) { const uint64_t h = host_ns(); asm volatile("" : : "r"(&h)); }
    s_clock_ns = (unsigned)((us() - t) / 5);
    t = us();
    for (int i = 0; i < 5000; i++) { const uint64_t h = us(); asm volatile("" : : "r"(&h)); }
    s_usclock_ns = (unsigned)((us() - t) / 5);
    t = us();
    for (int i = 0; i < 5000; i++) { void* volatile p = malloc(200); free(p); }
    s_alloc_ns = (unsigned)((us() - t) / 5);
    fprintf(stderr, "[diag] process time read %u ns, malloc and free %u ns\n", s_usclock_ns, s_alloc_ns);
    fprintf(stderr, "[diag] clock set %d MHz, measured %u MHz; memory %u ns, L2 %u ns, copy %u MB/s, lock pair %u ns, clock read %u ns\n",
            scePowerGetArmClockFrequency(), s_mhz, s_mem_ns, s_l2_ns, s_copy_mbs, s_lock_ns, s_clock_ns);
}

// Four lines for the overlay, over the frames since the last call.
void vita_diag_lines(char out[4][64], uint32_t frames, double secs) {
    static uint64_t run0[5], xf0, draw0, swap0, stall0[5];
    uint64_t run[5];
    vita_stage_times(run);
    if (!frames) frames = 1;
    unsigned ms[5];
    for (int i = 0; i < 5; i++) { ms[i] = (unsigned)((run[i] - run0[i]) / 1000 / frames); run0[i] = run[i]; }
    auto wall = [&](std::atomic<uint64_t>& a, uint64_t& last) { const uint64_t v = a.load(), d = v - last; last = v; return (unsigned)(d / 1000 / frames); };
    const unsigned xf = wall(g_xf_wall_us, xf0), draw = wall(g_draw_wall_us, draw0), swap = wall(g_swap_wall_us, swap0);
    unsigned st[5];
    for (int i = 0; i < 5; i++) st[i] = wall(gx::g_stall_total[i], stall0[i]);
    snprintf(out[0], 64, "R9 FPS %.1f CPU %d/%u MEM %u/%u", frames / secs, scePowerGetArmClockFrequency(), s_mhz, s_mem_ns, s_l2_ns);
    snprintf(out[1], 64, "GAME %u CMD %u VTX %u SCR %u ETC %u", ms[0], ms[1], ms[2], ms[3], ms[4]);
    snprintf(out[2], 64, "XF %u DRAW %u SWAP %u LK %u CP %u", xf, draw, swap, s_lock_ns, s_copy_mbs);
    snprintf(out[3], 64, "WAIT %u %u %u %u %u", st[0], st[1], st[2], st[3], st[4]);
}
