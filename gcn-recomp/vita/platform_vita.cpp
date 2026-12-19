// Host OS services on the PS Vita: the implementation of runtime/platform.h that
// runtime/platform.cpp provides for POSIX and Windows. Built instead of that file.
#include "platform.h"
#include "compat.h"
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>
#include <pthread.h>
#include <strings.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/rtc.h>

// ---- virtual memory ----
// Guest memory is a fixed array on the Vita (GCN_VITA_MEM in recomp.h), not a reservation:
// the console has neither the address space nor overcommit for a 1 GB window. Nothing else
// may ask for one.
void* plat_reserve(size_t, void*) { return nullptr; }
bool plat_commit(void*, size_t) { return false; }

// ---- diagnostics ----
void plat_backtrace_print() {}
// A fault is left to the system, which writes a core dump (ux0:data/psp2core-*) that says
// more than a handler here could.
void plat_install_crash_handlers(void (*)(), void (*)(const void*, int)) {}
void plat_watchdog(int, int) {}
void plat_record_fatal(const char* msg) {
    SceUID f = sceIoOpen("ux0:data/clashofninja2/fatal.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (f < 0) return;
    sceIoWrite(f, msg, strlen(msg));
    sceIoClose(f);
}
void plat_exit_now(int code) {
    fflush(nullptr);
    sceKernelExitProcess(code);
    for (;;) {}
}
void plat_relaunch(char**) {}

// ---- threads ----
struct ThreadStart { void* (*fn)(void*); void* arg; };
static thread_local jmp_buf* t_exit_jump = nullptr;

static void* thread_entry(void* p) {
    auto* ts = (ThreadStart*)p;
    jmp_buf jb;
    t_exit_jump = &jb;
    if (GCN_SETJMP(jb) == 0) ts->fn(ts->arg);
    t_exit_jump = nullptr;
    delete ts;
    return nullptr;
}

bool plat_thread_start(void* (*fn)(void*), void* arg, size_t stack_size) {
    // A stack is committed memory here, so the runtime's 64 MB request is cut down.
    constexpr size_t kMaxStack = 1 << 20;
    if (stack_size > kMaxStack) stack_size = kMaxStack;
    auto* ts = new ThreadStart{fn, arg};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack_size);
    pthread_t th;
    const int rc = pthread_create(&th, &attr, thread_entry, ts);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        delete ts;
        fprintf(stderr, "pthread_create failed: %d (a %u KB stack)\n", rc, (unsigned)(stack_size >> 10));
        return false;
    }
    pthread_detach(th);
    return true;
}

void plat_thread_exit() {
    if (t_exit_jump) GCN_LONGJMP(*t_exit_jump, 1);
    pthread_exit(nullptr);
    for (;;) {}
}

struct RoleThread { ThreadRole role; const char* name; long tid; };
static std::mutex g_role_mutex;
static std::vector<RoleThread> g_roles;
static void (*g_role_listener)(ThreadRole, long);

void plat_thread_role(ThreadRole role, const char* name) {
    const long tid = sceKernelGetThreadId();
    void (*listener)(ThreadRole, long);
    {
        std::lock_guard<std::mutex> lk(g_role_mutex);
        g_roles.push_back({role, name, tid});
        listener = g_role_listener;
    }
    if (listener) listener(role, tid);
}

void plat_set_thread_role_listener(void (*fn)(ThreadRole, long)) {
    std::vector<RoleThread> have;
    {
        std::lock_guard<std::mutex> lk(g_role_mutex);
        g_role_listener = fn;
        have = g_roles;
    }
    if (fn) for (const auto& r : have) fn(r.role, r.tid);
}

std::vector<PlatThread> plat_threads() {
    std::lock_guard<std::mutex> lk(g_role_mutex);
    std::vector<PlatThread> out;
    for (const auto& r : g_roles) out.push_back({r.name, r.tid});
    return out;
}

bool plat_thread_sched(long tid, uint64_t* run_ns, uint64_t* wait_ns, int* cpu) {
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof info);
    info.size = sizeof info;
    if (sceKernelGetThreadInfo((SceUID)tid, &info) < 0) return false;
    *run_ns = (uint64_t)info.runClocks * 1000;
    *wait_ns = 0;
    *cpu = info.lastExecutedCpuId;
    return true;
}

// ---- time ----
void plat_sleep_ns(int64_t ns) {
    if (ns <= 0) return;
    sceKernelDelayThread((SceUInt)((ns + 999) / 1000));
}

long plat_utc_offset_seconds() {
    SceRtcTick utc, local;
    if (sceRtcGetCurrentTick(&utc) < 0 || sceRtcConvertUtcToLocalTime(&utc, &local) < 0) return 0;
    return (long)(((int64_t)local.tick - (int64_t)utc.tick) / 1000000);
}

// ---- files ----
static bool get_stat(const char* path, SceIoStat* st) {
    memset(st, 0, sizeof *st);
    return path && *path && sceIoGetstat(path, st) >= 0;
}
bool plat_readable(const char* path) { SceIoStat st; return get_stat(path, &st); }
bool plat_is_dir(const char* path) { SceIoStat st; return get_stat(path, &st) && SCE_S_ISDIR(st.st_mode); }
// No limit to raise: see the pool below.
bool plat_raise_file_limit(uint64_t) { return true; }

void plat_make_dirs(const std::string& path) {
    for (size_t i = 0; i <= path.size(); i++)
        if (i == path.size() || path[i] == '/') {
            const std::string p = path.substr(0, i);
            if (!p.empty() && p.back() != ':') sceIoMkdir(p.c_str(), 0777);
        }
}

bool plat_replace_file(const char* from, const char* to) {
    // sceIoRename does not overwrite. The old file is moved aside rather than deleted
    // first, so a failure (or a flat battery) between the steps never loses both.
    const std::string old = std::string(to) + ".old";
    SceIoStat st;
    const bool had = get_stat(to, &st);
    if (had) {
        sceIoRemove(old.c_str());
        if (sceIoRename(to, old.c_str()) < 0) return false;
    }
    if (sceIoRename(from, to) < 0) {
        if (had) sceIoRename(old.c_str(), to);
        return false;
    }
    if (had) sceIoRemove(old.c_str());
    return true;
}

std::string plat_find_file(const char* dir, const char* suffix) {
    SceUID d = sceIoDopen(dir);
    if (d < 0) return "";
    std::string found;
    SceIoDirent e;
    memset(&e, 0, sizeof e);
    const size_t ns = strlen(suffix);
    while (found.empty() && sceIoDread(d, &e) > 0) {
        const size_t n = strlen(e.d_name);
        if (n >= ns && !strcasecmp(e.d_name + n - ns, suffix)) found = std::string(dir) + "/" + e.d_name;
    }
    sceIoDclose(d);
    return found;
}

// A disc tree is some 350 files and the runtime opens all of them at the start, far past
// what a Vita process may hold open. So a PlatFile is a path, and the most recently read
// few have a descriptor.
struct PlatFile { std::string path; SceUID fd = -1; int users = 0; uint64_t used = 0; };
static constexpr int kMaxOpen = 24;
static std::mutex g_file_mutex;
static std::vector<PlatFile*> g_open;
static uint64_t g_file_clock;

PlatFile* plat_open_read(const char* path) {
    if (!plat_readable(path)) return nullptr;
    auto* f = new PlatFile;
    f->path = path;
    return f;
}

static void drop_locked(PlatFile* f) {
    if (f->fd >= 0) sceIoClose(f->fd);
    f->fd = -1;
    for (size_t i = 0; i < g_open.size(); i++)
        if (g_open[i] == f) { g_open.erase(g_open.begin() + i); break; }
}

void plat_close(PlatFile* f) {
    if (!f) return;
    { std::lock_guard<std::mutex> lk(g_file_mutex); drop_locked(f); }
    delete f;
}

bool plat_read_at(PlatFile* f, uint64_t offset, void* dst, uint32_t len) {
    if (!f) return false;
    {
        std::lock_guard<std::mutex> lk(g_file_mutex);
        f->used = ++g_file_clock;
        if (f->fd < 0) {
            if ((int)g_open.size() >= kMaxOpen) {
                PlatFile* oldest = nullptr;
                for (PlatFile* o : g_open)
                    if (!o->users && (!oldest || o->used < oldest->used)) oldest = o;
                if (oldest) drop_locked(oldest);
            }
            f->fd = sceIoOpen(f->path.c_str(), SCE_O_RDONLY, 0);
            if (f->fd < 0) return false;
            g_open.push_back(f);
        }
        f->users++;
    }
    uint8_t* out = (uint8_t*)dst;
    uint32_t done = 0;
    while (done < len) {
        const int r = sceIoPread(f->fd, out + done, len - done, (SceOff)(offset + done));
        if (r <= 0) break;
        done += (uint32_t)r;
    }
    std::lock_guard<std::mutex> lk(g_file_mutex);
    f->users--;
    return done == len;
}
