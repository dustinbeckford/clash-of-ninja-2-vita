// Headless benchmark harness: runs the recompiled game with no graphics, audio or
// input and reports how fast the guest actually advances.
//
// This exists to compare host CPUs on equal terms. The renderer and the SDL frontend
// are left out of this target entirely (see CMakeLists), so it builds and runs
// anywhere the recompiled code builds -- including an Android/arm64 device over adb,
// which is how we judge whether a standalone headset build could sustain the game's
// frame rate before committing to an OpenGL ES port.
//
// Usage: prime_bench [--seconds=N] [--warmup=N] [path/to/game.iso]
//
// The first several seconds are boot and asset loading, which run at a different rate
// than gameplay and would otherwise skew the average. Those are reported but excluded
// from the steady-state figure, so numbers from two devices are comparable.
#include "runtime.h"
#include "platform.h"
#include "gx/render.h"
#include "input_script.h"
#include "input_log.h"
#include "hw/dtk.h"
#include "hw/pad.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

// A development tool linked into the benchmark may look at each batch.
void (*g_batch_hook)(const gx::Batch&) = nullptr;

uint32_t boot_load(const char* iso_path);
void debug_dump_threads();

// The audio subsystem this target omits is stubbed in audio_stub.cpp.

// ---------------------------------------------------------------------------
static void on_interrupt() {
    plat_watchdog(2, 2);
    debug_dump_threads();
    plat_exit_now(1);
}

static void on_fault(const void* fault_addr, int code) {
    uintptr_t a = (uintptr_t)fault_addr;
    if (a >= (uintptr_t)g_mem && a < (uintptr_t)g_mem + 0x40000000)
        fprintf(stderr, "\nFAULT: guest memory access at (addr & 0x3FFFFFFF) = %08lX\n",
                (unsigned long)(a - (uintptr_t)g_mem));
    else
        fprintf(stderr, "\nFAULT: host address %p (code %d)\n", fault_addr, code);
    plat_watchdog(2, 2);
    plat_backtrace_print();
    debug_dump_threads();
    plat_exit_now(1);
}

// GCN_BATCHHASH=<file>: a line per batch with hashes of its vertices, indices and new
// textures, for telling whether two runs drew the same frames.
static void hash_batch(const gx::Batch& b) {
    static FILE* f = getenv("GCN_BATCHHASH") ? fopen(getenv("GCN_BATCHHASH"), "w") : nullptr;
    if (!f) return;
    auto mix = [](uint64_t h, const void* p, size_t n) {
        const uint8_t* q = (const uint8_t*)p;
        for (; n >= 8; n -= 8, q += 8) { uint64_t w; memcpy(&w, q, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
        for (; n; n--, q++) h = (h ^ *q) * 0x100000001B3ull;
        return h;
    };
    uint64_t t = 1;
    for (auto& x : b.new_textures) t = mix(t, &x->hash, 8);
    static uint32_t n;
    // GCN_BATCHHASH_FLAT=1: what each corner of each triangle draws, whichever vertex holds it.
    static const bool flat = getenv("GCN_BATCHHASH_FLAT") != nullptr;
    if (flat) {
        uint64_t h = 1, corners = 0;
        for (const auto& c : b.cmds) {
            if (c.type != gx::CmdType::Draw) continue;
            const uint32_t stride = gx::packed_stride(gx::draw_ntex(b.states[c.state]));
            h = mix(h, &c.state, 4);
            for (uint32_t i = 0; i < c.count; i++, corners++) h = mix(h, b.packed.data() + (size_t)((int64_t)b.indices[c.first + i] + c.base_vertex) * stride, stride);
        }
        fprintf(f, "%u %zu %llu %zu %016llx %016llx 0\n", n++, b.cmds.size(), (unsigned long long)corners, b.new_textures.size(), (unsigned long long)h, (unsigned long long)t);
        return;
    }
    fprintf(f, "%u %zu %zu %zu %016llx %016llx %016llx\n", n++, b.cmds.size(), b.packed.size(), b.new_textures.size(),
            (unsigned long long)mix(1, b.packed.data(), b.packed.size()),
            (unsigned long long)mix(1, b.indices.data(), b.indices.size() * 4), (unsigned long long)t);
}

// GCN_BATCHSTAT=<n>: every n batches, what the renderer is given in one of them.
static void stat_batch(const gx::Batch& b) {
    static const int every = getenv("GCN_BATCHSTAT") ? atoi(getenv("GCN_BATCHSTAT")) : 0;
    static uint32_t n;
    if (!every || n++ % every) return;
    size_t draws = 0, changes = 0;
    uint32_t last = ~0u;
    for (const auto& c : b.cmds)
        if (c.type == gx::CmdType::Draw) { draws++; changes += c.state != last; last = c.state; }
    fprintf(stderr, "[batch] %u: draws %zu, state changes %zu, states %zu, vertices %u, indices %zu, textures %zu\n", n - 1,
            draws, changes, b.states.size(), b.vert_count, b.indices.size(), b.new_textures.size());
}

int main(int argc, char** argv) {
    std::string iso = GCN_DEFAULT_ISO;
    int seconds = 30;
    int warmup = 8;
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--seconds=", 10)) seconds = atoi(argv[i] + 10);
        else if (!strncmp(argv[i], "--warmup=", 9)) warmup = atoi(argv[i] + 9);
        else if (argv[i][0] != '-') iso = argv[i];
    }
    if (!plat_readable(iso.c_str())) iso = plat_find_file("rom", ".iso");
    if (!plat_readable(iso.c_str())) iso = plat_find_file("rom", ".ciso");
    if (!plat_readable(iso.c_str()) && plat_is_dir("rom/disc")) iso = "rom/disc";
    if (!plat_readable(iso.c_str())) {
        fprintf(stderr, "No game disc found. Pass the path to your .iso, or the tree tools/extract_disc.py made.\n");
        return 1;
    }

    // Quiet: per-frame DVD logging would dominate the measurement.
    for (auto& e : g_log_enabled) e = false;
    plat_install_crash_handlers(on_interrupt, on_fault);

    mem_init();
    timing_init();
    // The benchmark measures the host, so the guest runs flat out: virtual time is never
    // held back to real time here (GCN_TIMESCALE still sets a pace if one is wanted).
    if (!getenv("GCN_TIMESCALE")) clock_set_scale(0);
    // GCN_RTC=<seconds since 1970>: a fixed calendar, which games seed their random numbers from.
    if (const char* e = getenv("GCN_RTC")) rtc_set_base((time_t)atoll(e));
    input_script_init();
    // GCN_REPLAY=<dir> plays an input log back, as --replay does on the desktop: the way to
    // drive a run on a device through a recorded route, exactly, under the virtual clock.
    static std::string replay_card;
    if (const char* r = getenv("GCN_REPLAY")) {
        if (!input_replay_load(r, replay_card)) {
            fprintf(stderr, "GCN_REPLAY: no input log at %s\n", r);
            return 1;
        }
        if (!replay_card.empty()) g_memcard_path = replay_card.c_str();
    }
    uint32_t entry = boot_load(iso.c_str());
    threads_start_boot(entry);
    host_profile_start();

    printf("benchmarking %s for %d s\n", iso.c_str(), seconds);
    printf("  time   frames/s   verts/s   draws/s   edges/frame\n");
    fflush(stdout);

    using clock = std::chrono::steady_clock;
    const auto t_start = clock::now();
    auto t_mark = t_start;
    uint32_t frames_at_mark = 0;
    uint64_t edges_at_mark = 0;
    uint64_t verts = 0, verts_at_mark = 0;
    uint64_t draws = 0, draws_at_mark = 0;

    // Steady-state accounting begins once warmup has elapsed.
    bool warmed = false;
    double t_warmed = 0;
    uint32_t frames_warmed = 0;
    uint64_t verts_warmed = 0;

    for (;;) {
        // Keep a controller plugged in so the game doesn't sit in a "please connect"
        // state, and drain batches so the guest never blocks on a renderer.
        PadState p;
        p.connected = true;
        input_script_apply(p);
        pad_set_state(0, p);

        if (auto b = gx::take_batch(5)) {
            if (g_batch_hook) g_batch_hook(*b);
            hash_batch(*b);
            stat_batch(*b);
            verts += b->verts.size();
            draws += b->cmds.size();
        }

        const auto now = clock::now();
        const double elapsed = std::chrono::duration<double>(now - t_start).count();
        const double since_mark = std::chrono::duration<double>(now - t_mark).count();

        if (!warmed && elapsed >= warmup) {
            warmed = true;
            t_warmed = elapsed;
            frames_warmed = gx::g_frames_submitted.load();
            verts_warmed = verts;
        }

        if (since_mark >= 1.0) {
            const uint32_t frames = gx::g_frames_submitted.load();
            const uint64_t edges = clock_edges();
            printf("  %4.0fs   %8.1f   %7.0fk   %7.0f   %8.0fk%s\n", elapsed,
                   (frames - frames_at_mark) / since_mark,
                   (verts - verts_at_mark) / since_mark / 1000.0,
                   (draws - draws_at_mark) / since_mark,
                   frames > frames_at_mark ? (double)(edges - edges_at_mark) / (frames - frames_at_mark) / 1000.0 : 0.0,
                   warmed ? "" : "   (warmup)");
            fflush(stdout);
            edges_at_mark = edges;
            frames_at_mark = frames;
            verts_at_mark = verts;
            draws_at_mark = draws;
            t_mark = now;
        }
        if (elapsed >= seconds) break;
    }

    const double elapsed = std::chrono::duration<double>(clock::now() - t_start).count();
    const uint32_t frames = gx::g_frames_submitted.load();
    printf("\nwhole run:    %u frames in %.1f s = %.2f fps\n", frames, elapsed, frames / elapsed);
    if (warmed && elapsed > t_warmed) {
        const double sd = elapsed - t_warmed;
        const double fps = (frames - frames_warmed) / sd;
        printf("steady state: %u frames in %.1f s = %.2f fps = %.0f%% of the game's %d fps\n",
               frames - frames_warmed, sd, fps, 100.0 * fps / (double)GCN_GAME_FPS, (int)GCN_GAME_FPS);
        printf("              %.0fk vertices/s\n", (verts - verts_warmed) / sd / 1000.0);
    } else {
        printf("steady state: not measured (warmup %ds was not shorter than the %ds run)\n",
               warmup, seconds);
    }
    fflush(stdout);

    host_profile_dump();
    // Guest threads are still running in longjmp-based contexts; don't unwind them.
    plat_exit_now(0);
}
