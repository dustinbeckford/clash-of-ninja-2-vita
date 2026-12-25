// The PS Vita frontend: screen, controls, sound and a log.
//
// Everything it reads and writes is under ux0:data/<the game's folder>/ (GAME_DATA, game.h):
//   iso/       the player's own disc image: a plain image or a .ciso, under any name
//   disc/      or, instead, the tree tools/extract_disc.py makes from one
//   saves/     the memory card
//   log.txt    this run's messages and, every five seconds, how fast it ran
#include "platform.h"
#include "render_vita.h"
#include "settings.h"
#include "runtime.h"
#include "hw/pad.h"
#include <cstdio>
#include <malloc.h>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <string>
#include <vitaGL.h>
#include <psp2/appmgr.h>
#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/message_dialog.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
void plat_log_start();
void plat_log_finish();

#include "game.h"
#include "input_script.h"
#define DATA GAME_DATA
#ifndef GAME_SAVES
#define GAME_SAVES "/saves"
#endif

static std::atomic<uint32_t> g_front_stage{0};
static std::atomic<uint32_t> g_front_loops{0};
static std::atomic<uint32_t> g_front_batches{0};
static std::atomic<uint32_t> g_front_frames{0};

// The heap holds the ARAM, the decoded textures' copies and the draw queues; the rest of
// the process's memory is vitaGL's.
extern "C" {
int _newlib_heap_size_user = 192 * 1024 * 1024;   // a fight frame in flight is tens of MB (xf.cpp)
unsigned int sceUserMainThreadStackSize = 1024 * 1024;
}

uint32_t boot_load(const char* iso_path);
extern uint32_t g_code_crc;
void debug_sample_threads();
void audio_render(int16_t* out, int frames);
void audio_ring_stats(int* underruns, int* min_fill_ms);
extern std::atomic<uint32_t> g_vi_retrace_count;

static int audio_thread(SceSize, void*) {
    constexpr int kFrames = 512;
    const int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, kFrames, 48000, SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) {
        fprintf(stderr, "[audio] no output port: %08X\n", port);
        return sceKernelExitDeleteThread(0);
    }
    // The device reads one buffer while the next is mixed.
    static int16_t buf[2][kFrames * 2];
    for (int i = 0;; i ^= 1) {
        audio_render(buf[i], kFrames);
        sceAudioOutOutput(port, buf[i]);
    }
}

static bool g_circle_ok = false;      // which button is the GameCube's A
static bool g_show_speed = true;
static void read_pad() {
    SceCtrlData d;
    if (sceCtrlPeekBufferPositive(0, &d, 1) < 1) return;
    PadState p;
    p.connected = true;
    static const struct { uint32_t vita; uint16_t gc; } map[] = {
        {SCE_CTRL_CROSS, PAD_A},   {SCE_CTRL_SQUARE, PAD_B},   {SCE_CTRL_CIRCLE, PAD_X},  {SCE_CTRL_TRIANGLE, PAD_Y},
        {SCE_CTRL_START, PAD_START}, {SCE_CTRL_SELECT, PAD_Z}, {SCE_CTRL_LTRIGGER, PAD_L}, {SCE_CTRL_RTRIGGER, PAD_R},
        {SCE_CTRL_LEFT, PAD_LEFT}, {SCE_CTRL_RIGHT, PAD_RIGHT}, {SCE_CTRL_UP, PAD_UP},    {SCE_CTRL_DOWN, PAD_DOWN}};
    for (const auto& m : map)
        if (d.buttons & m.vita) p.buttons |= m.gc;
    if (g_circle_ok) {   // circle A, cross B, square X
        p.buttons &= ~(PAD_A | PAD_B | PAD_X);
        if (d.buttons & SCE_CTRL_CIRCLE) p.buttons |= PAD_A;
        if (d.buttons & SCE_CTRL_CROSS) p.buttons |= PAD_B;
        if (d.buttons & SCE_CTRL_SQUARE) p.buttons |= PAD_X;
    }
    if (d.buttons & SCE_CTRL_LTRIGGER) p.trig_l = 255;
    if (d.buttons & SCE_CTRL_RTRIGGER) p.trig_r = 255;
    // A GameCube stick reaches about 100 either way of its centre, with Y up.
    auto axis = [](uint8_t v, bool flip) {
        int x = (int)v - 128;
        if (x > -20 && x < 20) return (uint8_t)0x80;
        if (flip) x = -x;
        x = x * 100 / 127;
        return (uint8_t)(0x80 + (x < -100 ? -100 : x > 100 ? 100 : x));
    };
    p.stick_x = axis(d.lx, false);
    p.stick_y = axis(d.ly, true);
    p.cstick_x = axis(d.rx, false);
    p.cstick_y = axis(d.ry, true);
    // The D-pad moves the stick too, on an axis the stick is not using.
    if (p.stick_x == 0x80) p.stick_x = d.buttons & SCE_CTRL_LEFT ? 0x80 - 100 : d.buttons & SCE_CTRL_RIGHT ? 0x80 + 100 : 0x80;
    if (p.stick_y == 0x80) p.stick_y = d.buttons & SCE_CTRL_DOWN ? 0x80 - 100 : d.buttons & SCE_CTRL_UP ? 0x80 + 100 : 0x80;
    input_script_apply(p);
    settings::input(p);
    pad_set_state(0, p);
}

static void vita_thread_affinity(ThreadRole role, long tid) {
    // Core 0 the game, core 1 the command stream (and the host clock's ticker), core 2 this
    // thread with the GPU and the vertex transforms (and the audio mixer and the watchdog,
    // which barely run).
    // The vertex transforms go on the GPU thread's core: in a fight that thread waits on
    // the stages before it most of the time, and the command stream had core 1 to share.
    const int mask = role == ThreadRole::GuestMain ? SCE_KERNEL_CPU_MASK_USER_0
                     : role == ThreadRole::RenderMain || role == ThreadRole::RenderWorker ? SCE_KERNEL_CPU_MASK_USER_2
                                                                                         : SCE_KERNEL_CPU_MASK_USER_1;
    const int rc = sceKernelChangeThreadCpuAffinityMask((SceUID)tid, mask);
    fprintf(stderr, "[vita] affinity role=%u tid=%ld mask=%05X result=%d\n", (unsigned)role, tid, mask, rc);
}

static const char* frontend_stage_name(uint32_t stage) {
    static const char* names[] = {"starting", "read-pad", "take-batch", "status-ui", "render-batch",
                                  "swap-buffers", "power-tick", "report"};
    return stage < sizeof(names) / sizeof(names[0]) ? names[stage] : "unknown";
}

void plat_thread_note(long tid, const char* name);
uint64_t vita_lock_stall_ms();
void vita_freeze_report(const char* path, const char* why);
void vita_diag_measure();
std::atomic<uint64_t> g_draw_wall_us{0}, g_swap_wall_us{0};

static int frontend_watchdog_thread(SceSize, void*) {
    uint32_t last_frames = 0;
    uint64_t last_advance_us = 0, last_report_ms = 0;
    bool sampled_stall = false;
    for (;;) {
        sceKernelDelayThread(2000000);
        const uint32_t frames = g_front_frames.load(std::memory_order_relaxed);
        const uint64_t now_us = sceKernelGetProcessTimeWide() / 1000;   // milliseconds, despite the name
        // A stopped game, or a thread stuck holding the stdio or malloc lock: say who waits
        // on what, in a file written without either lock, and skip this round's print,
        // which would only wait on the stuck lock too.
        const uint64_t lock_ms = vita_lock_stall_ms();
        // Never a frame at all counts too, once boot has had a minute and a half.
        const bool frozen = frames == last_frames && (last_advance_us ? now_us - last_advance_us >= 6000 : now_us >= 90000);
        if ((frozen || lock_ms >= 3000) && now_us - last_report_ms >= 10000) {
            vita_freeze_report(DATA "/freeze.txt", lock_ms >= 3000 ? "a lock held over 3 s" : "no new frame for 6 s");
            last_report_ms = now_us;
        }
        if (lock_ms >= 1000) continue;
        if (frames != last_frames) {
            last_frames = frames;
            last_advance_us = now_us;
            sampled_stall = false;
        } else if (!sampled_stall && last_advance_us && now_us - last_advance_us >= 8000) {
            fprintf(stderr, "[watchdog] no presented frame for 8s; sampling guest stacks\n");
            debug_sample_threads();
            sampled_stall = true;
        }
        const uint32_t stage = g_front_stage.load(std::memory_order_relaxed);
        fprintf(stderr, "[watchdog] stage=%s loops=%u batches=%u frames=%u vi=%u gt=%.3fs qphase=%u qpolls=%u\n", frontend_stage_name(stage),
                g_front_loops.load(std::memory_order_relaxed), g_front_batches.load(std::memory_order_relaxed),
                g_front_frames.load(std::memory_order_relaxed), g_vi_retrace_count.load(std::memory_order_relaxed),
                (double)now_ticks() / TB_FREQ, gx::take_batch_debug_phase(), gx::take_batch_debug_polls());
        fflush(stderr);
    }
}

int vita_thread_load(char* out, int cap);
int vita_pmu_report(char* out, int cap);

extern std::atomic<uint64_t> g_disc_us, g_disc_bytes, g_disc_reads;

// A line for each frame that took far longer than those around it, with what is known of why.
namespace gx { extern std::atomic<uint64_t> g_tex_us, g_tex_texels, g_tex_count, g_upload_us; }
extern std::atomic<uint64_t> g_log_us, g_log_writes;
static void slow_frame(uint32_t frame) {
    static uint64_t last_ns, disc_us, disc_bytes, tex_us, up_us, log_us; static double usual = 50, shader_ms; static uint32_t textures, programs, said;
    const uint64_t now = host_ns();
    const gx::VitaRenderStats& s = gx::render_vita_peek_stats();
    if (s.compile_ms < shader_ms || s.textures < textures || s.programs < programs) { shader_ms = 0; textures = programs = 0; }
    const double ms = last_ns ? (now - last_ns) / 1e6 : 0;
    if (ms > 150 && ms > usual * 1.7 && said < 400) {
        said++;
        fprintf(stderr, "[slow] %.1fs frame %u: %.0f ms (usual %.0f); shaders %u, %.0f ms; textures %u, decoding %.0f ms, uploading %.0f ms; log %.0f ms; disc %.0f ms, %u KB\n", now / 1e9, frame, ms, usual,
                s.programs - programs, s.compile_ms - shader_ms, s.textures - textures, (gx::g_tex_us - tex_us) / 1e3, (gx::g_upload_us - up_us) / 1e3, (g_log_us - log_us) / 1e3, (g_disc_us - disc_us) / 1e3, (unsigned)((g_disc_bytes - disc_bytes) >> 10));
    }
    usual += (std::min(ms, usual * 3) - usual) * 0.1;
    last_ns = now; shader_ms = s.compile_ms; textures = s.textures; programs = s.programs; disc_us = g_disc_us; disc_bytes = g_disc_bytes;
    tex_us = gx::g_tex_us; up_us = gx::g_upload_us; log_us = g_log_us;
}

static void report(uint32_t presented) {
    static uint64_t last_ns, last_ticks;
    static uint32_t last_presented;
    const uint64_t now = host_ns();
    if (now - last_ns < 5000000000ull) return;
    const double secs = (now - last_ns) / 1e9;
    const uint64_t ticks = now_ticks();
    const gx::VitaRenderStats s = gx::render_vita_take_stats();
    const uint32_t n = presented - last_presented;
    int under = 0, fill = 0;
    audio_ring_stats(&under, &fill);
    const struct mallinfo heap = mallinfo();
    fprintf(stderr, "[speed] %5.0fs  %.1f fps  game time %.0f%%  draws/frame %u  copies/frame %.1f  textures %u  shaders %u (%u kept, %.0f ms)  sound gaps %d  heap %u MB in use of %u  free RAM %u MB VRAM %u MB\n",
            now / 1e9, n / secs, (double)(ticks - last_ticks) / TB_FREQ / secs * 100.0, n ? s.draws / n : 0,
            n ? (double)s.copies / n : 0.0, s.textures, s.programs, s.kept, s.compile_ms, under,
            (unsigned)(heap.uordblks >> 20), (unsigned)(heap.arena >> 20),
            (unsigned)(vglMemFree(VGL_MEM_RAM) >> 20), (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 20));
    static uint64_t du, db, dr;
    if (g_disc_reads != dr) {
        fprintf(stderr, "[disc] %u reads, %u KB, %.0f ms\n", (unsigned)(g_disc_reads - dr), (unsigned)((g_disc_bytes - db) >> 10), (g_disc_us - du) / 1e3);
        du = g_disc_us; db = g_disc_bytes; dr = g_disc_reads;
    }
    static uint64_t tu, tt, tn, uu, lu, ln;
    fprintf(stderr, "[work] textures decoded %u, %u Ktexels, %.0f ms, uploading %.0f ms; log written %u times, %.0f ms\n", (unsigned)(gx::g_tex_count - tn),
            (unsigned)((gx::g_tex_texels - tt) >> 10), (gx::g_tex_us - tu) / 1e3, (gx::g_upload_us - uu) / 1e3, (unsigned)(g_log_writes - ln), (g_log_us - lu) / 1e3);
    tu = gx::g_tex_us; tt = gx::g_tex_texels; tn = gx::g_tex_count; uu = gx::g_upload_us; lu = g_log_us; ln = g_log_writes;
    static char load[512];
    if (vita_thread_load(load, sizeof load) > 0) fprintf(stderr, "[load]%s\n", load);
    if (vita_pmu_report(load, sizeof load) > 0) fprintf(stderr, "%s", load);
    fflush(stderr);
    last_ns = now;
    last_ticks = ticks;
    last_presented = presented;
}

// Says what is wrong on the screen, waits for the player, and closes the app.
[[noreturn]] static void stop_with_message(const std::string& text) {
    fprintf(stderr, "[vita] %s\n", text.c_str());
    fflush(stderr);
    SceMsgDialogUserMessageParam msg;
    memset(&msg, 0, sizeof msg);
    msg.buttonType = SCE_MSG_DIALOG_BUTTON_TYPE_OK;
    msg.msg = (const SceChar8*)text.c_str();
    SceMsgDialogParam param;
    sceMsgDialogParamInit(&param);
    param.mode = SCE_MSG_DIALOG_MODE_USER_MSG;
    param.userMsgParam = &msg;
    if (sceMsgDialogInit(&param) >= 0) {
        while (sceMsgDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING) {
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            vglSwapBuffers(GL_TRUE);
        }
        sceMsgDialogTerm();
    }
    fflush(stderr);
    plat_log_finish();
    sceKernelExitProcess(0);
    for (;;) sceKernelDelayThread(1000000);
}

// What a file in iso/ is, from its first bytes: "" for this game's disc, else what to tell the player. A plain image or its CISO form.
bool di_wanted_form(PlatFile* f, const char* id);   // hw/di.cpp
static std::string disc_problem(const std::string& path) {
    uint8_t h[0x20] = {}, at[4] = {};
    PlatFile* f = plat_open_read(path.c_str());
    bool ok = f && plat_read_at(f, 0, h, sizeof h);
    const uint64_t start = ok && !memcmp(h, "CISO", 4) ? 0x8000 : 0;
    if (start) ok = plat_read_at(f, start, h, sizeof h);
    if (f) plat_read_at(f, start + 0x420, at, 4);
    const bool form = ok && di_wanted_form(f, (const char*)h);
    plat_close(f);
    if (!ok) return "The disc image cannot be read; it may not have copied completely:";
    for (const char* magic : {"RVZ\1", "WIA\1", "WBFS", "\xB1\x0B\xC0\x01", "PK\3\4", "7z\xBC\xAF", "Rar!"})
        if (!memcmp(h, magic, 4)) return "This is a compressed disc image. Convert it to a plain .iso first:";
    const uint8_t gc[4] = {0xC2, 0x33, 0x9F, 0x3D}, wii[4] = {0x5D, 0x1C, 0x9E, 0xA3};
#ifdef GCN_WII
    if (memcmp(h + 0x18, wii, 4)) return !memcmp(h + 0x1C, gc, 4) ? "This is a GameCube disc, not a Wii disc:" : "This is not a Wii disc image:";
#else
    if (memcmp(h + 0x1C, gc, 4)) return !memcmp(h + 0x18, wii, 4) ? "This is a Wii disc, not a GameCube disc:" : "This is not a GameCube disc image:";
#endif
    if (!form) return "This game is played from the original Gekitou Ninja Taisen! 4 disc, not from a patched one:";
    if (memcmp(h, GCN_DISC_ID, 6)) return "This is another game or region (" + std::string((const char*)h, 6) + ", needed: " GCN_DISC_ID "):";
#ifdef GCN_WII
    // The port reads the disc's game partition decrypted, as wii_disc.py writes it (the program's
    // place on the disc is then at 0x420); a dump of the whole disc has nothing there.
    if (!(at[0] | at[1] | at[2] | at[3]))
        return "This is the disc as it was dumped. The game needs the game.iso that was made from it on your PC, together with the .vpk:";
#endif
    return "";
}

// The player's disc: any file in iso/, under any name, that holds this game, or failing that an extracted tree in disc/.
static std::string find_image(const char* wanted);
static std::string find_disc() {
    std::string found, wrong;
    SceIoDirent e;
    memset(&e, 0, sizeof e);
    const SceUID d = sceIoDopen(DATA "/iso");
    while (d >= 0 && found.empty() && sceIoDread(d, &e) > 0) {
        if (e.d_name[0] == '.' || SCE_S_ISDIR(e.d_stat.st_mode)) continue;
        const std::string path = std::string(DATA "/iso/") + e.d_name, problem = disc_problem(path);
        if (problem.empty()) found = path;
        else { wrong = problem + "\n" + path; fprintf(stderr, "[vita] %s\n", wrong.c_str()); }
    }
    if (d >= 0) sceIoDclose(d);
    if (found.empty() && plat_readable(DATA "/disc/disc.manifest")) return DATA "/disc";
#if defined GAME_TEXT_DISC && !defined GAME_VOICES
    if (found.empty()) found = find_image(GCN_DISC_ID);   // it may lie in the other text's folder
#endif
    if (found.empty() && !wrong.empty()) stop_with_message(wrong);
    if (found.empty()) stop_with_message("No disc image found.\n\nCopy your own disc image of " GAME_NAME " to\n" DATA "/iso/\n\nIts file name does not matter.");
    fprintf(stderr, "[vita] disc image: %s\n", found.c_str());
    return found;
}

static char read_letter(const char* path) { char c = 0; if (FILE* f = fopen(path, "r")) { c = (char)fgetc(f); fclose(f); } return c; }
static void write_letter(const char* path, char c) { if (FILE* f = fopen(path, "w")) { fputc(c, f); fclose(f); } }

// The disc with the text in the other language: GAME_VOICES, the same game's other region, or GAME_TEXT_DISC, a disc that only
// has other text, with the letter of its language, E or J, and that game's own folder.
#ifdef GAME_VOICES
#define GAME_TEXT_DISC GAME_VOICES
#define GAME_TEXT_LETTER GAME_VOICES[3]
#define GAME_TEXT_DATA DATA
#endif
#ifdef GAME_TEXT_DISC
// The plain disc image in a folder with this ID, under any name; "" without one.
static std::string find_image_in(const std::string& folder, const char* wanted) {
    std::string found;
    SceIoDirent e;
    memset(&e, 0, sizeof e);
    const SceUID d = sceIoDopen(folder.c_str());
    while (d >= 0 && found.empty() && sceIoDread(d, &e) > 0) {
        if (e.d_name[0] == '.' || SCE_S_ISDIR(e.d_stat.st_mode)) continue;
        const std::string path = folder + "/" + e.d_name;
        char id[6] = {};
        PlatFile* f = plat_open_read(path.c_str());
        if (f && plat_read_at(f, 0, id, 6) && !memcmp(id, wanted, 6) && di_wanted_form(f, wanted)) found = path;
        if (f) plat_close(f);
    }
    if (d >= 0) sceIoDclose(d);
    return found;
}

static std::string find_image(const char* wanted) {
    const std::string own = find_image_in(DATA "/iso", wanted);
    return own.empty() ? find_image_in(GAME_TEXT_DATA "/iso", wanted) : own;
}

#ifndef GAME_TEXT_FIRST
#define GAME_TEXT_FIRST false   // true: with both discs there and nothing chosen yet, the other text
#endif
// Each language's text is a program of its own. An app of its own holds both: eboot.bin and other.self (in a collection its menu
// picks between them and there is no other.self). Goes over to the other one when the player chose its text, or brought only its disc.
static void right_program() {
#ifdef GAME_MAIN_PROGRAM
    auto text_is_other = [] { const char c = read_letter(DATA "/text.txt"); return c == 'E' || c == 'J' ? c == GAME_TEXT_LETTER : GAME_TEXT_FIRST; };
    const bool own = !find_image(GCN_DISC_ID).empty(), other = !find_image(GAME_TEXT_DISC).empty();
    if (!other || (own && !text_is_other())) return;
    if (!plat_readable("app0:other.self")) return;
    fprintf(stderr, "[vita] going over to the program of " GAME_TEXT_DISC "\n");
    fflush(stderr);
    const int r = sceAppMgrLoadExec("app0:other.self", nullptr, nullptr);
    fprintf(stderr, "[vita] the other program did not start: %08X\n", r);
#endif
}
#endif

#ifdef GAME_VOICES
// The disc of the game's other region, if the player brought it too: its voices can be chosen (voices.txt: the letter of its region).
static void find_voices() {
    const std::string path = find_image(GAME_VOICES);
    if (!path.empty()) setenv("GCN_DISC2", path.c_str(), 0);
    if (FILE* f = fopen(DATA "/voices.txt", "r")) {
        if (fgetc(f) == GAME_VOICES[3]) setenv("GCN_VOICES", "1", 0);
        fclose(f);
    }
}
#endif

// ---- the settings page ----
#ifdef GAME_TEXT_DISC
constexpr int OWN_TEXT = GAME_TEXT_LETTER == 'J' ? 0 : 1;   // of English, Japanese
static void choose_text(int v) {
    write_letter(DATA "/text.txt", v ? 'J' : 'E');
    if (strcmp(DATA, GAME_TEXT_DATA)) { plat_make_dirs(GAME_TEXT_DATA); write_letter(GAME_TEXT_DATA "/text.txt", v ? 'J' : 'E'); }
}
#endif
extern std::atomic<int> g_audio_volume;
#ifdef GAME_VOICES
bool voices_there();
void voices_choose(bool other);
#endif

// Starts the app again: again.txt in the game's folder tells the collection's menu, if this is one, to go straight to this
// game, in the language that text.txt names. An app of its own simply starts.
static void start_again() {
    const char* folder = DATA;
#ifdef GAME_TEXT_DISC
    if (settings::value("text", OWN_TEXT) != OWN_TEXT) folder = GAME_TEXT_DATA;
#endif
    write_letter((std::string(folder) + "/again.txt").c_str(), '1');
    fflush(stderr);
    plat_log_finish();
    const int r = sceAppMgrLoadExec("app0:eboot.bin", nullptr, nullptr);
    fprintf(stderr, "[settings] could not start again: %08X\n", r);
}

extern int g_less_shadow, g_less_outline;
static void settings_rows() {
    using settings::add;
    static auto vita_buttons = [] {
        settings::buttons(settings::Pad::PLAYSTATION, g_circle_ok ? std::vector<std::string>{"Circle", "Cross", "Square", "Triangle", "Select", "L", "R", "Start"}
                                                                  : std::vector<std::string>{"Cross", "Square", "Circle", "Triangle", "Select", "L", "R", "Start"});
    };
    vita_buttons();
    settings::on_restart(start_again);
#ifdef GAME_TEXT_DISC
    // The letter of a disc's region is the fourth of its ID: E English, J Japanese.
    static const std::vector<std::string> languages = {"English", "Japanese"};
#ifdef GAME_ADD_OTHER
#define ADD_THE_OTHER GAME_ADD_OTHER
#else
#define ADD_THE_OTHER "To choose " GAME_OTHER_ADDS " as well, copy your disc image of " GAME_OTHER_NAME " to " GAME_TEXT_DATA "/iso/"
#endif
    if (!find_image(GAME_TEXT_DISC).empty())
        add({"text", "Language", "Text", "The language of the menus, the story and everything written.", languages, OWN_TEXT, choose_text, true, true});
    else   // with one disc: what the other one would add, and where it goes
        add({"text1", "Language", "Text", ADD_THE_OTHER, {languages[OWN_TEXT]}, 0, [](int) {}});
#endif
#ifdef GAME_VOICES
    if (voices_there())
        add({"voices", "Language", "Voices", "The voices of the fighters, the announcer and the story.", languages, getenv("GCN_VOICES") ? 1 - OWN_TEXT : OWN_TEXT,
             [](int v) { voices_choose(v != OWN_TEXT); }, false, true});
    else
        add({"voices1", "Language", "Voices", ADD_THE_OTHER, {languages[OWN_TEXT]}, 0, [](int) {}});
#endif
#ifdef GAME_TRANSLATED   // the disc has Japanese text only; English is put in as it is drawn
    add({"translation", "Language", "Text", GAME_TRANSLATED, {"English", "Japanese"}, 0, [](int v) { g_translated = v == 0; }});
#endif
#ifdef GAME_LANGUAGES   // the disc's own languages: {"English", '1'}, ... as the console's menu numbers them
    static const struct { const char* name; char number; } table[] = {GAME_LANGUAGES};
    std::vector<std::string> names;
    int now = 0;
    const char kept = read_letter(DATA "/language.txt");
    for (const auto& l : table) { if (l.number == kept) now = (int)names.size(); names.push_back(l.name); }
    if (const char first[2] = {table[now].number, 0}; true) setenv("GCN_LANGUAGE", first, 0);   // never what the console's memory still says
    add({"language", "Language", "Text", "The language of the menus, the story and everything written.", names, now,
         [](int v) { write_letter(DATA "/language.txt", table[v].number); }, true, true});
#endif
    static const std::vector<std::string> no_yes = {"Off", "On"};
    static auto picture = [] { gx::render_vita_set_picture(settings::value("shape") == 1, settings::value("filter") == 1); };
#ifdef GCN_WII
    const int fill = 1;
#else
    const int fill = 0;
#endif
    add({"shape", "Picture", "Picture shape", "4:3 is the shape of an old television. Full screen uses the whole screen of the PS Vita.", {"4:3", "Full screen"}, fill, [](int) { picture(); }});
#ifdef GAME_SHADOW   // what the fights can do without (runtime/quality.cpp)
    add({"graphics", "Picture", "Graphics", "Best has everything. Medium leaves out the fighters' shadows, Low their black outlines as well: the fights run faster.", {"Low", "Medium", "Best"}, 2, [](int v) {
             if (!getenv("GCN_LESS_SHADOW")) g_less_shadow = v == 2 ? 1 : 2;
             if (!getenv("GCN_LESS_OUTLINE")) g_less_outline = v == 0 ? 2 : 1;
         }});
#endif
    add({"filter", "Picture", "Picture edges", "Smooth softens the edges of the picture's dots, Sharp shows them as they are.", {"Smooth", "Sharp"}, 0, [](int) { picture(); }});
    add({"speed", "Picture", "Speed display", "Shows how many pictures a second the game reaches.", no_yes, 1, [](int v) { g_show_speed = v != 0; }});
    std::vector<std::string> percent;
    for (int v = 0; v <= 100; v += 10) percent.push_back(std::to_string(v) + "%");
    add({"volume", "Sound and controls", "Volume", "Everything the game plays. Music and effects have their own settings in the game's Options.", percent, 10, [](int v) { g_audio_volume = v * 10; }});
    add({"buttons", "Sound and controls", "Confirm button", "The button that confirms and attacks. The other one goes back.", {"Cross", "Circle"}, 0, [](int v) {
             g_circle_ok = v != 0;
             vita_buttons();
         }, false, false, true});
    picture();
}

int main() {
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    plat_make_dirs(DATA "/iso");
    plat_make_dirs(DATA GAME_SAVES);
    plat_make_dirs(DATA "/shaders");
    freopen(DATA "/log.txt", "w", stderr);
    setvbuf(stderr, nullptr, _IOLBF, 1024);
    fprintf(stderr, "[vita] starting\n");
    // Three cores: the game, the command stream with the geometry, and this thread with
    // the GPU. A second geometry helper would only take a core from one of those.
    setenv("GCN_XF_THREADS", "1", 1);
    // The command stream and the vertex transforms run on their own threads, off the game's
    // core. (They were inline here while libstdc++ took the program for single-threaded and
    // std::thread refused to start; see gen_ninja.py.)
    // VI, SI and audio deadlines must keep moving while guest threads sleep. DuskOnVita
    // uses host-paced frame timing for this reason; instruction-count time can stop with
    // the guest scheduler and leave its retrace waiters asleep forever.
    setenv("GCN_CLOCK", "host", 1);
    // The game goes on to its next frame while the last is decoded (finish_overlaps, fifo.cpp).
    setenv("GCN_GX_OVERLAP", "1", 1);
    setenv("GCN_CLOCKLOG", "1", 1);
    setenv("GCN_STALLS", "1", 1);   // what the guest thread waits on, every 60 frames
    // One digit, the console's own numbers (Wii: 1 English, 2 German, 3 French, 4 Spanish, 5 Italian). The collection's launcher writes it.
    if (FILE* f = fopen(DATA "/language.txt", "r")) {
        const char value[2] = {(char)fgetc(f), 0};
        if (value[0] >= '0' && value[0] <= '9') setenv("GCN_LANGUAGE", value, 1);
        fclose(f);
    }
    // Diagnostics without another build: NAME=value lines, read last so that they win.
    if (FILE* f = fopen(DATA "/env.txt", "r")) {
        static char line[16384];   // GCN_INPUT, a scripted run, is long
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            char* eq = strchr(line, '=');
            if (!eq || eq == line) continue;
            *eq = 0;
            setenv(line, eq + 1, 1);
            fprintf(stderr, "[vita] env.txt: %s=%s\n", line, eq + 1);
        }
        fclose(f);
    }
    remove(DATA "/again.txt");
#ifdef GAME_TEXT_DISC
    right_program();
#endif
    plat_log_start();
    input_script_init();   // GCN_INPUT: see input_script.h
    plat_make_dirs(DATA "/shots");

    g_save_dir = DATA GAME_SAVES;
    mem_init();
    timing_init();
    fprintf(stderr, "[vita] memory ready\n");
    vita_diag_measure();

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    vglSetShaderCachePath(DATA "/shaders");
    vglUseTripleBuffering(GL_FALSE);
    vglWaitVblankStart(GL_TRUE);
    // What vitaGL leaves alone: the threads' stacks, up to a megabyte each, come from it.
    vglInitExtended(0, 960, 544, 24 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
    fprintf(stderr, "[vita] screen ready\n");
    gx::render_vita_init();
    fprintf(stderr, "[vita] graphics ready\n");
    plat_set_thread_role_listener(vita_thread_affinity);
    plat_thread_role(ThreadRole::RenderMain, "vita-render");
    uint64_t status_start = host_ns();
    gx::render_vita_show_status("LOADING GAME DISC", 18, 0, 0, 0);

#ifdef GAME_VOICES
    find_voices();
#endif
    const uint32_t entry = boot_load(find_disc().c_str());
    // With the saves, one file for both programs of a game that has two. It used to lie one folder up.
    plat_make_dirs(DATA "/saves");
    if (SceIoStat st; sceIoGetstat(DATA "/saves/settings.txt", &st) < 0) sceIoRename(DATA "/settings.txt", DATA "/saves/settings.txt");
    settings::load(DATA "/saves/settings.txt");
    settings_rows();
#ifdef GAME_CODE_CRC
    fprintf(stderr, "[vita] program checksum %08X, built from %08X\n", (unsigned)g_code_crc, (unsigned)GAME_CODE_CRC);
    if (g_code_crc != GAME_CODE_CRC)
        stop_with_message("This disc holds another version of the game than this app was made from, or it did not copy completely.\n\nPlease copy your disc image again.");
#endif
    gx::render_vita_show_status("STARTING GAME THREADS", 30, 0, 0, 0);
    threads_start_boot(entry);
    const SceUID render_thread_id = sceKernelGetThreadId();
    const int render_priority_rc = sceKernelChangeThreadPriority(render_thread_id, 80);
    fprintf(stderr, "[vita] render thread priority=80 result=%d\n", render_priority_rc);
    const SceUID at = sceKernelCreateThread("audio", audio_thread, 96, 0x10000, 0, 0, nullptr);
    if (at >= 0) {
        plat_thread_note(at, "audio");
        const int affinity_rc = sceKernelChangeThreadCpuAffinityMask(at, SCE_KERNEL_CPU_MASK_USER_2);
        fprintf(stderr, "[vita] affinity audio mask=%05X result=%d\n", SCE_KERNEL_CPU_MASK_USER_2, affinity_rc);
        sceKernelStartThread(at, 0, nullptr);
    }
    else fprintf(stderr, "[audio] thread create failed: %d\n", at);
    // Keep the watchdog above the guest workers so it can still report if one
    // of them hogs its CPU core or the frontend stalls waiting for a batch.
    const SceUID wt = sceKernelCreateThread("front-watchdog", frontend_watchdog_thread, 64, 0x4000, 0, 0, nullptr);
    if (wt >= 0) {
        plat_thread_note(wt, "watchdog");
        const int affinity_rc = sceKernelChangeThreadCpuAffinityMask(wt, SCE_KERNEL_CPU_MASK_USER_2);
        fprintf(stderr, "[vita] affinity watchdog mask=%05X result=%d\n", SCE_KERNEL_CPU_MASK_USER_2, affinity_rc);
        sceKernelStartThread(wt, 0, nullptr);
    }
    else fprintf(stderr, "[watchdog] thread create failed: %d\n", wt);
    fprintf(stderr, "[vita] the game is running\n");

    uint32_t batches = 0;
    uint64_t last_status = 0;
    uint32_t loop_iterations = 0;
    for (uint32_t presented = 0;;) {
        // GCN_VITA_TRACE=1 (env.txt): the periodic step-by-step lines, each flushed to the
        // memory card, that say where a stopped renderer stopped. Too slow to leave on.
        static const bool tracing = getenv("GCN_VITA_TRACE") != nullptr;
        const bool trace_loop = (++loop_iterations % 250u) == 0 && tracing;
        g_front_loops.store(loop_iterations, std::memory_order_relaxed);
        g_front_stage.store(1, std::memory_order_relaxed);
        if (trace_loop) { fprintf(stderr, "[vita-trace] loop %u begin frames=%u batches=%u\n", loop_iterations, presented, batches); fflush(stderr); }
        read_pad();
        g_front_stage.store(2, std::memory_order_relaxed);
        if (trace_loop) { fprintf(stderr, "[vita-trace] loop %u pad done\n", loop_iterations); fflush(stderr); }
        auto b = gx::take_batch(8);
        g_front_stage.store(6, std::memory_order_relaxed);
        if (b) {
            batches++;
            g_front_batches.store(batches, std::memory_order_relaxed);
            const bool trace_batch = (!presented && batches <= 24) || (tracing && (batches % 60u) == 0);
            if (trace_batch) { fprintf(stderr, "[vita-trace] batch %u begin cmds=%u\n", batches, (unsigned)b->cmds.size()); fflush(stderr); }
            if (!presented) {
                g_front_stage.store(3, std::memory_order_relaxed);
                const uint32_t shaders = gx::render_vita_program_count();
                const uint32_t percent = std::min(90u, 38u + std::min(shaders, 13u) * 4u);
                if (trace_batch) { fprintf(stderr, "[vita-trace] status begin batch=%u\n", batches); fflush(stderr); }
                gx::render_vita_show_status(shaders ? "BUILDING FIRST FRAME" : "SHADERS COMPILE ON DEMAND",
                                            percent, shaders, batches, (uint32_t)((host_ns() - status_start) / 1000000000ull));
                if (trace_batch) { fprintf(stderr, "[vita-trace] status end batch=%u\n", batches); fflush(stderr); }
                last_status = host_ns();
            }
            static int told;
            if (told < 3) { told++; fprintf(stderr, "[vita] drawing batch %d: %u commands\n", told, (unsigned)b->cmds.size()); }
            if (trace_batch) { fprintf(stderr, "[vita-trace] execute begin batch=%u\n", batches); fflush(stderr); }
            g_front_stage.store(4, std::memory_order_relaxed);
            const uint64_t draw_from = sceKernelGetProcessTimeWide();
            const bool batch_presented = gx::render_vita_execute(*b);
            g_draw_wall_us += sceKernelGetProcessTimeWide() - draw_from;
            g_front_stage.store(6, std::memory_order_relaxed);
            if (trace_batch) { fprintf(stderr, "[vita-trace] execute end batch=%u presented=%u\n", batches, batch_presented ? 1u : 0u); fflush(stderr); }
            if (batch_presented) {
                g_front_stage.store(5, std::memory_order_relaxed);
                if (g_show_speed) gx::render_vita_show_hud(presented + 1, batches);
                if (settings::is_open()) {
                    bool changed;
                    const uint32_t* page = settings::image(&changed);
                    gx::render_vita_overlay(page, changed);
                }
                const bool trace_swap = trace_batch || presented < 3;
                if (trace_swap) { fprintf(stderr, "[vita-trace] swap begin frame=%u\n", presented + 1); fflush(stderr); }
                const uint64_t swap_from = sceKernelGetProcessTimeWide();
                vglSwapBuffers(GL_FALSE);
                g_swap_wall_us += sceKernelGetProcessTimeWide() - swap_from;
                if (trace_swap) { fprintf(stderr, "[vita-trace] swap end frame=%u\n", presented + 1); fflush(stderr); }
                presented++;
                slow_frame(presented);
                g_front_frames.store(presented, std::memory_order_relaxed);
                g_front_stage.store(6, std::memory_order_relaxed);
            }
        }
        if (!presented && host_ns() - last_status >= 500000000ull) {
            g_front_stage.store(3, std::memory_order_relaxed);
            const uint32_t shaders = gx::render_vita_program_count();
            const uint32_t percent = std::min(90u, 35u + std::min(shaders, 13u) * 4u);
            if (batches < 24) { fprintf(stderr, "[vita-trace] idle status begin batches=%u\n", batches); fflush(stderr); }
            gx::render_vita_show_status(shaders ? "BUILDING FIRST FRAME" : "WAITING FOR GAME",
                                        percent, shaders, batches, (uint32_t)((host_ns() - status_start) / 1000000000ull));
            if (batches < 24) { fprintf(stderr, "[vita-trace] idle status end batches=%u\n", batches); fflush(stderr); }
            last_status = host_ns();
        }
        g_front_stage.store(6, std::memory_order_relaxed);
        if (trace_loop) { fprintf(stderr, "[vita-trace] loop %u before power tick\n", loop_iterations); fflush(stderr); }
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        g_front_stage.store(7, std::memory_order_relaxed);
        report(presented);
        g_front_stage.store(6, std::memory_order_relaxed);
        if (trace_loop) { fprintf(stderr, "[vita-trace] loop %u end frames=%u batches=%u\n", loop_iterations, presented, batches); fflush(stderr); }
    }
}
