// Host OS services on the PS Vita: the implementation of runtime/platform.h that
// runtime/platform.cpp provides for POSIX and Windows. Built instead of that file.
#include "game.h"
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
#include <unistd.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/rtc.h>
#include <psp2/kernel/clib.h>

// ---- virtual memory ----
// Guest memory is a fixed array on the Vita (GCN_VITA_MEM in recomp.h), not a reservation:
// the console has neither the address space nor overcommit for a 1 GB window. Nothing else
// may ask for one.
void* plat_reserve(size_t, void*) { return nullptr; }
bool plat_commit(void*, size_t) { return false; }

// ---- diagnostics ----
void plat_log_start();
void plat_log_finish();
void plat_backtrace_print() {}
// A fault is left to the system, which writes a core dump (ux0:data/psp2core-*) that says
// more than a handler here could.
void plat_install_crash_handlers(void (*)(), void (*)(const void*, int)) {}
void plat_watchdog(int, int) {}
void plat_record_fatal(const char* msg) {
    plat_log_finish();
    SceUID f = sceIoOpen(GAME_DATA "/fatal.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (f < 0) return;
    sceIoWrite(f, msg, strlen(msg));
    sceIoClose(f);
}
void plat_exit_now(int code) {
    fflush(nullptr);
    plat_log_finish();
    sceKernelExitProcess(code);
    for (;;) {}
}
void plat_relaunch(char**) {}

void plat_thread_note(long tid, const char* name);

// ---- threads ----
// The stack of a thread made without a size (std::thread: the command-stream and transform
// workers): pthread-embedded reads this, and gives 32 KB without it.
extern "C" { int _pthread_stack_default_user = 512 * 1024; }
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
    static int told;
    if (told++ < 12) fprintf(stderr, "[vita] started a thread, a %u KB stack\n", (unsigned)(stack_size >> 10));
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
    plat_thread_note(tid, name);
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

// ---- one-time initialisation of function-local statics ----
// With threads visible to libgcc (see gen_ninja.py), libstdc++'s guard waits on a static
// condition variable, and broadcasting it fails here with __concurrence_broadcast_error.
// These replace it: one lock for every guard, recursive because one static's initialiser
// may reach another's, and a spin that sleeps since contention is rare and brief. The ARM
// C++ ABI guard is 32 bits, bit 0 set once the object is initialised.
#include <atomic>
#include <psp2/kernel/threadmgr.h>
static std::atomic<SceUID> g_guard_owner{0};
static int g_guard_depth;
static void guard_lock() {
    const SceUID me = sceKernelGetThreadId();
    if (g_guard_owner.load(std::memory_order_acquire) == me) { g_guard_depth++; return; }
    for (SceUID none = 0; !g_guard_owner.compare_exchange_weak(none, me, std::memory_order_acquire); none = 0)
        sceKernelDelayThread(50);
    g_guard_depth = 1;
}
static void guard_unlock() {
    if (--g_guard_depth == 0) g_guard_owner.store(0, std::memory_order_release);
}
extern "C" int __cxa_guard_acquire(int* g) {
    if (__atomic_load_n(g, __ATOMIC_ACQUIRE) & 1) return 0;
    guard_lock();
    if (__atomic_load_n(g, __ATOMIC_ACQUIRE) & 1) { guard_unlock(); return 0; }
    return 1;   // the caller initialises, then calls release (or abort if it throws)
}
extern "C" void __cxa_guard_release(int* g) {
    __atomic_store_n(g, 1, __ATOMIC_RELEASE);
    guard_unlock();
}
extern "C" void __cxa_guard_abort(int*) { guard_unlock(); }

// ---- stdio from many threads ----
// This newlib is built without stdio locks (__sfp_lock_acquire does nothing), so two
// threads printing at once corrupt the shared stream: lines came out mixed and repeated,
// and a thread could be left looping inside fprintf. Every call the program makes is sent
// here instead (-Wl,--wrap in gen_ninja.py) and runs under one recursive lock.
#include <cstdarg>
extern "C" {
int __real_vfprintf(FILE*, const char*, va_list);
int __real_vprintf(const char*, va_list);
int __real_fputs(const char*, FILE*);
int __real_puts(const char*);
int __real_fputc(int, FILE*);
int __real_putc(int, FILE*);
int __real_putchar(int);
size_t __real_fwrite(const void*, size_t, size_t, FILE*);
int __real_fflush(FILE*);
}
// Who holds the stdio and malloc locks and since when, for the freeze report below: a
// thread that stops while holding one stops every other thread that prints or allocates.
struct LockWatch {
    std::atomic<SceUID> owner{0};
    int depth = 0;                      // touched only by the owner
    std::atomic<uint64_t> since_us{0};
    void took() {
        if (depth++ == 0) { since_us.store(sceKernelGetProcessTimeWide()); owner.store(sceKernelGetThreadId()); }
    }
    void leaving() { if (--depth == 0) owner.store(0); }
};
static LockWatch g_stdio_watch, g_malloc_watch;
extern "C" {
void __real___malloc_lock(struct _reent*);
void __real___malloc_unlock(struct _reent*);
void __wrap___malloc_lock(struct _reent* r) { __real___malloc_lock(r); g_malloc_watch.took(); }
void __wrap___malloc_unlock(struct _reent* r) { g_malloc_watch.leaving(); __real___malloc_unlock(r); }
}
static SceKernelLwMutexWork g_stdio_lock __attribute__((aligned(8)));
static std::atomic<int> g_stdio_lock_state{0};   // 0 none, 1 being made, 2 ready
namespace {
struct StdioLock {
    StdioLock() {
        int s = g_stdio_lock_state.load(std::memory_order_acquire);
        if (s != 2) {
            int none = 0;
            if (g_stdio_lock_state.compare_exchange_strong(none, 1)) {
                sceKernelCreateLwMutex(&g_stdio_lock, "stdio", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, nullptr);
                g_stdio_lock_state.store(2, std::memory_order_release);
            } else {
                while (g_stdio_lock_state.load(std::memory_order_acquire) != 2) sceKernelDelayThread(100);
            }
        }
        sceKernelLockLwMutex(&g_stdio_lock, 1, nullptr);
        g_stdio_watch.took();
    }
    ~StdioLock() { g_stdio_watch.leaving(); sceKernelUnlockLwMutex(&g_stdio_lock, 1); }
};
}  // namespace
extern "C" {
int __wrap_vfprintf(FILE* f, const char* fmt, va_list ap) { StdioLock l; return __real_vfprintf(f, fmt, ap); }
int __wrap_fprintf(FILE* f, const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); StdioLock l; const int r = __real_vfprintf(f, fmt, ap); va_end(ap); return r;
}
int __wrap_vprintf(const char* fmt, va_list ap) { StdioLock l; return __real_vprintf(fmt, ap); }
int __wrap_printf(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); StdioLock l; const int r = __real_vprintf(fmt, ap); va_end(ap); return r;
}
int __wrap_fputs(const char* s, FILE* f) { StdioLock l; return __real_fputs(s, f); }
int __wrap_puts(const char* s) { StdioLock l; return __real_puts(s); }
int __wrap_fputc(int c, FILE* f) { StdioLock l; return __real_fputc(c, f); }
int __wrap_putc(int c, FILE* f) { StdioLock l; return __real_putc(c, f); }
int __wrap_putchar(int c) { StdioLock l; return __real_putchar(c); }
size_t __wrap_fwrite(const void* p, size_t s, size_t n, FILE* f) { StdioLock l; return __real_fwrite(p, s, n, f); }
int __wrap_fflush(FILE* f) { StdioLock l; return __real_fflush(f); }
}

// ---- the log, written behind the game's back ----
// A line of the log used to go to the memory card at once, by the thread that said it, and
// everybody else with something to say waited for the lock meanwhile. It now goes to memory,
// and a thread of the lowest priority writes that out four times a second. A crash can lose
// the last quarter second; fatal() and a normal exit write everything and turn this off.
// GCN_LOG_DIRECT=1 is the old way.
std::atomic<uint64_t> g_log_us{0}, g_log_writes{0};
static SceKernelLwMutexWork g_log_lock __attribute__((aligned(8)));   // the buffer
static SceKernelLwMutexWork g_log_file __attribute__((aligned(8)));   // the file; taken first
static constexpr size_t kLogMax = 96 << 10;
static char g_log_buf[2][kLogMax];
static size_t g_log_fill;
static unsigned g_log_lost;
static int g_log_side, g_log_fd = -1;
static std::atomic<bool> g_log_behind{false};
static void log_drain() {
    sceKernelLockLwMutex(&g_log_file, 1, nullptr);
    sceKernelLockLwMutex(&g_log_lock, 1, nullptr);
    const char* from = g_log_buf[g_log_side];
    const size_t n = g_log_fill;
    const unsigned lost = g_log_lost;
    g_log_side ^= 1; g_log_fill = 0; g_log_lost = 0;
    sceKernelUnlockLwMutex(&g_log_lock, 1);
    if (n) {
        const uint64_t t = sceKernelGetProcessTimeWide();
        for (size_t at = 0; at < n;) {
            const int w = write(g_log_fd, from + at, n - at);
            if (w <= 0) break;
            at += (size_t)w;
        }
        if (lost) {
            char said[64];
            write(g_log_fd, said, (size_t)sceClibSnprintf(said, sizeof said, "[log] %u bytes lost here\n", lost));
        }
        g_log_us += sceKernelGetProcessTimeWide() - t; g_log_writes++;
    }
    sceKernelUnlockLwMutex(&g_log_file, 1);
}
static int log_thread(SceSize, void*) {
    while (g_log_behind.load()) { sceKernelDelayThread(250000); log_drain(); }
    return sceKernelExitDeleteThread(0);
}
// newlib calls this for stderr, with the stdio lock held.
static _READ_WRITE_RETURN_TYPE log_write(struct _reent*, void*, const char* p, _READ_WRITE_BUFSIZE_TYPE n) {
    if (!g_log_behind.load()) return write(g_log_fd, p, n);
    sceKernelLockLwMutex(&g_log_lock, 1, nullptr);
    if (g_log_fill + (size_t)n <= kLogMax) { memcpy(g_log_buf[g_log_side] + g_log_fill, p, n); g_log_fill += n; }
    else g_log_lost += n;
    sceKernelUnlockLwMutex(&g_log_lock, 1);
    return n;
}
void plat_log_start() {   // after stderr has been given its file
    if (getenv("GCN_LOG_DIRECT")) return;
    if (sceKernelCreateLwMutex(&g_log_lock, "log", 0, 0, nullptr) < 0 ||
        sceKernelCreateLwMutex(&g_log_file, "logfile", 0, 0, nullptr) < 0) return;
    fflush(stderr);
    g_log_fd = fileno(stderr);
    const SceUID t = sceKernelCreateThread("log", log_thread, 0xBF, 16 << 10, 0, 0, nullptr);
    if (g_log_fd < 0 || t < 0) return;
    g_log_behind = true;
    stderr->_write = log_write;
    sceKernelStartThread(t, 0, nullptr);
}
void plat_log_finish() {   // everything out, and from here on directly
    if (!g_log_behind.exchange(false)) return;
    log_drain();
}

// ---- the freeze report ----
// Written with the kernel's own formatter and file calls, so that it still comes out when
// a thread holding the stdio or malloc lock has stopped and everything that prints with it.
static constexpr int kKnownMax = 48;   // pmu_vita.cpp too
SceUID g_known_tid[kKnownMax];
const char* g_known_name[kKnownMax];
std::atomic<int> g_known_n{0};
void plat_thread_note(long tid, const char* name) {
    const int i = g_known_n.fetch_add(1);
    if (i >= kKnownMax) return;
    g_known_tid[i] = (SceUID)tid;
    g_known_name[i] = name;
}
// threads.cpp: the host threads' hand-off state, read without its locks.
int debug_host_snapshot(int* ids, int* stages, int* runs, unsigned* wakes, int max);
int gx_fe_debug_state(char* out, int cap);   // gx/fifo.cpp

static uint64_t held_ms(const LockWatch& w, uint64_t now_us) {
    const SceUID o = w.owner.load();
    // The lock may have been taken after now_us was read: that is 0 ms, not a wrapped number.
    const uint64_t since = w.since_us.load();
    return o && now_us > since ? (now_us - since) / 1000 : 0;
}
// How long the stdio or malloc lock has been held by one thread, in milliseconds (0 when free).
uint64_t vita_lock_stall_ms() {
    const uint64_t now = sceKernelGetProcessTimeWide();
    const uint64_t a = held_ms(g_stdio_watch, now), b = held_ms(g_malloc_watch, now);
    return a > b ? a : b;
}
void vita_freeze_report(const char* path, const char* why) {
    static char buf[8192];
    int n = 0;
    auto add = [&](const char* fmt, auto... args) {
        if (n < (int)sizeof buf - 1) n += sceClibSnprintf(buf + n, sizeof buf - n, fmt, args...);
        if (n > (int)sizeof buf - 1) n = sizeof buf - 1;
    };
    const uint64_t now = sceKernelGetProcessTimeWide();
    add("freeze report at %u ms: %s\n", (unsigned)(now / 1000), why);
    add("stdio lock owner %08X for %u ms; malloc lock owner %08X for %u ms; static-init lock owner %08X\n",
        (unsigned)g_stdio_watch.owner.load(), (unsigned)held_ms(g_stdio_watch, now),
        (unsigned)g_malloc_watch.owner.load(), (unsigned)held_ms(g_malloc_watch, now), (unsigned)g_guard_owner.load());
    {
        static char gx_line[512];
        const int k = gx_fe_debug_state(gx_line, sizeof gx_line);
        if (k > 0) add("%s", gx_line);
    }
    int ids[32], stages[32], runs[32];
    unsigned wakes[32];
    const int hosts = debug_host_snapshot(ids, stages, runs, wakes, 32);
    for (int i = 0; i < hosts; i++)
        add("host %d: stage %d run %d wakes %u\n", ids[i], stages[i], runs[i], wakes[i]);
    const int known = g_known_n.load() < kKnownMax ? g_known_n.load() : kKnownMax;
    for (int i = 0; i < known; i++) {
        SceKernelThreadInfo info;
        memset(&info, 0, sizeof info);
        info.size = sizeof info;
        const int rc = sceKernelGetThreadInfo(g_known_tid[i], &info);
        if (rc < 0) { add("thread %08X %s: info error %08X\n", (unsigned)g_known_tid[i], g_known_name[i], (unsigned)rc); continue; }
        add("thread %08X %-14s %-16s status %X prio %d cpu %d mask %X wait type %X id %08X run %u ms preempted %u released %u\n",
            (unsigned)g_known_tid[i], g_known_name[i], info.name, (unsigned)info.status, (int)info.currentPriority,
            (int)info.lastExecutedCpuId, (unsigned)info.currentCpuAffinityMask, (unsigned)info.waitType,
            (unsigned)info.waitId, (unsigned)(info.runClocks / 1000), (unsigned)info.threadPreemptCount,
            (unsigned)info.threadReleaseCount);
    }
    SceUID f = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (f < 0) return;
    sceIoWrite(f, buf, n);
    sceIoClose(f);
}

// ---- mutexes and condition variables ----
// pthread-embedded's are built from polled kernel semaphores and event flags, and threads
// handing work to each other through them stopped for good on the Vita: the guest-thread
// hand-off first (now on kernel semaphores, threads.cpp), then the guest and the command-
// stream thread at the first GX frame. Every mutex and condition variable the program uses
// -- std::mutex and std::condition_variable, pthread-embedded's own internal ones, libgcc's
// -- comes here instead (-Wl,--wrap in gen_ninja.py): a mutex is a kernel LwMutex, and a
// condition variable a queue of waiters, each asleep on its thread's own semaphore, woken in
// order, so a wake-up can neither be lost nor taken by a thread that came later.
#include <cerrno>
#include <malloc.h>
#include <sys/time.h>
namespace {
struct VMutex { SceKernelLwMutexWork work __attribute__((aligned(8))); };
struct VWaiter { SceUID sema; VWaiter* next; bool signalled; };
struct VCond { VWaiter* head = nullptr; VWaiter* tail = nullptr; };

// The lock over every condition variable's waiter queue: held for a few instructions.
SceKernelLwMutexWork g_cond_lock __attribute__((aligned(8)));
std::atomic<int> g_cond_lock_state{0};   // 0 none, 1 being made, 2 ready
void cond_lock() {
    if (g_cond_lock_state.load(std::memory_order_acquire) != 2) {
        int none = 0;
        if (g_cond_lock_state.compare_exchange_strong(none, 1)) {
            sceKernelCreateLwMutex(&g_cond_lock, "pcond", 0, 0, nullptr);
            g_cond_lock_state.store(2, std::memory_order_release);
        } else {
            while (g_cond_lock_state.load(std::memory_order_acquire) != 2) sceKernelDelayThread(100);
        }
    }
    sceKernelLockLwMutex(&g_cond_lock, 1, nullptr);
}
void cond_unlock() { sceKernelUnlockLwMutex(&g_cond_lock, 1); }

// The pthread_mutex_t and pthread_cond_t are a pointer each: to ours once made, or one of
// pthread.h's static initialisers (-1, -2 recursive, -3 error-checking), or 0.
bool is_static_init(intptr_t v) { return v == 0 || v == -1 || v == -2 || v == -3; }
VMutex* mutex_make(bool recursive) {
    auto* m = (VMutex*)memalign(8, sizeof(VMutex));
    if (!m) return nullptr;
    sceKernelCreateLwMutex(&m->work, "pmutex", recursive ? SCE_KERNEL_MUTEX_ATTR_RECURSIVE : 0, 0, nullptr);
    return m;
}
VMutex* mutex_get(pthread_mutex_t* p) {
    intptr_t v = __atomic_load_n((intptr_t*)p, __ATOMIC_ACQUIRE);
    if (!is_static_init(v)) return (VMutex*)v;
    VMutex* m = mutex_make(v == -2);
    if (!m) return nullptr;
    if (__atomic_compare_exchange_n((intptr_t*)p, &v, (intptr_t)m, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return m;
    sceKernelDeleteLwMutex(&m->work);   // another thread made it first
    free(m);
    return (VMutex*)v;
}
VCond* cond_get(pthread_cond_t* p) {
    intptr_t v = __atomic_load_n((intptr_t*)p, __ATOMIC_ACQUIRE);
    if (!is_static_init(v)) return (VCond*)v;
    auto* c = new VCond();
    if (__atomic_compare_exchange_n((intptr_t*)p, &v, (intptr_t)c, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return c;
    delete c;
    return (VCond*)v;
}
thread_local SceUID t_wait_sema = -1;
SceUID wait_sema() {
    if (t_wait_sema < 0) t_wait_sema = sceKernelCreateSema("pcondwait", 0, 0, 1, nullptr);
    return t_wait_sema;
}

int cond_wait(pthread_cond_t* cp, pthread_mutex_t* mp, const struct timespec* abstime) {
    VCond* c = cond_get(cp);
    VMutex* m = mutex_get(mp);
    if (!c || !m) return EINVAL;
    SceUInt timeout_us = 0;
    bool real_deadline = false;
    if (abstime) {
        // libstdc++ gives the deadline on gettimeofday's clock (system_clock). A wait of at
        // most 200 ms at a time: the callers loop until their own deadline, and an early
        // return is a spurious wake-up to them, which keeps a wrong clock from sleeping long.
        timeval now;
        gettimeofday(&now, nullptr);
        const int64_t rel = ((int64_t)abstime->tv_sec - now.tv_sec) * 1000000 + (abstime->tv_nsec / 1000 - now.tv_usec);
        if (rel <= 0) return ETIMEDOUT;
        real_deadline = rel <= 200000;
        timeout_us = (SceUInt)(real_deadline ? rel : 200000);
    }
    VWaiter w{wait_sema(), nullptr, false};
    cond_lock();
    if (c->tail) c->tail->next = &w; else c->head = &w;
    c->tail = &w;
    cond_unlock();
    sceKernelUnlockLwMutex(&m->work, 1);
    bool timed_out = false;
    const int rc = sceKernelWaitSema(w.sema, 1, abstime ? &timeout_us : nullptr);
    if (rc < 0) {
        cond_lock();
        if (w.signalled) {
            cond_unlock();
            sceKernelWaitSema(w.sema, 1, nullptr);   // posted under the lock: there already
        } else {
            VWaiter** pp = &c->head;
            VWaiter* prev = nullptr;
            while (*pp && *pp != &w) { prev = *pp; pp = &(*pp)->next; }
            if (*pp) { *pp = w.next; if (c->tail == &w) c->tail = prev; }
            cond_unlock();
            timed_out = real_deadline;
        }
    }
    sceKernelLockLwMutex(&m->work, 1, nullptr);
    return timed_out ? ETIMEDOUT : 0;
}
void cond_wake(pthread_cond_t* cp, bool all) {
    VCond* c = cond_get(cp);
    if (!c) return;
    cond_lock();
    while (VWaiter* w = c->head) {
        c->head = w->next;
        if (!c->head) c->tail = nullptr;
        w->signalled = true;
        sceKernelSignalSema(w->sema, 1);   // w is the waiter's: not touched after this
        if (!all) break;
    }
    cond_unlock();
}
}  // namespace

extern "C" {
int __wrap_pthread_mutex_init(pthread_mutex_t* p, const pthread_mutexattr_t* a) {
    int type = PTHREAD_MUTEX_NORMAL;
    if (a) pthread_mutexattr_gettype(const_cast<pthread_mutexattr_t*>(a), &type);
    VMutex* m = mutex_make(type == PTHREAD_MUTEX_RECURSIVE);
    if (!m) return ENOMEM;
    *p = (pthread_mutex_t)m;
    return 0;
}
int __wrap_pthread_mutex_destroy(pthread_mutex_t* p) {
    const intptr_t v = (intptr_t)*p;
    if (!is_static_init(v)) {
        sceKernelDeleteLwMutex(&((VMutex*)v)->work);
        free((VMutex*)v);
    }
    *p = (pthread_mutex_t)-1;
    return 0;
}
int __wrap_pthread_mutex_lock(pthread_mutex_t* p) {
    VMutex* m = mutex_get(p);
    return m && sceKernelLockLwMutex(&m->work, 1, nullptr) >= 0 ? 0 : EINVAL;
}
int __wrap_pthread_mutex_trylock(pthread_mutex_t* p) {
    VMutex* m = mutex_get(p);
    if (!m) return EINVAL;
    return sceKernelTryLockLwMutex(&m->work, 1) >= 0 ? 0 : EBUSY;
}
int __wrap_pthread_mutex_unlock(pthread_mutex_t* p) {
    VMutex* m = mutex_get(p);
    return m && sceKernelUnlockLwMutex(&m->work, 1) >= 0 ? 0 : EPERM;
}
int __wrap_pthread_cond_init(pthread_cond_t* p, const pthread_condattr_t*) {
    *p = (pthread_cond_t) new VCond();
    return 0;
}
int __wrap_pthread_cond_destroy(pthread_cond_t* p) {
    const intptr_t v = (intptr_t)*p;
    if (!is_static_init(v)) delete (VCond*)v;
    *p = (pthread_cond_t)-1;
    return 0;
}
int __wrap_pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) { return cond_wait(c, m, nullptr); }
int __wrap_pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const struct timespec* t) {
    return cond_wait(c, m, t);
}
int __wrap_pthread_cond_signal(pthread_cond_t* c) { cond_wake(c, false); return 0; }
int __wrap_pthread_cond_broadcast(pthread_cond_t* c) { cond_wake(c, true); return 0; }
}

// ---- oversized allocations ----
// A request this big is a wrong size somewhere, and std::bad_alloc says neither what nor
// where: say the size and the caller's address first (addr2line on app.elf).
#include <new>
static void note_big(size_t n, void* caller) {
    if (n >= (32u << 20))
        fprintf(stderr, "[alloc] %u MB asked for by %p\n", (unsigned)(n >> 20), caller);
}
void* operator new(size_t n) {
    note_big(n, __builtin_return_address(0));
    if (void* p = malloc(n ? n : 1)) return p;
    fprintf(stderr, "[alloc] %u bytes failed, asked for by %p (note_big at %p); heap %u in use of %u\n", (unsigned)n,
            __builtin_return_address(0), (void*)&note_big, (unsigned)mallinfo().uordblks, (unsigned)mallinfo().arena);
    throw std::bad_alloc();
}
void* operator new[](size_t n) {
    note_big(n, __builtin_return_address(0));
    if (void* p = malloc(n ? n : 1)) return p;
    fprintf(stderr, "[alloc] %u bytes failed, asked for by %p (note_big at %p); heap %u in use of %u\n", (unsigned)n,
            __builtin_return_address(0), (void*)&note_big, (unsigned)mallinfo().uordblks, (unsigned)mallinfo().arena);
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { free(p); }
void operator delete[](void* p) noexcept { free(p); }
void operator delete(void* p, size_t) noexcept { free(p); }
void operator delete[](void* p, size_t) noexcept { free(p); }

// ---- how busy each thread is ----
// Microseconds run so far by the game's threads, the command stream's, the vertex
// transform's, the screen's, and the rest, for the overlay (diag_vita.cpp).
void vita_stage_times(uint64_t out[5]) {
    for (int k = 0; k < 5; k++) out[k] = 0;
    const int known = g_known_n.load() < kKnownMax ? g_known_n.load() : kKnownMax;
    for (int i = 0; i < known; i++) {
        SceKernelThreadInfo info;
        memset(&info, 0, sizeof info);
        info.size = sizeof info;
        if (sceKernelGetThreadInfo(g_known_tid[i], &info) < 0) continue;
        const char* n = g_known_name[i];
        const int k = !strcmp(n, "guest") ? 0 : !strcmp(n, "gx-frontend") ? 1 : !strcmp(n, "gx-transform") ? 2 : !strcmp(n, "vita-render") ? 3 : 4;
        out[k] += info.runClocks;
    }
}

// Each recorded thread's share of one core since the last call, in percent, for the
// [load] line: which stage holds a slow frame up.
int vita_thread_load(char* out, int cap) {
    static uint64_t last_us;
    static uint64_t last_run[kKnownMax];
    const uint64_t now = sceKernelGetProcessTimeWide();
    const uint64_t span = last_us ? now - last_us : 0;
    last_us = now;
    int n = 0;
    const int known = g_known_n.load() < kKnownMax ? g_known_n.load() : kKnownMax;
    for (int i = 0; i < known && n < cap - 48; i++) {
        SceKernelThreadInfo info;
        memset(&info, 0, sizeof info);
        info.size = sizeof info;
        if (sceKernelGetThreadInfo(g_known_tid[i], &info) < 0) continue;
        const uint64_t run = info.runClocks;   // microseconds
        const uint64_t used = run - last_run[i];
        last_run[i] = run;
        if (!span || used * 200 < span) continue;   // under half a percent: leave it out
        n += sceClibSnprintf(out + n, cap - n, " %s %u%%", g_known_name[i], (unsigned)(used * 100 / span));
    }
    return n;
}
