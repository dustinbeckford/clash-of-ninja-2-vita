// PC only: samples the runtime's threads from guest frame GCN_SAMPLE_FROM on and writes
// "<thread> <offset in the image>" lines to samples.txt. For finding what to make cheaper
// for the Vita; tools in the project root turn it into a table.
#include "platform.h"
#include "gx/render.h"
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#include <windows.h>
static struct Sampler {
    Sampler() {
        const char* e = getenv("GCN_SAMPLE_FROM");
        if (!e) return;
        const uint32_t from = (uint32_t)atoi(e);
        std::thread([from] {
            while (gx::g_frames_submitted.load() < from) Sleep(1);
            struct S { const char* n; uintptr_t pc; };
            std::vector<S> out;
            out.reserve(400000);
            const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
            std::vector<std::pair<const char*, HANDLE>> th;
            for (auto& t : plat_threads())
                if (HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, (DWORD)t.tid)) th.push_back({t.name, h});
            const uint32_t f0 = gx::g_frames_submitted.load();
            for (int i = 0; i < 4000; i++) {
                for (auto& t : th) {
                    if (SuspendThread(t.second) == (DWORD)-1) continue;
                    CONTEXT c{};
                    c.ContextFlags = CONTEXT_CONTROL;
                    const bool ok = GetThreadContext(t.second, &c);
                    ResumeThread(t.second);
                    if (ok) out.push_back({t.first, (uintptr_t)c.Rip - base});
                }
                Sleep(1);
            }
            if (FILE* f = fopen("samples.txt", "w")) {
                fprintf(f, "# frames %u\n", gx::g_frames_submitted.load() - f0);
                for (auto& s : out) fprintf(f, "%s %llx\n", s.n, (unsigned long long)s.pc);
                fclose(f);
            }
        }).detach();
    }
} g_sampler;

// GCN_CPU_WINDOW=<first>-<last>: CPU cycles each thread spends between those two guest
// frames, then exits. The same frames are the same work in every build.
static struct Window {
    Window() {
        const char* e = getenv("GCN_CPU_WINDOW");
        unsigned a = 0, b = 0;
        if (!e || sscanf(e, "%u-%u", &a, &b) != 2 || b <= a) return;
        std::thread([a, b] {
            while (gx::g_frames_submitted.load() < a) Sleep(1);
            struct T { const char* n; unsigned long tid; HANDLE h; ULONG64 c0; };
            std::vector<T> th;
            for (auto& t : plat_threads())
                if (HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, (DWORD)t.tid)) {
                    ULONG64 c = 0;
                    QueryThreadCycleTime(h, &c);
                    th.push_back({t.name, (unsigned long)t.tid, h, c});
                }
            LARGE_INTEGER q, t0, t1;
            QueryPerformanceFrequency(&q);
            QueryPerformanceCounter(&t0);
            const uint32_t f0 = gx::g_frames_submitted.load();
            while (gx::g_frames_submitted.load() < b) Sleep(1);
            QueryPerformanceCounter(&t1);
            const uint32_t n = gx::g_frames_submitted.load() - f0;
            fprintf(stderr, "[window] %u frames, %.3f ms/frame;", n, 1e3 * (t1.QuadPart - t0.QuadPart) / q.QuadPart / n);
            for (auto& t : th) {
                ULONG64 c = 0;
                QueryThreadCycleTime(t.h, &c);
                if ((c - t.c0) / n > 50000) fprintf(stderr, " %s %.2f Mcycles", t.n, (c - t.c0) / 1e6 / n);
            }
            fprintf(stderr, "\n");
            fflush(stderr);
            TerminateProcess(GetCurrentProcess(), 0);
        }).detach();
    }
} g_window;
