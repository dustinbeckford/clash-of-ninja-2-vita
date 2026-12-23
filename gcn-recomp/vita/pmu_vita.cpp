// The Vita's hardware performance counters, for the log ([pmu]): what a slow thread waits for.
#include <atomic>
#include <cstring>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/perf.h>
#include <psp2/sysmodule.h>

static constexpr int kKnownMax = 48;   // platform_vita.cpp's
extern SceUID g_known_tid[kKnownMax];
extern const char* g_known_name[kKnownMax];
extern std::atomic<int> g_known_n;

// The processor's own counters for the three busy threads, over each interval between calls:
// millions of cycles and instructions, and the cycles spent waiting, in two sets by turns.
int vita_pmu_report(char* out, int cap) {
    static const struct { const char* name; uint8_t event; } sets[2][6] = {
        {{"cyc", 0x11}, {"instr", 0x68}, {"istall", 0x60}, {"dstall", 0x61}, {"nodisp", 0x66}, {"empty", 0x67}},
        {{"cyc", 0x11}, {"imiss", 0x01}, {"dmiss", 0x03}, {"tlbstall", 0x62}, {"mispred", 0x10}, {"wstall", 0x81}}};
    static const char* const names[3] = {"guest", "gx-frontend", "gx-transform"};
    static int state, set;   // 0 not tried, 1 counting, -1 no counters on this console
    static SceUID tid[3];
    if (state < 0) return 0;
    int n = 0;
    if (state == 0) {
        const int rc = sceSysmoduleLoadModule(SCE_SYSMODULE_PERF);
        if (rc < 0) { state = -1; return sceClibSnprintf(out, cap, "[pmu] no counters: module %08X\n", rc); }
    } else {
        for (int t = 0; t < 3; t++) {
            if (!tid[t]) continue;
            scePerfArmPmonStop(tid[t]);
            n += sceClibSnprintf(out + n, cap - n, "[pmu] %s", names[t]);
            for (int k = 0; k < 6; k++) {
                SceUInt32 v = 0;
                const int rc = scePerfArmPmonGetCounterValue(tid[t], k, &v);
                if (rc < 0) n += sceClibSnprintf(out + n, cap - n, " %s=%08X", sets[set][k].name, rc);
                else n += sceClibSnprintf(out + n, cap - n, " %s %u.%02uM", sets[set][k].name, v / 1000000, v / 10000 % 100);
            }
            n += sceClibSnprintf(out + n, cap - n, "\n");
        }
        set ^= 1;
    }
    // The game has several threads; the one that has run most is the one that matters.
    const int known = g_known_n.load() < kKnownMax ? g_known_n.load() : kKnownMax;
    static uint64_t was[kKnownMax];
    uint64_t most[3] = {0, 0, 0};
    tid[0] = tid[1] = tid[2] = 0;
    for (int i = 0; i < known; i++) {
        SceKernelThreadInfo info;
        memset(&info, 0, sizeof info);
        info.size = sizeof info;
        if (sceKernelGetThreadInfo(g_known_tid[i], &info) < 0) continue;
        const uint64_t ran = info.runClocks - was[i];
        was[i] = info.runClocks;
        for (int t = 0; t < 3; t++) if (!strcmp(g_known_name[i], names[t]) && ran > most[t]) { most[t] = ran; tid[t] = g_known_tid[i]; }
    }
    int first = 0;
    for (int t = 0; t < 3; t++) {
        if (!tid[t]) continue;
        int rc = scePerfArmPmonReset(tid[t]);
        for (int k = 0; k < 6; k++) { const int r = scePerfArmPmonSelectEvent(tid[t], k, sets[set][k].event); if (r < 0) rc = r; }
        const int r = scePerfArmPmonStart(tid[t]);
        if (r < 0) rc = r;
        if (rc < 0 && !first) first = rc;
    }
    if (first && state == 0) n += sceClibSnprintf(out + n, cap - n, "[pmu] setting up: %08X\n", first);
    state = 1;
    return n;
}

