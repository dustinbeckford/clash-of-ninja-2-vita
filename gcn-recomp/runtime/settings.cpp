#include "settings.h"
#include "runtime.h"
#include "platform.h"
#include "settings_font.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

bool g_translated = true;

namespace settings {
namespace {
std::vector<Row> g_rows;
std::map<std::string, int> g_file;
std::string g_path;
std::function<void()> g_restart;
Pad g_pad = Pad::GAMECUBE;
std::vector<std::string> g_names = {"A", "B", "X", "Y", "Z", "L", "R", "Start"};
enum { BUTTON_A, BUTTON_B, BUTTON_X, BUTTON_Y, BUTTON_Z, BUTTON_L, BUTTON_R };
std::atomic<bool> g_open{false}, g_asked{false};
std::vector<uint32_t> g_px;
std::vector<int> g_before;                    // the values the running game started with
std::vector<int> g_kept;                      // the values when the page opened: what undoing goes back to
bool g_dirty = true, g_wait_release = false, g_confirm = false;
int g_tab = 0, g_sel = 0;

std::vector<std::string> tabs() {
    std::vector<std::string> t;
    for (const Row& r : g_rows) if (std::find(t.begin(), t.end(), r.tab) == t.end()) t.push_back(r.tab);
    return t;
}
std::vector<int> rows_of(int tab) {
    std::vector<int> v;
    const auto t = tabs();
    for (int i = 0; i < (int)g_rows.size(); i++) if (tab < (int)t.size() && g_rows[i].tab == t[tab]) v.push_back(i);
    return v;
}
bool needs_restart() {
    for (size_t i = 0; i < g_rows.size(); i++) if (g_rows[i].restart && g_rows[i].value != g_before[i]) return true;
    return false;
}
bool changed() {
    for (size_t i = 0; i < g_rows.size() && i < g_kept.size(); i++) if (g_rows[i].value != g_kept[i]) return true;
    return false;
}
bool will_restart() { return g_restart && needs_restart(); }
const char* confirm_label() { return will_restart() ? "Confirm and restart the game" : "Confirm changes"; }

void save() {
    if (g_path.empty()) return;
    for (const Row& r : g_rows) g_file[r.key] = r.value;
    // Beside it first: a file cut short by a power loss would lose every choice.
    const std::string part = g_path + ".new";
    FILE* f = fopen(part.c_str(), "w");
    if (!f) { fprintf(stderr, "[settings] cannot write %s\n", part.c_str()); return; }
    bool ok = true;
    for (const auto& [k, v] : g_file) ok &= fprintf(f, "%s=%d\n", k.c_str(), v) > 0;
    ok &= fclose(f) == 0;
    if (!ok || !plat_replace_file(part.c_str(), g_path.c_str())) fprintf(stderr, "[settings] cannot write %s\n", g_path.c_str());
}

// ---- drawing ----
constexpr uint32_t rgb(uint32_t c) { return (c >> 16 & 255) | (c & 0xFF00) | (c & 255) << 16; }
void blend(int x, int y, uint32_t c, uint32_t a) {   // c: 0xRRGGBB
    if (x < 0 || y < 0 || x >= W || y >= H || !a) return;
    uint32_t& d = g_px[(size_t)y * W + x];
    const uint32_t s = rgb(c) | 0xFF000000u, na = 255 - a;
    uint32_t o = 0;
    for (int k = 0; k < 32; k += 8) o |= std::min(255u, ((s >> k & 255) * a + (d >> k & 255) * na + 127) / 255) << k;
    d = o;
}
void rect(int x, int y, int w, int h, uint32_t c, uint32_t a = 255) {
    for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++) blend(i, j, c, a);
}
const SettingsGlyph& glyph(const SettingsFont& f, uint32_t code) {
    for (int i = 0; i < kSettingsGlyphCount; i++) if (f.glyphs[i].code == code) return f.glyphs[i];
    return f.glyphs['?' - 32];
}
uint32_t next_code(const char*& s) {
    const uint8_t a = (uint8_t)*s++;
    if (a < 0x80) return a;
    uint32_t v = a & (a >= 0xE0 ? 0x0F : 0x1F);
    for (int n = a >= 0xE0 ? 2 : 1; n && (*s & 0xC0) == 0x80; n--) v = v << 6 | (*s++ & 0x3F);
    return v;
}
int text_width(int font, const std::string& t) {
    int w = 0;
    for (const char* s = t.c_str(); *s;) w += glyph(kSettingsFonts[font], next_code(s)).advance;
    return w;
}
void text_plain(int font, int x, int y, const std::string& t, uint32_t c, uint32_t alpha) {
    const SettingsFont& f = kSettingsFonts[font];
    for (const char* s = t.c_str(); *s;) {
        const SettingsGlyph& g = glyph(f, next_code(s));
        for (int j = 0; j < g.h; j++) for (int i = 0; i < g.w; i++) {
            const uint8_t b = kSettingsPixels[g.at + j * ((g.w + 1) / 2) + i / 2];
            blend(x + g.x + i, y + g.y + j, c, (i & 1 ? b & 15 : b >> 4) * 17 * alpha / 255);
        }
        x += g.advance;
    }
}
void text(int font, int x, int y, const std::string& t, uint32_t c) {   // with the dark edge the games' own letters have
    for (const auto& d : {std::pair{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {2, 2}}) text_plain(font, x + d.first, y + d.second, t, 0x05060C, 170);
    text_plain(font, x, y, t, c, 255);
}
void arrow(int x, int y, int dir, uint32_t c) {   // 9 wide, 16 high
    for (int i = 0; i < 9; i++) { const int h = dir < 0 ? i : 8 - i; rect(x + i, y + 8 - h, 1, 2 * h + 1, c); }
}
void wrapped(int font, int x, int y, int width, int line, const std::string& t, uint32_t c) {
    std::string now, word;
    auto put = [&](const std::string& w) {
        const std::string both = now.empty() ? w : now + " " + w;
        if (!now.empty() && text_width(font, both) > width) { text(font, x, y, now, c); y += line; now = w; } else now = both;
    };
    for (char ch : t + " ") if (ch == ' ') { if (!word.empty()) put(word); word.clear(); } else word += ch;
    if (!now.empty()) text(font, x, y, now, c);
}

constexpr uint32_t ORANGE = 0xFF8020, WHITE = 0xFFFFFF, GREY = 0x9AA3BC;
constexpr int LEFT = 150, RIGHT = 900, TOP = 162, STEP = 46, SHOWN = 6;

// ---- the player's buttons ----
// A shape by its distance to a point (below zero inside), with a soft edge.
template <class F> void shape(int x, int y, int w, int h, uint32_t c, F distance) {
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++)
        blend(x + i, y + j, c, (uint32_t)(255 * std::clamp(0.5f - distance(i + 0.5f, j + 0.5f), 0.0f, 1.0f)));
}
bool is_round(int b) { return b <= BUTTON_Y && g_pad != Pad::KEYS && !(g_pad == Pad::GAMECUBE && (b == BUTTON_X || b == BUTTON_Y)); }
int button_width(int b) { return is_round(b) ? 32 : std::max(32, text_width(0, g_names[b]) + 18); }
// The picture of a button, 32 high; returns its width.
int button(int x, int y, int b) {
    const std::string& name = g_names[b];
    const int w = button_width(b);
    if (is_round(b)) {
        uint32_t back = 0x23262E, sign = WHITE;
        if (g_pad == Pad::XBOX) sign = b == BUTTON_A ? 0x7CD04A : b == BUTTON_B ? 0xF0584C : b == BUTTON_X ? 0x4AA8F0 : 0xF8C83C;
        if (g_pad == Pad::GAMECUBE) { back = b == BUTTON_A ? 0x0FA08C : 0xC8283C; }
        if (g_pad == Pad::SWITCH) back = 0x3A3D44;
        const float c = 16;
        shape(x, y, 32, 32, 0x9AA3BC, [&](float i, float j) { return hypotf(i - c, j - c) - 15.5f; });
        shape(x, y, 32, 32, back, [&](float i, float j) { return hypotf(i - c, j - c) - 14.0f; });
        if (name == "Cross") shape(x, y, 32, 32, 0x8FB4F0, [&](float i, float j) {
            const float u = fabsf(i - c), v = fabsf(j - c); return std::max(fabsf(u - v) * 0.707f - 1.5f, std::max(u, v) - 7.0f); });
        else if (name == "Circle") shape(x, y, 32, 32, 0xF07078, [&](float i, float j) { return fabsf(hypotf(i - c, j - c) - 7.0f) - 1.5f; });
        else if (name == "Square") shape(x, y, 32, 32, 0xE098D0, [&](float i, float j) { return fabsf(std::max(fabsf(i - c), fabsf(j - c)) - 6.5f) - 1.5f; });
        else if (name == "Triangle") shape(x, y, 32, 32, 0x50D0B0, [&](float i, float j) {
            const float u = fabsf(i - c), v = j - c - 1.0f; return fabsf(std::max(v - 5.0f, u * 0.866f - v * 0.5f - 4.5f)) - 1.5f; });
        else text_plain(1, x + 16 - text_width(1, name) / 2, y + 3, name, sign, 255);
        return w;
    }
    const uint32_t back = g_pad == Pad::KEYS ? 0xE4E8F5 : g_pad == Pad::GAMECUBE && b == BUTTON_Z ? 0x5A48B0 : 0x3A3D44, ink = g_pad == Pad::KEYS ? 0x14182A : WHITE;
    auto box = [&](float r, float in) { return [=](float i, float j) {
        const float u = fabsf(i - w / 2.0f) - (w / 2.0f - in - r), v = fabsf(j - 16.0f) - (15.0f - in - r);
        return hypotf(std::max(u, 0.0f), std::max(v, 0.0f)) + std::min(std::max(u, v), 0.0f) - r; }; };
    shape(x, y, w, 32, 0x9AA3BC, box(7, 0.5f));
    shape(x, y, w, 32, back, box(6, 2));
    text_plain(0, x + (w - text_width(0, name)) / 2, y + 5, name, ink, 255);
    return w;
}
void all_buttons(int y) {   // which of the player's buttons is which of the game's
    static const char* const game[] = {"A", "B", "X", "Y", "Z", "L", "R", "Start"};
    int wide = -26;
    for (int b = 0; b < 8; b++) wide += text_width(0, game[b]) + 8 + button_width(b) + 26;
    int x = std::max(LEFT, (LEFT + RIGHT - wide) / 2);
    for (int b = 0; b < 8; b++) {
        text(0, x, y + 5, game[b], GREY); x += text_width(0, game[b]) + 8;
        x += button(x, y, b) + 26;
    }
}

void draw() {
    std::fill(g_px.begin(), g_px.end(), 0);
    rect(0, 0, W, H, 0x0A0E1E, 215);
    for (int x = 0; x < 96; x++) rect(x, 0, 1, H, 0x101E78 + (uint32_t)(x / 6) * 0x000004, 235);   // the blue band at the left
    rect(96, 0, 3, H, 0x5C78FF, 200);
    text(2, LEFT, 24, "Settings", WHITE);
    const auto t = tabs();
    int x = LEFT;
    for (int i = 0; i < (int)t.size(); i++) {
        text(1, x, 92, t[i], i == g_tab ? ORANGE : GREY);
        const int w = text_width(1, t[i]);
        if (i == g_tab) rect(x, 126, w, 3, ORANGE);
        x += w + 40;
    }
    if (g_confirm) {
        wrapped(1, LEFT, 190, RIGHT - LEFT, 36, will_restart() ? "Keep your changes? The game has to start again for them. Anything you have not saved in the game is lost." : "Keep your changes?", WHITE);
        text(1, LEFT + 16 + button(LEFT, 320, BUTTON_A), 320, confirm_label(), ORANGE);
        text(1, LEFT + 16 + button(LEFT, 366, BUTTON_B), 366, "Undo changes", WHITE);
        return;
    }
    const auto rows = rows_of(g_tab);
    const int count = (int)rows.size() + 1;    // the last one is the button that confirms
    const int from = std::clamp(g_sel - SHOWN + 1, 0, std::max(0, count - SHOWN));
    for (int i = from; i < count && i < from + SHOWN; i++) {
        if (i == (int)rows.size()) {
            const bool on = i == g_sel, live = changed();
            const std::string label = confirm_label();
            const int y = TOP + (i - from) * STEP + 4, w = text_width(1, label) + 48, x0 = (LEFT + RIGHT - w) / 2;
            rect(x0, y - 4, w, 38, on ? 0xC85A10 : 0x26346E, live || on ? 235 : 140);
            for (int k = 0; k < 2; k++) { rect(x0, y - 4 + k * 36, w, 2, 0x5C78FF); rect(x0 + k * (w - 2), y - 4, 2, 38, 0x5C78FF); }
            text(1, x0 + 24, y, label, live || on ? WHITE : GREY);
            continue;
        }
        const Row& r = g_rows[rows[i]];
        const int y = TOP + (i - from) * STEP;
        const bool on = i == g_sel;
        if (on) for (int k = 0; k < RIGHT - LEFT + 60; k++) rect(LEFT - 16 + k, y - 5, 1, 40, 0x5C78FF, k < 500 ? 150 : 150 - (k - 500) * 110 / 310);
        text(1, LEFT, y, r.label, on ? ORANGE : WHITE);
        if (r.choices.empty()) continue;
        const std::string& v = r.choices[r.value];
        const int w = text_width(1, v), mid = 720;
        text(1, mid - w / 2, y, v, on ? ORANGE : WHITE);
        if (on && r.choices.size() > 1) { arrow(mid - 160, y + 8, -1, WHITE); arrow(mid + 151, y + 8, 1, WHITE); }
    }
    rect(LEFT - 16, 452, RIGHT - LEFT + 32, 1, 0x5C78FF, 200);
    if (g_sel < (int)rows.size()) wrapped(0, LEFT, 460, RIGHT - LEFT, 25, g_rows[rows[g_sel]].help, 0xE4E8F5);
    else wrapped(0, LEFT, 460, RIGHT - LEFT, 25, will_restart() ? "Keeps your settings with your save files and starts the game again. Save your game first." : "Keeps your settings with your save files, for every time you play.", 0xE4E8F5);
    if (g_sel < (int)rows.size() && g_rows[rows[g_sel]].shows_buttons) all_buttons(406);
    x = RIGHT - text_width(0, "Return");
    text(0, x, 511, "Return", GREY); x -= 10 + button_width(BUTTON_B); button(x, 506, BUTTON_B);
    if (t.size() > 1) {
        x -= 28 + text_width(0, "Next page"); text(0, x, 511, "Next page", GREY);
        for (int b : {BUTTON_R, BUTTON_L}) { x -= 8 + button_width(b); button(x, 506, b); }
    }
}

void change(int by) {
    const auto rows = rows_of(g_tab);
    if (g_sel >= (int)rows.size()) return;
    Row& r = g_rows[rows[g_sel]];
    const int n = (int)r.choices.size();
    if (n < 2) return;
    r.value = (r.value + by + n) % n;
    if (r.apply) r.apply(r.value);
}
void undo() {
    for (size_t i = 0; i < g_rows.size() && i < g_kept.size(); i++) {
        Row& r = g_rows[i];
        if (r.value != g_kept[i]) { r.value = g_kept[i]; if (r.apply) r.apply(r.value); }
    }
}
}  // namespace

void load(const std::string& file) {
    g_path = file;
    FILE* f = fopen(file.c_str(), "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof line, f))
        if (char* eq = strchr(line, '=')) { *eq = 0; g_file[line] = atoi(eq + 1); }
    fclose(f);
}
void add(Row row) {
    const auto it = g_file.find(row.key);
    if (!row.fixed && it != g_file.end() && it->second >= 0 && it->second < (int)row.choices.size()) row.value = it->second;
    g_rows.push_back(row);
    g_before.push_back(row.value);
    if (row.apply) row.apply(row.value);
}
int value(const char* key, int otherwise) {
    for (const Row& r : g_rows) if (r.key == key) return r.value;
    const auto it = g_file.find(key);
    return it == g_file.end() ? otherwise : it->second;
}
void set(const char* key, int v) {
    for (Row& r : g_rows) if (r.key == key && v >= 0 && v < (int)r.choices.size() && r.value != v) { r.value = v; g_dirty = true; save(); if (&r - g_rows.data() < (long)g_kept.size()) g_kept[&r - g_rows.data()] = v; }
}
void on_restart(std::function<void()> fn) { g_restart = std::move(fn); }
void buttons(Pad kind, std::vector<std::string> names) { if (kind != g_pad || names != g_names) { g_pad = kind; g_names = std::move(names); g_dirty = true; } }

static void confirm() {
    save();
    for (size_t i = 0; i < g_rows.size() && i < g_kept.size(); i++) g_kept[i] = g_rows[i].value;
    if (will_restart()) { fprintf(stderr, "[settings] starting again\n"); g_restart(); }
    close();
}

void request_open() { g_asked = true; }
bool is_open() { return g_open; }
void close() { undo(); g_open = false; g_dirty = true; g_confirm = false; g_wait_release = true; }

void input(PadState& p) {
    static uint32_t last;
    static uint64_t repeat_at, combo_since;
    static int moved;
    const uint64_t now = host_ns();
    const bool combo = (p.buttons & (PAD_Z | PAD_START)) == (PAD_Z | PAD_START);
    if (!combo) combo_since = 0; else if (!combo_since) combo_since = now;
    if (!g_open) {
        if (g_wait_release) {                  // the press that closed the page is not the game's
            if (p.buttons) { p.buttons = 0; p.trig_l = p.trig_r = 0; } else g_wait_release = false;
        }
        if ((g_asked.exchange(false) || (combo_since && now - combo_since > 500000000ull)) && !g_rows.empty()) {
            g_open = true; g_confirm = false; g_tab = g_sel = 0; g_dirty = true;
            g_kept.clear();
            for (const Row& r : g_rows) g_kept.push_back(r.value);
            last = ~0u; moved = 0; combo_since = 0;
        } else return;
    }
    uint32_t b = p.buttons;
    if (p.stick_y > 0x80 + 50) b |= PAD_UP;
    if (p.stick_y < 0x80 - 50) b |= PAD_DOWN;
    if (p.stick_x < 0x80 - 50) b |= PAD_LEFT;
    if (p.stick_x > 0x80 + 50) b |= PAD_RIGHT;
    const bool connected = p.connected;
    p = PadState{};
    p.connected = connected;
    uint32_t hit = b & ~last;
    last = b;
    const uint32_t arrows = b & (PAD_UP | PAD_DOWN | PAD_LEFT | PAD_RIGHT);
    if (!arrows) moved = 0;
    else if (hit & arrows) { moved = 1; repeat_at = now + 400000000ull; }
    else if (moved && now >= repeat_at) { hit |= arrows; repeat_at = now + 110000000ull; }
    if (!hit) return;
    g_dirty = true;
    if (g_confirm) {
        if (hit & (PAD_A | PAD_START)) confirm();
        else if (hit & (PAD_B | PAD_X)) close();
        return;
    }
    if (hit & (PAD_B | PAD_X | PAD_START)) { if (changed()) g_confirm = true; else close(); return; }
    const int nt = (int)tabs().size(), n = (int)rows_of(g_tab).size() + 1;
    if (hit & (PAD_L | PAD_R)) { g_tab = (g_tab + (hit & PAD_R ? 1 : nt - 1)) % nt; g_sel = 0; return; }
    if (hit & PAD_UP) g_sel = (g_sel + n - 1) % n;
    if (hit & PAD_DOWN) g_sel = (g_sel + 1) % n;
    if (g_sel == n - 1) { if (hit & PAD_A) { if (changed() || will_restart()) confirm(); else close(); } return; }
    if (hit & PAD_LEFT) change(-1);
    if (hit & (PAD_RIGHT | PAD_A)) change(1);
}

const uint32_t* image(bool* changed) {
    if (g_px.empty()) { g_px.resize((size_t)W * H); g_dirty = true; }
    *changed = g_dirty;
    if (g_dirty) { draw(); g_dirty = false; }
    return g_px.data();
}
}  // namespace settings
