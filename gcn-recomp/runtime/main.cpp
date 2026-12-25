// Entry point and SDL frontend: window, input, audio. The main thread executes GX
// batches produced by the guest thread.
#include "runtime.h"
#include "platform.h"
#include "input_script.h"
#include "input_log.h"
#include "input_map.h"
#include "gx/render_gl.h"
#include "gx/gl.h"
#include "hw/pad.h"
#include "vr_game.h"
#include "telemetry.h"
#include "record.h"
#include "settings.h"
#if __has_include("game.h")
#include "game.h"
#endif
#ifdef GCN_OPENXR
#include "xr_desktop.h"
#endif
#ifdef _WIN32
// Console app: keep our own main() rather than SDL2main's WinMain shim.
#define SDL_MAIN_HANDLED
#endif
#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

uint32_t boot_load(const char* iso_path);
void debug_dump_threads();
void debug_sampler_start();
bool write_png(const char* path, const uint8_t* rgba, int w, int h);

// ---------------------------------------------------------------------------
// --eye renders through the stereo path into an offscreen target and shows that in the
// window instead of the flat frame: the eye sits where the game's camera is, looking
// straight ahead with a 90 degree field, so a VR change can be looked at here before it
// goes anywhere near a headset. --first-person puts the eye wherever the game project's
// eye hook says (render_set_first_person), on the player's vehicle for a racing game.
// --dump-dir/--dump-every write the eye's frames as PNGs.
// ---------------------------------------------------------------------------
static bool g_eye_mode = false;
static GLuint g_eye_fbo, g_eye_tex, g_eye_depth;
static const int kEyeW = 960, kEyeH = 720;
// The game's VR settings (eye_init), for the eye's planes and the HUD frame's placement.
static VrConfig g_eye_cfg;

static void eye_init() {
    glGenTextures(1, &g_eye_tex);
    glBindTexture(GL_TEXTURE_2D, g_eye_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kEyeW, kEyeH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenRenderbuffers(1, &g_eye_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, g_eye_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, kEyeW, kEyeH);
    glGenFramebuffers(1, &g_eye_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_eye_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_eye_tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_eye_depth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fatal("eye fbo incomplete");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    // The game's VR settings as a headset would have them -- its defaults, then ./vr.txt --
    // so the preview shows what the game's hooks do: its world pitch, its depth layers and
    // what its eye filter leaves out.
    const VrConfig& c = g_eye_cfg = vr::load_config(".");
    gx::render_set_world_pitch(c.world_pitch_deg * 3.14159265f / 180.0f);
    gx::render_set_depth_layers(c.background_band, c.foreground_band, c.foreground_scale, c.hud_band, c.hud_band_scale);
    gx::render_set_hud_push(c.hud_push_below, c.hud_push_to);
    gx::render_set_view_space_world(c.view_space_world);
    gx::render_set_eye_filter(vr::game_hooks().eye_filter);
    gx::render_set_vr_morph(1.0f, nullptr);
}

// Column-major, as glUniformMatrix4fv takes them. The view is the identity: the eye is
// wherever the renderer's world transform puts it.
static void eye_matrices(float* proj, float* view, float* hud) {
    const float fov = 1.0f;   // tan(45 deg): a 90 degree vertical field
    const float aspect = (float)kEyeW / (float)kEyeH;
    const float u = g_eye_cfg.units_per_metre;
    const float n = g_eye_cfg.near_m * u, f = g_eye_cfg.far_m * u;
    memset(proj, 0, 16 * sizeof(float));
    proj[0] = 1.0f / (fov * aspect);
    proj[5] = 1.0f / fov;
    proj[10] = -(f + n) / (f - n);
    proj[11] = -1.0f;
    proj[14] = -(2.0f * f * n) / (f - n);
    memset(view, 0, 16 * sizeof(float));
    view[0] = view[5] = view[10] = view[15] = 1.0f;
    gx::render_hud_frame(g_eye_cfg.hud_distance_m * u, fov, g_eye_cfg.hud_scale, g_eye_cfg.hud_height_m * u,
                         g_eye_cfg.hud_pitch_deg * 3.14159265f / 180.0f, hud);
}

static void eye_dump(uint32_t n) {
    std::vector<uint8_t> px((size_t)kEyeW * kEyeH * 4), fl(px.size());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_eye_fbo);
    glReadPixels(0, 0, kEyeW, kEyeH, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    const size_t stride = (size_t)kEyeW * 4;
    for (int y = 0; y < kEyeH; y++) memcpy(&fl[y * stride], &px[(size_t)(kEyeH - 1 - y) * stride], stride);
    for (size_t i = 3; i < fl.size(); i += 4) fl[i] = 255;
    char path[512];
    snprintf(path, sizeof(path), "%s/eye_%05u.png", gx::g_dump_dir, n);
    write_png(path, fl.data(), kEyeW, kEyeH);
}

// Stringify, to quote the required GL version in a message without a format argument.
#define GCN_STR_(x) #x
#define GCN_STR(x) GCN_STR_(x)

static void on_interrupt() {
    // GCN_RAM_DUMP=<path>: the guest RAM at the interrupt, for reading the game's state offline.
    if (const char* path = getenv("GCN_RAM_DUMP")) {
        FILE* f = fopen(path, "wb");
        if (!f) perror("GCN_RAM_DUMP");
        else { ram_dump(f); fclose(f); fprintf(stderr, "RAM written to %s\n", path); }
    }
    plat_watchdog(2, 2);  // never hang in here (stdio locks may be held by other threads)
    input_log_end();
    input_map_shutdown();  // a wheel left pushing is a wheel pushing at nobody
    debug_dump_threads();
    plat_exit_now(1);
}

static void on_fault(const void* fault_addr, int code) {
    if (const char* path = getenv("GCN_RAM_DUMP")) {
        if (FILE* f = fopen(path, "wb")) { ram_dump(f); fclose(f); fprintf(stderr, "RAM written to %s\n", path); }
    }
    uintptr_t a = (uintptr_t)fault_addr;
    if (a >= (uintptr_t)g_mem && a < (uintptr_t)g_mem + 0x40000000)
        fprintf(stderr, "\nFAULT: guest memory access at (addr & 0x3FFFFFFF) = %08lX\n", (unsigned long)(a - (uintptr_t)g_mem));
    else
        fprintf(stderr, "\nFAULT: host address %p (code %d)\n", fault_addr, code);
    plat_watchdog(2, 2);
    input_log_end();
    input_map_shutdown();
    plat_backtrace_print();
    debug_dump_threads();
    plat_exit_now(1);
}

bool audio_open();

// ---------------------------------------------------------------------------
// Input: the keyboard and up to four game controllers -> the four GC pads, and
// controls.txt (input_map.h), whose devices and keys may name any of them.
// ---------------------------------------------------------------------------
static SDL_GameController* g_ctrl[4];  // a controller on each pad, as they arrive
static int g_players = 4;              // --players=N: how many pads a controller may take
static int g_keyboard_pad = 0;         // controls.txt's keyboard_pad, one less than the file's

static uint8_t axis_to_u8(int v, bool invert) {
    float f = v / 32767.0f;
    if (invert) f = -f;
    int r = 128 + (int)(f * 100.0f);
    return (uint8_t)std::clamp(r, 0, 255);
}

// The keyboard, and a game controller, each merged into `p`: buttons are added, and a
// stick or trigger is taken over only while it is pushed, so that they can share the pad
// with a headset's controllers (xr_desktop.cpp).
static void merge_keyboard(PadState& p) {
    const uint8_t* k = SDL_GetKeyboardState(nullptr);
    if (k[SDL_SCANCODE_RETURN]) p.buttons |= PAD_START;
    if (k[SDL_SCANCODE_X]) p.buttons |= PAD_A;
    if (k[SDL_SCANCODE_Z]) p.buttons |= PAD_B;
    if (k[SDL_SCANCODE_C]) p.buttons |= PAD_X;
    if (k[SDL_SCANCODE_S]) p.buttons |= PAD_Y;
    if (k[SDL_SCANCODE_D]) p.buttons |= PAD_Z;
    if (k[SDL_SCANCODE_Q]) { p.buttons |= PAD_L; p.trig_l = 255; }
    if (k[SDL_SCANCODE_W]) { p.buttons |= PAD_R; p.trig_r = 255; }
    if (k[SDL_SCANCODE_I]) p.buttons |= PAD_UP;
    if (k[SDL_SCANCODE_K]) p.buttons |= PAD_DOWN;
    if (k[SDL_SCANCODE_J]) p.buttons |= PAD_LEFT;
    if (k[SDL_SCANCODE_L]) p.buttons |= PAD_RIGHT;
    int sx = 0, sy = 0;
    if (k[SDL_SCANCODE_LEFT]) sx -= 100;
    if (k[SDL_SCANCODE_RIGHT]) sx += 100;
    if (k[SDL_SCANCODE_UP]) sy += 100;
    if (k[SDL_SCANCODE_DOWN]) sy -= 100;
    if (sx || sy) {
        p.stick_x = (uint8_t)(128 + sx);
        p.stick_y = (uint8_t)(128 + sy);
    }
}

// The buttons a player knows from their own console: the letters where a pad has the game's letters on it, else the places of a
// GameCube pad's buttons. AUTO goes by the controller that is connected.
enum Scheme { AUTO, KEYBOARD, PLAYSTATION, XBOX, GAMECUBE, SWITCH };
static int g_scheme = AUTO;
static bool named(SDL_GameController* c, const char* part) { const char* n = c ? SDL_GameControllerName(c) : nullptr; return n && strstr(n, part); }
static int scheme_of(SDL_GameController* c) {
    if (g_scheme != AUTO) return g_scheme;
    if (!c) return KEYBOARD;
    switch (SDL_GameControllerGetType(c)) {
        case SDL_CONTROLLER_TYPE_PS3: case SDL_CONTROLLER_TYPE_PS4: case SDL_CONTROLLER_TYPE_PS5: return PLAYSTATION;
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO: return SWITCH;
        default: return named(c, "GameCube") ? GAMECUBE : XBOX;
    }
}
// Its south, east, west and north button as the game's.
static const uint16_t* face_buttons(SDL_GameController* c) {
    static const uint16_t places[4] = {PAD_A, PAD_X, PAD_B, PAD_Y}, letters[4] = {PAD_A, PAD_B, PAD_X, PAD_Y}, nintendo[4] = {PAD_B, PAD_A, PAD_Y, PAD_X};
    const int s = scheme_of(c);
    // SDL already goes by the letters on Nintendo's own pads.
    if (c && (SDL_GameControllerGetType(c) == SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO || named(c, "GameCube"))) return s == PLAYSTATION ? places : letters;
    return s == XBOX ? letters : s == SWITCH ? nintendo : places;
}
static void show_buttons() {   // on the settings page
    using settings::Pad;
    switch (scheme_of(g_ctrl[0])) {
        case PLAYSTATION: settings::buttons(Pad::PLAYSTATION, {"Cross", "Square", "Circle", "Triangle", "R1", "L2", "R2", "Options"}); break;
        case XBOX: settings::buttons(Pad::XBOX, {"A", "B", "X", "Y", "RB", "LT", "RT", "Menu"}); break;
        case GAMECUBE: settings::buttons(Pad::GAMECUBE, {"A", "B", "X", "Y", "Z", "L", "R", "Start"}); break;
        case SWITCH: settings::buttons(Pad::SWITCH, {"A", "B", "X", "Y", "R", "ZL", "ZR", "+"}); break;
        default: settings::buttons(Pad::KEYS, {"X", "Z", "C", "S", "D", "Q", "W", "Enter"});
    }
}

static void merge_controller(int pad, PadState& p) {
    SDL_GameController* c = g_ctrl[pad];
    if (c) {
        auto b = [&](SDL_GameControllerButton btn) { return SDL_GameControllerGetButton(c, btn); };
        const uint16_t* face = face_buttons(c);
        if (b(SDL_CONTROLLER_BUTTON_A)) p.buttons |= face[0];
        if (b(SDL_CONTROLLER_BUTTON_B)) p.buttons |= face[1];
        if (b(SDL_CONTROLLER_BUTTON_X)) p.buttons |= face[2];
        if (b(SDL_CONTROLLER_BUTTON_Y)) p.buttons |= face[3];
        if (b(SDL_CONTROLLER_BUTTON_START)) p.buttons |= PAD_START;
        if (b(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) p.buttons |= PAD_Z;
        if (b(SDL_CONTROLLER_BUTTON_DPAD_UP)) p.buttons |= PAD_UP;
        if (b(SDL_CONTROLLER_BUTTON_DPAD_DOWN)) p.buttons |= PAD_DOWN;
        if (b(SDL_CONTROLLER_BUTTON_DPAD_LEFT)) p.buttons |= PAD_LEFT;
        if (b(SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) p.buttons |= PAD_RIGHT;
        int lx = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX);
        int ly = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY);
        // Each axis is the stick's while the stick is off centre on that axis, and the
        // D-pad's otherwise: both move the pad as they do on the console's own, at full
        // deflection from the D-pad as the keyboard's arrows are, and the stick takes an
        // axis back the moment it is pushed -- one axis drifting stops only its own D-pad.
        const int dx = (b(SDL_CONTROLLER_BUTTON_DPAD_RIGHT) ? 100 : 0) - (b(SDL_CONTROLLER_BUTTON_DPAD_LEFT) ? 100 : 0);
        const int dy = (b(SDL_CONTROLLER_BUTTON_DPAD_UP) ? 100 : 0) - (b(SDL_CONTROLLER_BUTTON_DPAD_DOWN) ? 100 : 0);
        if (abs(lx) > 4000) p.stick_x = axis_to_u8(lx, false);
        else if (dx) p.stick_x = (uint8_t)(128 + dx);
        if (abs(ly) > 4000) p.stick_y = axis_to_u8(ly, true);
        else if (dy) p.stick_y = (uint8_t)(128 + dy);
        int rx = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX);
        int ry = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY);
        if (abs(rx) > 1000 || abs(ry) > 1000) { p.cstick_x = axis_to_u8(rx, false); p.cstick_y = axis_to_u8(ry, true); }
        int lt = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        int rt = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        if (lt > 1000) { p.trig_l = std::max(p.trig_l, (uint8_t)(lt * 255 / 32767)); if (lt > 30000) p.buttons |= PAD_L; }
        if (rt > 1000) { p.trig_r = std::max(p.trig_r, (uint8_t)(rt * 255 / 32767)); if (rt > 30000) p.buttons |= PAD_R; }
    }
}

// The pad's rumble motor on its controller, renewed while it runs.
static bool g_rumble = true;
static void update_rumble(int pad) {
    static bool rumbling[4];
    const bool motor = g_rumble && pad_motor(pad);
    if (g_ctrl[pad] && (motor || rumbling[pad]))
        SDL_GameControllerRumble(g_ctrl[pad], motor ? 0x6000 : 0, motor ? 0xA000 : 0, motor ? 200 : 0);
    rumbling[pad] = motor;
}

// The first pad's sources: what a headset frontend merges into the pad it does not drive
// itself (xr_desktop.cpp).
static void merge_desktop_pad(PadState& p) {
    if (g_keyboard_pad == 0) merge_keyboard(p);
    if (g_ctrl[0]) merge_controller(0, p);
    input_map_apply(0, p);
    update_rumble(0);
}

// A controller takes the pad controls.txt pins it to, else the first free one, as long as
// it is one of the --players pads. Past that it is left alone, so an idle controller on the
// desk does not become player 3 and change whose pad a game polls.
static void open_controller(int device_index) {
    if (input_map_binds_index(device_index)) return;  // a device controls.txt binds is its own
    const char* name = SDL_GameControllerNameForIndex(device_index);
    int nth = 0;
    for (SDL_GameController* c : g_ctrl)
        if (c && SDL_GameControllerName(c) && name && !SDL_strcasecmp(SDL_GameControllerName(c), name)) nth++;
    int pad = input_map_pad_of_name(name, nth + 1);
    // A pin to a pad past --players, or one already taken, falls back to the first free one.
    if (pad >= 0 && (pad >= g_players || g_ctrl[pad])) pad = -1;
    for (int i = 0; i < g_players && pad < 0; i++)
        if (!g_ctrl[i]) pad = i;
    if (pad < 0) {
        if (const char* n = SDL_GameControllerNameForIndex(device_index))
            fprintf(stderr, "\"%s\" is not used: --players=%d fills every pad it allows\n", n, g_players);
        return;
    }
    SDL_GameController* c = SDL_GameControllerOpen(device_index);
    if (!c) { fprintf(stderr, "controller %d: %s\n", device_index, SDL_GetError()); return; }
    g_ctrl[pad] = c;
    fprintf(stderr, "player %d: \"%s\"\n", pad + 1, SDL_GameControllerName(c) ? SDL_GameControllerName(c) : "?");
}

static void close_controller(SDL_JoystickID id) {
    for (int i = 0; i < 4; i++) {
        if (!g_ctrl[i] || SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_ctrl[i])) != id) continue;
        fprintf(stderr, "player %d: \"%s\" disconnected\n", i + 1,
                SDL_GameControllerName(g_ctrl[i]) ? SDL_GameControllerName(g_ctrl[i]) : "?");
        SDL_GameControllerClose(g_ctrl[i]);
        g_ctrl[i] = nullptr;
    }
}

static void update_pad() {
    for (int pad = 0; pad < 4; pad++) {
        PadState p;
        // The first pad always answers: the keyboard and controls.txt drive it, and a game
        // polling it expects something there.
        p.connected = pad == 0 || pad == g_keyboard_pad || g_ctrl[pad] || input_map_pad_bound(pad);
        if (pad == g_keyboard_pad) merge_keyboard(p);
        if (g_ctrl[pad]) merge_controller(pad, p);
        input_map_apply(pad, p);
        if (pad == 0) input_script_apply(p);
        if (pad == 0) { show_buttons(); settings::input(p); }
        else if (settings::is_open()) { p = PadState{}; p.connected = true; }
        update_rumble(pad);
        pad_set_state(pad, p);
    }
}

// Set once the window exists, so the fullscreen toggle below can reach it: pump_events is
// also handed to a VR frontend as a function pointer, so it cannot take it as a parameter.
static SDL_Window* g_window = nullptr;
static bool g_fullscreen = false;

// Desktop fullscreen, not SDL_WINDOW_FULLSCREEN: a 4:3 game on a 16:10 screen keeps its
// aspect and gets bars, and the desktop is left at the resolution the display had.
static void set_fullscreen(bool on) {
    if (!g_window) return;
    g_fullscreen = on;
    SDL_SetWindowFullscreen(g_window, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    settings::set("fullscreen", on);
}

// The first disc image in rom/ whose disc ID is `id`, under any name.
bool di_wanted_form(PlatFile* f, const char* id);   // hw/di.cpp
static std::string find_rom(const char* id) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it("rom", ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        uint8_t h[6] = {};
        PlatFile* f = plat_open_read(it->path().string().c_str());
        bool ok = f && plat_read_at(f, 0, h, 6);
        if (ok && !memcmp(h, "CISO", 4)) ok = plat_read_at(f, 0x8000, h, 6);
        ok = ok && !memcmp(h, id, 6) && di_wanted_form(f, id);
        if (f) plat_close(f);
        if (ok) return it->path().string();
    }
    return {};
}
#ifndef GAME_TEXT_DISC   // where only the text differs: the disc with the other text
#define GAME_TEXT_DISC GAME_VOICES
#endif
#ifdef GAME_REGION
static std::string other_exe, other_disc;   // the program and the disc of the other language's text, when they are there
static void find_other_text(char** argv) {
    other_exe = (std::filesystem::path(argv[0]).parent_path() / GAME_OTHER_PROGRAM).string();
    other_disc = find_rom(GAME_TEXT_DISC);
}
// Starts it with the options as they were given.
static void start_other_text(char** args) {
    putenv(const_cast<char*>("GCN_DISC2="));   // the other disc is another one there
    static std::vector<std::string> kept = {other_exe};
    for (char** a = args + 1; *a; a++) if (**a == '-') kept.push_back(*a);
    kept.push_back(other_disc);
    static std::vector<char*> a;
    for (std::string& s : kept) a.push_back(s.data());
    a.push_back(nullptr);
    plat_relaunch(a.data());
}
#endif

// The rows of the settings page (settings.h) on a computer. The language rows come first and only where there is a choice.
extern std::atomic<int> g_audio_volume;
bool voices_there();
void voices_choose(bool other);
static int g_scale_asked;   // --scale=: for this run, over what was chosen before
static void settings_rows(char** argv) {
    using settings::add;
    using settings::Row;
#ifdef GAME_REGION        // 0 English, 1 Japanese: this program's own language; the other's program and disc are named beside it
    static const std::vector<std::string> languages = {"English", "Japanese"};
    if (!other_disc.empty() && plat_readable(other_exe.c_str()))
        add({"text", "Language", "Text", "The language of the menus, the story and everything written.", languages, GAME_REGION, nullptr, true, true});
    if (voices_there())
        add({"voices", "Language", "Voices", "The voices of the fighters, the announcer and the story.", languages, GAME_REGION,
             [](int v) { voices_choose(v != GAME_REGION); }, false, true});
    // With one disc: what the other one would add, and where it goes.
#ifndef GAME_OTHER_DISC
#define GAME_OTHER_DISC (GAME_REGION ? "English disc image" : "Japanese disc image")
#endif
    static const std::string hint = std::string("To choose ") + languages[1 - GAME_REGION] + " as well, put " + (GAME_OTHER_DISC[0] == 'e' ? "the " : "your own ") + GAME_OTHER_DISC + " into the rom folder beside the game. Its file name does not matter.";
    if (other_disc.empty()) {
        add({"text1", "Language", "Text", hint, {languages[GAME_REGION]}, 0, [](int) {}});
#ifdef GAME_VOICES
        add({"voices1", "Language", "Voices", hint, {languages[GAME_REGION]}, 0, [](int) {}});
#endif
    }
#endif
#ifdef GAME_TRANSLATED   // the disc has Japanese text only; English is put in as it is drawn
    add({"translation", "Language", "Text", GAME_TRANSLATED, {"English", "Japanese"}, 0, [](int v) { g_translated = v == 0; }});
#endif
#ifdef GAME_LANGUAGES    // the disc's own languages: {"English", '1'}, ... as the console's menu numbers them
    static const struct { const char* name; char number; } table[] = {GAME_LANGUAGES};
    std::vector<std::string> names;
    for (const auto& l : table) names.push_back(l.name);
    add({"language", "Language", "Text", "The language of the menus, the story and everything written.", names, 0, [](int v) {
             static bool first = true;     // the game asks once, at its start: a later change waits for the next one
             static char e[] = "GCN_LANGUAGE=0";
             if (first && !getenv("GCN_LANGUAGE")) { e[sizeof e - 2] = table[v].number; putenv(e); }
             first = false;
         }, false, true});
#endif
    static char** args;
    args = argv;
    settings::on_restart([] {
#ifdef GAME_REGION
        if (settings::value("text", GAME_REGION) != GAME_REGION) {
            start_other_text(args);
        }
#endif
        plat_relaunch(args);
    });
    static const std::vector<std::string> no_yes = {"Off", "On"};
    // Window sizes in the picture's own shape, as many as the screen has room for.
    static std::vector<int> widths;
    std::vector<std::string> sizes;
    SDL_Rect screen{0, 0, 1280, 960};
    SDL_GetDisplayUsableBounds(SDL_GetWindowDisplayIndex(g_window), &screen);
    int now_w = 0, now_h = 0, pick = 0;
    SDL_GetWindowSize(g_window, &now_w, &now_h);
    for (int w : {640, 800, 960, 1280, 1600, 1920, 2560, 3840}) {
        const int h = w * SCREEN_H / SCREEN_W;
        if (!widths.empty() && (w > screen.w || h > screen.h)) break;
        widths.push_back(w);
        sizes.push_back(std::to_string(w) + " × " + std::to_string(h));
        if (w <= now_w) pick = (int)widths.size() - 1;
    }
    add({"fullscreen", "Picture", "Full screen", "Fills the whole screen. F11 does the same at any time.", no_yes, g_fullscreen, [](int v) { if ((v != 0) != g_fullscreen) set_fullscreen(v != 0); }});
    add({"window", "Picture", "Window size", "The size of the window when it is not full screen.", sizes, pick, [](int v) {
             SDL_SetWindowSize(g_window, widths[v], widths[v] * SCREEN_H / SCREEN_W);
             SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
         }});
    add({"scale", "Picture", "Sharpness", "How finely the game is drawn. 1x is the console's own picture; higher needs a stronger graphics card.",
         {"1x", "2x", "3x", "4x", "5x", "6x"}, 1, [](int v) { gx::render_set_internal_scale(g_scale_asked ? g_scale_asked : v + 1); g_scale_asked = 0; }});
    static auto picture = [] { gx::render_set_picture(settings::value("shape") == 1, settings::value("filter") == 1); };
    add({"shape", "Picture", "Picture shape", "Original keeps the console's shape. Fill stretches the picture over the whole window.", {"Original", "Fill"}, 0, [](int) { picture(); }});
    add({"filter", "Picture", "Picture edges", "Smooth softens the edges of the picture's dots, Sharp shows them as they are.", {"Smooth", "Sharp"}, 0, [](int) { picture(); }});
    add({"vsync", "Picture", "Screen sync", "Stops the picture from tearing. Turn it off for the quickest response to the buttons.", no_yes, 0, [](int v) { SDL_GL_SetSwapInterval(v); }});
    picture();
    std::vector<std::string> percent;
    for (int v = 0; v <= 100; v += 10) percent.push_back(std::to_string(v) + "%");
    add({"volume", "Sound and controls", "Volume", "Everything the game plays. Music and effects have their own settings in the game's Options.", percent, 10, [](int v) { g_audio_volume = v * 10; }});
    add({"controls", "Sound and controls", "Buttons", "The controller whose buttons you know. Automatic goes by the one that is connected. The keyboard always works too.",
         {"Automatic", "PC keyboard", "PlayStation", "Xbox", "Nintendo GameCube", "Nintendo Switch"}, AUTO, [](int v) { g_scheme = v; show_buttons(); }, false, false, true});
    add({"rumble", "Sound and controls", "Vibration", "Lets the controller vibrate when the game asks for it.", no_yes, 1, [](int v) { g_rumble = v != 0; }});
}
#ifndef GAME_VOICES
bool voices_there() { return false; }
void voices_choose(bool) {}
#endif

// The window's events. False once the user has asked to quit.
static bool pump_events() {
    SDL_Event e;
    bool running = true;
    while (SDL_PollEvent(&e)) {
        input_map_event(e);
        if (e.type == SDL_QUIT) running = false;
        else if (e.type == SDL_CONTROLLERDEVICEADDED) open_controller(e.cdevice.which);
        else if (e.type == SDL_CONTROLLERDEVICEREMOVED) close_controller(e.cdevice.which);
        else if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_ESCAPE) running = false;
        else if (e.type == SDL_KEYDOWN && e.key.repeat == 0 &&
                 e.key.keysym.scancode == SDL_SCANCODE_F1) { if (settings::is_open()) settings::close(); else settings::request_open(); }
        else if (e.type == SDL_KEYDOWN && e.key.repeat == 0 &&
                 (e.key.keysym.scancode == SDL_SCANCODE_F11 ||
                  (e.key.keysym.scancode == SDL_SCANCODE_RETURN && (e.key.keysym.mod & KMOD_ALT))))
            set_fullscreen(!g_fullscreen);
    }
    return running;
}

// ---------------------------------------------------------------------------
int main(int argc, char** argv) {
    // The game resetting the console starts it again in a fresh process, as a power cycle
    // would -- except in a replay, which would only replay itself from the start again.
    static char** s_argv = argv;
    set_reset_handler([](uint32_t, uint32_t) {
        if (input_replay_active()) return;
        plat_relaunch(s_argv);
    });
    // Default: what the build was configured with, else the first image in ./rom, else the
    // tree tools/extract_disc.py made there.
    std::string iso_default = GCN_DEFAULT_ISO;
    if (!plat_readable(iso_default.c_str())) iso_default = find_rom(GCN_DISC_ID);
    if (iso_default.empty()) iso_default = plat_find_file("rom", ".iso");
    if (iso_default.empty()) iso_default = plat_find_file("rom", ".ciso");
    if (iso_default.empty() && plat_is_dir("rom/disc")) iso_default = "rom/disc";
    const char* iso = iso_default.c_str();
    bool headless = false, hidden = false, input_log = true, first_person = false, fast = false, vr = false;
    bool verify_patch = false;
    std::string input_log_dir, replay_dir;
    // --record=<file>[ --record-size=WxH]: a movie of the window with the game's audio (record.h).
    const char* record_to = nullptr;
    int record_w = 2560, record_h = 1440;
    const char* controls = "controls.txt";
    bool test_ffb = false, list_controls = false, list_devices = false;
    // --telemetry[=host:port]: the game's motion to a motion platform (telemetry.h).
    const char* telemetry_to = getenv("GCN_TELEMETRY");
    int scale = 2;
    bool fullscreen = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--log-all")) for (auto& e : g_log_enabled) e = true;
        else if (!strncmp(argv[i], "--log=", 6)) {
            if (!log_enable_list(argv[i] + 6)) { fprintf(stderr, "--log: unknown category in %s (cpu,os,hw,dvd,gx,vi,si,exi,dsp,ai,thr)\n", argv[i] + 6); return 1; }
        }
        else if (!strcmp(argv[i], "--eye")) g_eye_mode = true;
        else if (!strcmp(argv[i], "--vr")) vr = true;
        else if (!strcmp(argv[i], "--list-controls")) list_controls = true;
        else if (!strcmp(argv[i], "--list-devices")) list_devices = true;
        else if (!strcmp(argv[i], "--test-ffb")) test_ffb = true;
        else if (!strncmp(argv[i], "--controls=", 11)) controls = argv[i] + 11;
        else if (!strncmp(argv[i], "--players=", 10)) g_players = std::clamp(atoi(argv[i] + 10), 1, 4);
        else if (!strcmp(argv[i], "--telemetry")) telemetry_to = "";
        else if (!strncmp(argv[i], "--telemetry=", 12)) telemetry_to = argv[i] + 12;
        else if (!strcmp(argv[i], "--first-person")) first_person = true;
        else if (!strcmp(argv[i], "--no-input-log")) input_log = false;
        else if (!strncmp(argv[i], "--input-log=", 12)) input_log_dir = argv[i] + 12;
        else if (!strncmp(argv[i], "--replay=", 9)) replay_dir = argv[i] + 9;
        else if (!strcmp(argv[i], "--sample")) debug_sampler_start();
        else if (!strcmp(argv[i], "--no-music")) { void audio_mute_music(bool); audio_mute_music(true); }
        else if (!strncmp(argv[i], "--record=", 9)) record_to = argv[i] + 9;
        else if (!strncmp(argv[i], "--record-size=", 14)) sscanf(argv[i] + 14, "%dx%d", &record_w, &record_h);
        else if (!strcmp(argv[i], "--headless")) headless = true;
        else if (!strcmp(argv[i], "--verify-patch")) verify_patch = true;
        else if (!strcmp(argv[i], "--hidden")) hidden = true;
        else if (!strcmp(argv[i], "--fast")) fast = true;
        else if (!strcmp(argv[i], "--cull-swap")) gx::g_cull_swap = true;
        else if (!strcmp(argv[i], "--fullscreen")) fullscreen = true;
        else if (!strncmp(argv[i], "--scale=", 8)) scale = g_scale_asked = atoi(argv[i] + 8);
        else if (!strncmp(argv[i], "--dump-dir=", 11)) gx::g_dump_dir = argv[i] + 11;
        else if (!strncmp(argv[i], "--dump-every=", 13)) gx::g_dump_every = atoi(argv[i] + 13);
        else if (argv[i][0] != '-') iso = argv[i];
    }
    // After the loop, so that a --controls= later on the command line is the file read.
    if (list_controls) return input_map_probe(controls);
    if (list_devices) return input_map_list_devices(controls);
    if (test_ffb) return input_map_test_ffb(controls);
    plat_install_crash_handlers(on_interrupt, on_fault);
    if (record_to && !record::start(record_to, record_w, record_h, 60)) return 1;
    if (telemetry_to && !telemetry::configure(telemetry_to)) {
        fprintf(stderr, "--telemetry: could not set up the telemetry socket\n");
        return 1;
    }
#ifndef GCN_OPENXR
    if (vr) {
        fprintf(stderr, "--vr: this build has no OpenXR frontend (GCN_OPENXR is off, or this platform has none).\n");
        return 1;
    }
#endif

#ifdef GAME_REGION
    // The language that was chosen last time, whichever program the shortcut names.
    find_other_text(argv);
    settings::load("saves/settings.txt");
    if (settings::value("text", GAME_REGION) == !GAME_REGION && !other_disc.empty() && plat_readable(other_exe.c_str())) start_other_text(argv);
#endif
    if (!plat_readable(iso)) {
        fprintf(stderr, "No game disc found. Put your " GCN_GAME_TITLE " .iso or .ciso in rom/, or run\n"
                        "tools/extract_disc.py on it once and keep the tree it makes in rom/disc.\n");
        return 1;
    }
    // --verify-patch: does the patch this tree carries decode from it? xdelta's windows
    // each carry the checksum of the target piece they rebuild, so decoding them all against
    // the tree proves the tree is the disc the patch was made from -- or shows where the two
    // dumps differ.
    if (verify_patch) {
        di_init(iso);
        int decoded = 0, matched = 0, windows = 0;
        uint64_t first_unmatched = 0;
        if (!di_verify_patch(&decoded, &matched, &windows, &first_unmatched)) {
            fprintf(stderr, "%s carries no patch: no patch.manifest beside disc.manifest\n", iso);
            return 1;
        }
        if (matched == windows) {
            printf("patch verifies: all %d windows decode from this disc\n", windows);
            return 0;
        }
        if (decoded == windows) {
            printf("patch fits this disc: %d of %d windows match, the %d that do not differ in"
                   " space no file owns (first at %llX)\n",
                   matched, windows, windows - matched, (unsigned long long)first_unmatched);
            return 0;
        }
        fprintf(stderr,
                "patch does not fit: %d of %d windows decode, %d match; first that does not"
                " rebuild target offset %llX\n",
                decoded, windows, matched, (unsigned long long)first_unmatched);
        return 1;
    }
    mem_init();
    timing_init();
    if (fast) clock_set_scale(0);  // run as fast as the host allows; the game sees 60 Hz regardless
    input_script_init();

    // Every run records what the guest read from the controller, so that a route to
    // wherever something went wrong can be played back with --replay=<dir>. See
    // input_log.h. --no-input-log turns it off; --input-log=<dir> names the directory.
    // The memory card is snapshotted into the log, and a replay runs on a scratch copy
    // of that snapshot rather than the real card.
    std::string replay_card;
    if (!replay_dir.empty()) {
        if (!input_replay_load(replay_dir, replay_card)) return 1;
        if (!replay_card.empty()) g_memcard_path = replay_card.c_str();
    }
    if (input_log) {
        if (input_log_dir.empty()) {
            char stamp[64];
            time_t now = time(nullptr);
            strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&now));
            input_log_dir = std::string("saves/inputs/") + stamp;
        }
        input_log_start(input_log_dir, replay_card.empty() ? "saves/memcard_a.raw" : replay_card);
    }

    if (headless) {
        uint32_t entry = boot_load(iso);
        threads_start_boot(entry);
        for (;;) {
            PadState p;
            p.connected = true;
            input_script_apply(p);
            pad_set_state(0, p);
            auto b = gx::take_batch(5);  // discard
            (void)b;
        }
    }

#ifdef _WIN32
    SDL_SetMainReady();
#endif
    // Joysticks are read without the window's focus: in --vr the headset has it, and a
    // wheel or pedals have no reason to stop when another window is clicked.
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_HAPTIC) != 0) fatal("SDL_Init: %s", SDL_GetError());
    input_map_load(controls);
    g_keyboard_pad = input_map_keyboard_pad();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    const bool gl_debug = getenv("GCN_GL_DEBUG") != nullptr;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG |
                                                  (gl_debug ? SDL_GL_CONTEXT_DEBUG_FLAG : 0));
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    // Open at the size the game wants, shrunk to fit the display. 1280x960 is taller than
    // a 1280x800 Steam Deck screen, and the game would start with its bottom edge off it.
    // The renderer letterboxes to 4:3 whatever the window is, so the fit keeps the aspect.
    int win_w = 1280, win_h = 1280 * SCREEN_H / SCREEN_W;
    SDL_Rect usable;
    if (SDL_GetDisplayUsableBounds(0, &usable) == 0 && usable.w > 0 && usable.h > 0 &&
        (win_w > usable.w || win_h > usable.h)) {
        win_w = usable.w;
        win_h = win_w * SCREEN_H / SCREEN_W;
        if (win_h > usable.h) {
            win_h = usable.h;
            win_w = win_h * SCREEN_W / SCREEN_H;
        }
    }
    SDL_Window* win = SDL_CreateWindow(GCN_APP_LABEL, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       win_w, win_h, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
                                       (hidden ? SDL_WINDOW_HIDDEN : 0) |
                                       (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));
    if (!win) fatal("SDL_CreateWindow: %s", SDL_GetError());
    g_window = win;
    g_fullscreen = fullscreen;
    // Ask for the newest core profile first: the renderer needs only GCN_GL_MAJOR.MINOR, but an
    // OpenXR runtime may want more of the context it shares (Meta's wants 4.0), and drivers
    // hand back exactly the version asked for.
    SDL_GLContext ctx = nullptr;
    static const int kTry[][2] = {{4, 6}, {4, 5}, {4, 3}, {4, 1}, {4, 0}};
    for (const auto& v : kTry) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, v[0]);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, v[1]);
        if ((ctx = SDL_GL_CreateContext(win))) break;
    }
    if (!ctx) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, GCN_GL_MAJOR);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, GCN_GL_MINOR);
        ctx = SDL_GL_CreateContext(win);
    }
    static const char* kGLHelp =
        "  The renderer needs an OpenGL " GCN_STR(GCN_GL_MAJOR) "." GCN_STR(GCN_GL_MINOR)
        " core profile. If this host only\n"
        "  offers legacy OpenGL (\"GDI Generic\" 1.1, typical for a VM with no GL driver),\n"
        "  install a GL implementation that provides it -- see docs/dev/graphics.md.";
    if (!ctx) fatal("SDL_GL_CreateContext: %s\n%s", SDL_GetError(), kGLHelp);
    SDL_GL_SetSwapInterval(0);
    // A legacy driver still "loads": it resolves the GL 1.1 exports and leaves every
    // 2.0+ entry point null, so check the version before handing off to the renderer.
    int glver = gl_load_with(SDL_GL_GetProcAddress);
    if (glver < GCN_GL_VERSION_MIN) {
        fatal("OpenGL %d.%d is too old (got \"%s\" / \"%s\")\n%s",
              glver / 10, glver % 10, glGetString(GL_VERSION) ? (const char*)glGetString(GL_VERSION) : "?",
              glGetString(GL_RENDERER) ? (const char*)glGetString(GL_RENDERER) : "?", kGLHelp);
    }
    LOG(LOG_GX, "GL: %s / %s", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    if (gl_debug) gl_debug_enable(SDL_GL_GetProcAddress);
    // Beside the memory card: both are state this machine accumulates for this game.
    plat_make_dirs("saves");
    gx::render_set_shader_cache("saves/shaders.bin");
#ifdef GCN_OPENXR
    // --vr: the headset takes over from here, the window staying up as a mirror.
    if (vr) {
        const int rc = xr_desktop_main({win, pump_events, merge_desktop_pad}, iso);
        record::finish();
        input_log_end();
        input_map_shutdown();
        threads_request_quit();
        plat_exit_now(rc);
    }
#endif
    gx::render_init(scale);
    if (g_eye_mode) eye_init();
    if (first_person) gx::render_set_first_person(true);
    if (gx::g_dump_dir) plat_make_dirs(gx::g_dump_dir);

    audio_open();

#ifdef GAME_VOICES
    if (const std::string other = find_rom(GAME_VOICES); !other.empty() && !getenv("GCN_DISC2")) {
        static std::string set;   // putenv keeps the text
        set = "GCN_DISC2=" + other;
        putenv(set.data());
    }
#endif
    uint32_t entry = boot_load(iso);
    settings::load("saves/settings.txt");
    settings_rows(argv);
    threads_start_boot(entry);

    bool running = true;
    uint32_t frames = 0;
    const float theater_stereo_m = getenv("GCN_THEATER_STEREO") ? (float)atof(getenv("GCN_THEATER_STEREO")) : 0.0f;
    auto t0 = std::chrono::steady_clock::now();
    while (running) {
        running = pump_events();
        update_pad();
        int dw, dh;
        SDL_GL_GetDrawableSize(win, &dw, &dh);
        gx::render_set_window_size(dw, dh);
        auto b = gx::take_batch(4);
        if (!b) continue;
        // GCN_STEREOLOG=1: what the game's stereo hook (vr_game.h) would have a headset
        // show, whenever the answer changes, numbered as the frame dumps are.
        static const bool stereolog = getenv("GCN_STEREOLOG") != nullptr;
        if (stereolog && vr::game_hooks().wants_stereo) {
            static int last = -1;
            const int want = vr::game_hooks().wants_stereo(*b) ? 1 : 0;
            if (want != last) {
                last = want;
                fprintf(stderr, "[stereo] frame %u: %s\n", gx::present_count(), want ? "stereo" : "theater");
            }
        }
        bool presented;
        if (g_eye_mode) {
            float P[16], V[16], H[16];
            eye_matrices(P, V, H);
            gx::render_set_vr_eye(P, V, H);
            presented = gx::render_execute_eye(*b, g_eye_fbo, kEyeW, kEyeH, true);
            static uint32_t eye_frames = 0;
            eye_frames++;
            if (gx::g_dump_dir && gx::g_dump_every && eye_frames % gx::g_dump_every == 0) eye_dump(eye_frames);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, g_eye_fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            glBlitFramebuffer(0, 0, kEyeW, kEyeH, 0, 0, dw, dh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        } else if (theater_stereo_m > 0.0f &&
                   (!vr::game_hooks().wants_panel_pair || vr::game_hooks().wants_panel_pair(*b))) {
            // GCN_THEATER_STEREO=<metres>: the flat frame as the stereo pair a headset
            // would hang on its panel, the eyes that far apart; the window shows the right
            // eye's, and the frame dumps come in pairs (_l, _r). The panel is the headset
            // frontend's, 3.2 m wide (kQuadW there), in the game's units. A frame the game
            // wants flat (wants_panel_pair) is drawn flat, as the headset does.
            static const float u = [] {
                VrConfig d;
                if (vr::game_hooks().config_defaults) vr::game_hooks().config_defaults(d);
                gx::render_set_panel_band(d.panel_band);
                return d.units_per_metre;
            }();
            presented = gx::render_execute_stereo_pair(*b, 0, 0, theater_stereo_m * u, 3.2f * u);
        } else {
            presented = gx::render_execute(*b);
        }
        if (presented) {
            // macOS (GL on Metal) only presents correctly with the window framebuffer bound.
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            if (record::active()) {
                int rw, rh;
                SDL_GL_GetDrawableSize(win, &rw, &rh);
                record::frame(0, rw, rh);
            }
            if (settings::is_open()) {
                bool changed;
                const uint32_t* page = settings::image(&changed);
                gx::render_overlay(page, settings::W, settings::H, changed);
                // With --dump-every, the window as the player sees it as well.
                if (gx::g_dump_dir && gx::g_dump_every && gx::present_count() % gx::g_dump_every == 0) {
                    std::vector<uint8_t> px((size_t)dw * dh * 4);
                    glReadPixels(0, 0, dw, dh, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
                    char name[256];
                    snprintf(name, sizeof name, "%s/page_%05u.png", gx::g_dump_dir, gx::present_count());
                    std::vector<uint8_t> up(px.size());
                    for (int y = 0; y < dh; y++) memcpy(&up[(size_t)y * dw * 4], &px[(size_t)(dh - 1 - y) * dw * 4], (size_t)dw * 4);
                    write_png(name, up.data(), dw, dh);
                }
            }
            SDL_GL_SwapWindow(win);
            frames++;
            auto now = std::chrono::steady_clock::now();
            double secs = std::chrono::duration<double>(now - t0).count();
            if (secs >= 2.0) {
                char title[128];
                snprintf(title, sizeof(title), GCN_APP_LABEL " - %.1f fps", frames / secs);
                SDL_SetWindowTitle(win, title);
                frames = 0;
                t0 = now;
            }
        }
    }
    record::finish();
    input_log_end();
    input_map_shutdown();
    threads_request_quit();
    plat_exit_now(0);
}
