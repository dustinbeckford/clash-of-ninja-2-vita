// The PS Vita frontend: screen, controls, sound and a log.
//
// Everything it reads and writes is under ux0:data/clashofninja2/:
//   iso/       the player's own disc image: one .iso, .gcm or .ciso, under any name
//   disc/      or, instead, the tree tools/extract_disc.py makes from one
//   saves/     the memory card
//   log.txt    this run's messages and, every five seconds, how fast it ran
#include "platform.h"
#include "render_vita.h"
#include "runtime.h"
#include "hw/pad.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vitaGL.h>
#include <psp2/appmgr.h>
#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/message_dialog.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>

#define DATA "ux0:data/clashofninja2"

// The heap holds the ARAM, the decoded textures' copies and the draw queues; the rest of
// the process's memory is vitaGL's.
extern "C" {
int _newlib_heap_size_user = 128 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 1024 * 1024;
}

uint32_t boot_load(const char* iso_path);
void audio_render(int16_t* out, int frames);
void audio_ring_stats(int* underruns, int* min_fill_ms);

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
    pad_set_state(0, p);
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
    fprintf(stderr, "[speed] %5.0fs  %.1f fps  game time %.0f%%  draws/frame %u  copies/frame %.1f  textures %u  shaders %u (%.0f ms)  sound gaps %d  free RAM %u MB VRAM %u MB\n",
            now / 1e9, n / secs, (double)(ticks - last_ticks) / TB_FREQ / secs * 100.0, n ? s.draws / n : 0,
            n ? (double)s.copies / n : 0.0, s.textures, s.programs, s.compile_ms, under,
            (unsigned)(vglMemFree(VGL_MEM_RAM) >> 20), (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 20));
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
    sceKernelExitProcess(0);
    for (;;) sceKernelDelayThread(1000000);
}

// The player's disc: an image in iso/, or failing that an extracted tree in disc/.
static std::string find_disc() {
    std::string path;
    for (const char* suffix : {".iso", ".gcm", ".ciso"})
        if (path.empty()) path = plat_find_file(DATA "/iso", suffix);
    if (path.empty()) {
        if (plat_readable(DATA "/disc/disc.manifest")) return DATA "/disc";
        for (const char* suffix : {".rvz", ".gcz", ".wia", ".wbfs", ".zip", ".7z", ".rar"}) {
            const std::string other = plat_find_file(DATA "/iso", suffix);
            if (!other.empty())
                stop_with_message("This is a compressed disc image, which the game cannot read:\n" + other +
                                  "\n\nConvert it to a plain .iso first.");
        }
        stop_with_message("No disc image found.\n\nCopy your own Naruto: Clash of Ninja 2 (USA) .iso to\n" DATA "/iso/");
    }
    uint8_t h[0x20] = {};
    PlatFile* f = plat_open_read(path.c_str());
    bool ok = f && plat_read_at(f, 0, h, sizeof h);
    if (ok && !memcmp(h, "CISO", 4)) ok = plat_read_at(f, 0x8000, h, sizeof h);
    plat_close(f);
    if (!ok) stop_with_message("The disc image cannot be read; it may not have copied completely:\n" + path);
    static const uint8_t magic[4] = {0xC2, 0x33, 0x9F, 0x3D};
    if (memcmp(h + 0x1C, magic, 4))
        stop_with_message("This is not a plain GameCube disc image:\n" + path);
    if (memcmp(h, GCN_DISC_ID, 6))
        stop_with_message("This is a different disc (" + std::string((const char*)h, 6) +
                          ").\nThe game needs Naruto: Clash of Ninja 2, USA (" GCN_DISC_ID "):\n" + path);
    fprintf(stderr, "[vita] disc image: %s\n", path.c_str());
    return path;
}

int main() {
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    plat_make_dirs(DATA "/iso");
    plat_make_dirs(DATA "/saves");
    plat_make_dirs(DATA "/shaders");
    freopen(DATA "/log.txt", "w", stderr);
    setvbuf(stderr, nullptr, _IOLBF, 1024);
    fprintf(stderr, "[vita] starting\n");
    // Three cores: the game, the command stream with the geometry, and this thread with
    // the GPU. A second geometry helper would only take a core from one of those.
    setenv("GCN_XF_THREADS", "1", 1);

    g_save_dir = DATA "/saves";
    mem_init();
    timing_init();

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    vglSetShaderCachePath(DATA "/shaders");
    vglUseTripleBuffering(GL_FALSE);
    vglWaitVblankStart(GL_TRUE);
    // What vitaGL leaves alone: the threads' stacks, up to a megabyte each, come from it.
    vglInitExtended(0, 960, 544, 24 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
    gx::render_vita_init();
    fprintf(stderr, "[vita] graphics ready\n");

    const uint32_t entry = boot_load(find_disc().c_str());
    threads_start_boot(entry);
    const SceUID at = sceKernelCreateThread("audio", audio_thread, 0x10000100 - 20, 0x10000, 0, 0, nullptr);
    if (at >= 0) sceKernelStartThread(at, 0, nullptr);
    fprintf(stderr, "[vita] the game is running\n");

    for (uint32_t presented = 0;;) {
        read_pad();
        if (auto b = gx::take_batch(8))
            if (gx::render_vita_execute(*b)) {
                vglSwapBuffers(GL_FALSE);
                presented++;
            }
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        report(presented);
    }
}
