// A row in the game's own Options menu that opens the settings page (settings.h).
//
// The menus of these games are scripts (.seq): 32-bit words, an operation in the high half of a word, its operands after
// it, addresses counted from the script's start. The game keeps the script it is running at MENU_SCRIPT and its variables
// behind MENU_VARIABLES, both named by game.h. Once a script with the expected Options menu is in memory, the few words that
// have to differ are changed there and the new code is laid into a piece of memory that boot.cpp keeps from the game.
// Nothing on the disc changes, and a script that does not look as expected is left alone.
#if __has_include("game.h")
#include "game.h"
#endif
#include "runtime.h"
#include "settings.h"
#include "gx/render.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#ifdef MENU_FILES
// The Wii games' menus: the same scripts with other operations and letters of a word each. One script has all pages.
#include "platform.h"
extern uint32_t g_own_memory;            // boot.cpp: OWN_MEMORY bytes the game does not know of
namespace {
constexpr uint32_t REG = 0x7FFFFF00, CHOSEN = 0x5E77, FILE_SIZE = 0x84, FILE_AT = 0x40;
bool in_ram(uint32_t a) { return !(a & 3) && ((a >= 0x80003000 && a < 0x817F0000) || (a >= 0x90000000 && a < 0x93FF0000)); }
uint32_t is(uint32_t at, const char* t) { uint32_t k = 0; while (t[k] && mem_r8(at + k) == (uint8_t)t[k]) k++; return t[k] ? 0 : k; }
uint32_t file(const char* name, const char* end) {   // where an open file of the game's lies, 0: not open. A language may stand in its name: _fre
    for (uint32_t i = 0, a = MENU_FILES; i < 32; i++, a += FILE_SIZE) {
        const uint32_t k = is(a, name);
        if (!k) continue;
        for (uint32_t skip : {0, 1, 2, 4}) if (const uint32_t e = is(a + k + skip, end); e && !mem_r8(a + k + skip + e)) { const uint32_t at = mem_r32(a + FILE_AT); return in_ram(at) ? at : 0; }
    }
    return 0;
}

#if defined MENU_BUTTONS || defined MENU_TABLE || defined MENU_BUTTON
constexpr uint32_t EMPTY = 0x01320000;   // a jump, the first word of every place that is changed
#ifndef MENU_BUTTON
#ifdef MENU_TABLE
typedef char Letter;                     // the label is a record like the help
#else
typedef char16_t Letter;
#endif
struct Words { char language; const Letter* label; const char* help; };   // the language as the script's file is numbered
constexpr Words WORDS[] = {MENU_WORDS};
const Words& words() {
    for (const Words& w : WORDS) { const char name[] = {w.language, '.', 's', 'e', 'q', 0}; if (file(MENU_FILE, name)) return w; }
    return WORDS[0];
}
#endif
uint32_t g_label, g_code;                // where in our memory

#ifdef MENU_BUTTON
// Gekitou Ninja Taisen! Special: six buttons, and no room for a seventh. The second is for the rumble of the Wii Remote, which
// nobody has here: it becomes ours. It gets the sound button's layout, which has one line of text, with our words.
constexpr uint32_t LETTERS = 0x40, MOST = 0x580;   // behind g_label: a word that says A was pressed, the words, the layout
uint32_t g_words_for = 2;                // the language the layout was made for: 0 or 1, 2: none yet
bool chosen() { return mem_r32(g_label) == CHOSEN && (mem_w32(g_label, 0), true); }
void label() {
    const uint32_t arc = file(MENU_LAYOUTS, ".arc");
    if (!arc || mem_r32(arc) != 0x55AA382D) { g_words_for = 2; return; }
    const uint32_t root = arc + mem_r32(arc + 4), n = mem_r32(root + 8), names = root + 12 * n, to = g_label + LETTERS + 0x40;
    uint32_t ours = 0, like = 0;
    if (n > 2000) return;
    for (uint32_t i = 1; i < n; i++) {
        const uint32_t e = root + 12 * i, name = names + (mem_r32(e) & 0xFFFFFF);
        if (is(name, "btn_02.brlyt")) ours = e;
        if (is(name, "btn_04.brlyt")) like = e;
    }
    if (!ours || !like || (mem_r32(ours + 4) == to - arc && g_words_for == g_translated)) return;
    const uint32_t from = arc + mem_r32(like + 4), size = mem_r32(like + 8);
    if (mem_r32(from) != 0x524C5954 || size > MOST) return;
    for (uint32_t i = 0; i < size; i += 4) mem_w32(to + i, mem_r32(from + i));
    bool english = g_translated;         // (or a disc that somebody patched to English: no Japanese on the sound button)
    for (uint32_t p = from + 16; p < from + size && mem_r32(p + 4) >= 8; p += mem_r32(p + 4))
        if (mem_r32(p) == 0x74787431 && is(p + 12, "TextBox")) english = english || mem_r16(p + mem_r32(p + 0x58)) < 0x3000;
    uint32_t k = 0;
    for (const char16_t* t = english ? u"Language & Display" : u"\u8a00\u8a9e\u3068\u753b\u9762"; ; t++) { mem_w16(g_label + LETTERS + 2 * k++, *t); if (!*t) break; }
    for (uint32_t p = to + 16; p < to + size && mem_r32(p + 4) >= 8; p += mem_r32(p + 4)) {
        if (mem_r32(p) != 0x74787431 || !is(p + 12, "TextBox")) continue;
        mem_w16(p + 0x4C, 2 * k); mem_w16(p + 0x4E, 2 * k);   // room, length
        mem_w32(p + 0x58, g_label + LETTERS - p);
        if (english) mem_w32(p + 0x64, 0x41B80000);      // 23 wide, for it to fit
        mem_w32(ours + 4, to - arc); mem_w32(ours + 8, size);
        g_words_for = g_translated;
        return;
    }
}
uint32_t patch(uint32_t s, uint32_t) {   // where it changed the script first, 0: not the one it knows
    auto w = [&](uint32_t at) { return mem_r32(s + at); };
    // A was pressed: the script looks which button it is, one after the other.
    constexpr uint32_t press = 0x4E8;
    if (w(press - 32) != 0x01320000 || w(press) != 0x04026C00 || w(press + 4) != 0x38 || w(press + 8) != 0x3F000000 || w(press + 12) || w(press + 16) != 0x01340000) return 0;
    constexpr uint32_t build = 0xAA4;    // the pictures are there, and the buttons start to build themselves: a frame passes first, for label()
    if (w(build) != 0x04016C00 || w(build + 4) != 0x20 || w(build + 16) != 0x01020002) return 0;
    const uint32_t loop = w(press - 4), code = g_code - s;
    uint32_t to = g_code;
    for (uint32_t v : {0x04026C00u, 0x38u, 0x3F000000u, 1u, 0x01340000u, code + 4 * 14, 0x0803023Fu, g_label - s, 0x04014200u, 0u, 0x3F000000u, CHOSEN, EMPTY, loop,
                       0x04026C00u, 0x38u, 0x3F000000u, 0u, EMPTY, press + 16}) { mem_w32(to, v); to += 4; }
    mem_w32(s + press, EMPTY); mem_w32(s + press + 4, code);
    const uint32_t pause = to - s;
    for (uint32_t v : {0x01000001u, 0x04016C00u, 0x20u, 0x3F000000u, 0u, EMPTY, build + 16}) { mem_w32(to, v); to += 4; }
    mem_w32(s + build, EMPTY); mem_w32(s + build + 4, pause);
    return press;
}
#else
// One of the game's text records at `to`, made from another: a head, then letters in numbers of the game's own, the low byte first,
// then a second text. Returns where it ends.
uint32_t text(uint32_t to, uint32_t from, const char* t) {
    const uint32_t start = to;
    uint32_t n = 0, lines = 0;
    for (uint32_t i = 0; i < 0x38; i += 4, to += 4) mem_w32(to, mem_r32(from + i));
    auto letter = [&](uint32_t v) { mem_w8(to++, (uint8_t)v); mem_w8(to++, (uint8_t)(v >> 8)); n += 2; };
    for (; *t; t++) {
        letter(*t == ' ' ? 0x19 : *t == ',' ? 0x90 : *t == '.' ? 0x8F : *t == '&' ? 0xA6 : *t == '\n' ? 0xBE00 : *t >= 'a' ? 0x24 + *t - 'a' : 0x3E + *t - 'A');
        lines += *t == '\n';
    }
    const uint32_t tail = mem_r32(from + 0x34), size = mem_r32(from + 0x30);   // (little endian: where the second text lies, the tag of the page)
    const uint32_t tail_at = (tail >> 24) | (tail >> 8 & 0xFF00), tail_size = (size >> 24) | (size >> 8 & 0xFF00);
    for (uint32_t i = 0; i < tail_size; i++) mem_w8(to++, mem_r8(from + tail_at + i));
    auto low = [](uint32_t v) { return (v & 0xFF) << 24 | (v & 0xFF00) << 8; };
    mem_w32(start + 0x24, (mem_r32(from + 0x24) & 0xFFFF0000) | low(0x38 + n + tail_size) >> 16);
    mem_w32(start + 0x28, low(n) | low(lines) >> 16);
    if (tail) mem_w32(start + 0x34, low(0x38 + n));
    return (to + 7) & ~3u;
}

#ifdef MENU_TABLE
// Clash of Ninja Revolution III: every page is a table of rows (label, help, -1, what A does, number), with up to seven of them on
// the screen. The script counts them into a list one by one, so the page gets one more of each.
constexpr uint32_t SIGNAL = 0x5E, OUR_KIND = 0x40;
void label() {}
uint32_t patch(uint32_t s, uint32_t size) {   // where it changed the script first, 0: not the one it knows
    auto w = [&](uint32_t at) { return mem_r32(s + at); };
    uint32_t rows = 0, press = 0, uses[2] = {}, n = 0;
    for (uint32_t a = 0; a < size - 0x70 && !rows; a += 4) {
        if (w(a + 8) != ~0u || w(a + 12) != 4 || w(a + 16) || w(a) >= size || !is(s + w(a), "MENU_OPT_GAME")) continue;
        rows = a;
        for (uint32_t r = 0; r < 5; r++) if (w(a + 20 * r + 8) != ~0u || w(a + 20 * r + 12) != (r == 1 ? 8 : 4) || w(a + 20 * r + 16) != r) rows = 0;
    }
    if (!rows) return 0;
    for (uint32_t a = 0; a < rows; a += 4) {
        const uint32_t v = w(a);         // the row's number goes into the list, then the table is named
        if (v == 0x08036C00 && w(a + 8) == 0x3F000000 && w(a + 12) == rows && w(a - 28) == 0x480D0000 && w(a - 12) == 0x48010000) { if (n == 2) return 0; uses[n++] = a; }
        else if (!press && v == 0x47070000 && w(a + 4) == w(a + 20) && w(a + 8) == 1 && w(a + 12) == REG && w(a + 24) == 2 && w(a - 20) == 0x4901000D) press = a;
    }
    if (n != 2 || !press) return 0;
    uint32_t loop = press;               // back to waiting for a key: the jump right before A's code
    while (loop > press - 0x100 && !(w(loop) == EMPTY && w(loop + 8) == 0x111E3F00 && w(loop + 12) == 0x717)) loop -= 4;
    if (w(loop) != EMPTY) return 0;
    loop = w(loop + 4);

    uint32_t to = g_code;
    auto put = [&](std::initializer_list<uint32_t> v) { for (uint32_t x : v) { mem_w32(to, x); to += 4; } };
    auto hook = [&](uint32_t at) { mem_w32(s + at, EMPTY); mem_w32(s + at + 4, to - s); };
    const uint32_t name = to - s; to = text(to, s + w(rows + 80), words().label);
    const uint32_t help = to - s; to = text(to, s + w(rows + 84), words().help);
    const uint32_t table = to - s;
    for (uint32_t i = 0; i < 100; i += 4) put({w(rows + i)});
    put({name, help, ~0u, OUR_KIND, 5, 0, 0, 0, 0, 0});
    for (uint32_t a : uses) {
        const uint32_t list = w(a - 24), place = w(a + 4);
        hook(a);
        put({0x480D0000, list, REG, 5, 0x48010000, REG, 1, 0x08036C00, place, 0x3F000000, table, EMPTY, a + 16});
    }
    const uint32_t first = w(press + 4);
    hook(press);
    const uint32_t other = to - s + 4 * 9;
    put({0x47020000, other, OUR_KIND, REG, 0x48000000, REG | SIGNAL, CHOSEN, EMPTY, loop});
    put({0x47070000, first, 1, REG, EMPTY, press + 16});
    if (to > g_own_memory + OWN_MEMORY) fatal("the menu's new code is too long");
    return press;
}
#else
// Clash of Ninja Revolution 2: up to seven buttons, each a layout of its own with a line of text for every page. The options have
// five; the sixth button's first line is never used by the game ("no data"), and gets our words.
constexpr uint32_t SIGNAL = 0x3B;
// The words: the button's layout is changed before the game builds the button from it.
void label() {
    const uint32_t arc = file(MENU_LAYOUTS, ".arc");
    if (!arc || mem_r32(arc) != 0x55AA382D) return;
    const uint32_t root = arc + mem_r32(arc + 4), n = mem_r32(root + 8), names = root + 12 * n;
    if (n > 2000) return;
    for (uint32_t i = 1; i < n; i++) {
        const uint32_t e = root + 12 * i;
        if (!is(names + (mem_r32(e) & 0xFFFFFF), "menubtn_06.brlyt")) continue;
        const uint32_t at = arc + mem_r32(e + 4), end = at + mem_r32(e + 8);
        if (mem_r32(at) != 0x524C5954) return;
        for (uint32_t p = at + 16; p < end && mem_r32(p + 4) >= 8; p += mem_r32(p + 4)) {
            if (mem_r32(p) != 0x74787431 || !is(p + 12, "main_06") || mem_r32(p + 0x58) == g_label - p) continue;
            uint32_t k = 0;
            for (const char16_t* t = words().label; ; t++) { mem_w16(g_label + 2 * k++, *t); if (!*t) break; }
            mem_w16(p + 0x4C, 2 * k); mem_w16(p + 0x4E, 2 * k);   // room, length
            mem_w32(p + 0x58, g_label - p);
            mem_w32(p + 0x44, 0x43480000);                        // 200 wide
        }
        return;
    }
}

uint32_t patch(uint32_t s, uint32_t size) {   // where it changed the script first, 0: not the one it knows
    auto w = [&](uint32_t at) { return mem_r32(s + at); };
    // The page appears: its fifth button gets its line. The numbers of buttons follow, and the two that turn the cursor round.
    uint32_t show = 0, count[2] = {}, moving[2] = {}, build = 0, help = 0, help_at = 0;
    for (uint32_t a = 0; a < size - 0x50; a += 4) {
        const uint32_t v = w(a);
        if (v == 0x50190000 && w(a + 4) == 9 && w(a + 12) == 0x73657474 && is(s + a + 12, "setting_05") && w(a + 40) == 0x04016C00 && w(a + 48) == 0x3F000000 && w(a + 52) == 5) show = a + 40;
        else if (v == 0x50090000 && w(a + 4) == 0xA && is(s + a + 8, "menubtn_06.brlyt")) build = a;
        else if (v == 0x5458545F && !help && is(s + a, "TXT_OPT_DEF") && !mem_r8(s + a + 11)) help = a;
        else if (v == 0x5506003F && help && w(a + 8) == help) help_at = a;
    }
    if (!show || !help_at || !build) return 0;
    uint32_t c = 0, m = 0, press = 0;
    for (uint32_t a = show - 0x14F0; a < show; a += 4) {   // (the keys' code comes before)
        if (w(a) == 0x0401103F && w(a + 4) == 5 && c < 2) count[c++] = a + 4;
        else if (w(a) == 0x50210000 && w(a + 4) == 9 && w(a + 16) == 0x01330000 && m < 2) moving[m++] = a;
        else if (c == 2 && !press && w(a) == EMPTY && w(a + 8) == 0x49010005 && w(a + 12) == (REG | 6) && w(a + 16) == 0x013C0000) press = a;   // (the way out, then A)
    }
    uint32_t next = help_at;             // the help for the fifth ends with a jump out; another way out follows it, for any other row
    while (next < help_at + 0x60 && w(next) != EMPTY) next += 4;
    if (!press || m < 2 || w(next) != EMPTY || w(next + 8) != EMPTY) return 0;
    const uint32_t out = w(next + 4), text = next + 8;
    uint32_t line = help_at;             // where the help for the fifth starts
    while (line > help_at - 0x60 && w(line) != 0x01340000) line -= 4;
    if (w(line) != 0x01340000 || w(line + 4) != text) return 0;
    line += 8;

    uint32_t to = g_code;
    auto put = [&](std::initializer_list<uint32_t> v) { for (uint32_t x : v) { mem_w32(to, x); to += 4; } };
    auto hook = [&](uint32_t at) { mem_w32(s + at, EMPTY); mem_w32(s + at + 4, to - s); };
    const uint32_t record = to - s; to = ::text(to, s + help, words().help);

    hook(show);
    put({0x04016C00, 0x64, 0x3F000000, 6, 0x50190000, 0xA, 1, 0x6D61696E, 0x5F303600, 0x4A1C003F, 1, 0xA, 0xA, EMPTY, show + 16});
    for (uint32_t a : moving) {          // (no key counts while a button moves)
        hook(a);
        put({0x50210000, 9, w(a + 8), w(a + 12), 0x01330000, w(a + 20), 0x50210000, 0xA, w(a + 8), w(a + 12), 0x01330000, w(a + 20), EMPTY, a + 24});
    }
    hook(build);                         // the game builds the buttons: a frame passes first, for label()
    put({0x01000001, 0x50090000, 0xA}); for (uint32_t i = 8; i < 28; i += 4) put({w(build + i)});
    put({EMPTY, build + 28});
    hook(press + 8);
    const uint32_t other = to - s + 4 * 9;
    put({0x0402053F, 5, 0x01340000, other, 0x48000000, REG | SIGNAL, CHOSEN, EMPTY, w(press + 4)});
    put({0x49010005, REG | 6, EMPTY, press + 16});
    hook(text);
    put({0x0402043F, 5, 0x01340000, out});
    for (uint32_t a = line; a < next; a += 4) put({a == help_at + 8 ? record : w(a)});
    put({EMPTY, out});
    for (uint32_t a : count) mem_w32(s + a, 6);
    if (to > g_own_memory + OWN_MEMORY) fatal("the menu's new code is too long");
    return show;
}
#endif
bool chosen() { return mem_r32(MENU_VARIABLES + 4 * SIGNAL) == CHOSEN && (mem_w32(MENU_VARIABLES + 4 * SIGNAL, 0), true); }
#endif
void frame() {                           // with every retrace: the game builds its buttons before it draws a frame
    static uint32_t ours, wait, tries;   // the first changed place, and when to look again
    g_label = g_own_memory;
#ifdef MENU_BUTTON
    g_code = g_own_memory + 0x600;
#else
    g_code = g_own_memory + 0x80;
#endif
    label();
    const uint32_t s = file(MENU_FILE, ".seq");
    if (!s) { ours = wait = tries = 0; return; }
    if (!ours || mem_r32(s + ours) != EMPTY) {
        if (wait && --wait) return;      // (a megabyte to search)
        ours = patch(s, 0x120000); wait = ++tries < 60 ? 2 : 30;   // (it may be loading still)
        if (!ours) return;
        fprintf(stderr, "[menu] the settings are in the Options menu\n"); fflush(stderr);
    }
    if (chosen()) settings::request_open();
}
#else
// Clash of Ninja Revolution: a wheel, and one picture archive. The menu is a table: each page's rows, their number and its title.
#include MENU_LABELS
constexpr uint32_t SIGNAL = 0x34, OUR_ROW = 99;
constexpr uint32_t PICTURES = 0x800;     // where in our memory they start, behind the script's new code
struct Help { uint32_t rows; const char16_t* text; };   // each language's script has its rows elsewhere
constexpr Help HELP[] = {MENU_HELPS};

// The script gets a row more on the settings' page, and A on it a way of its own.
bool patch(uint32_t s) {
    auto w = [&](uint32_t at) { return mem_r32(s + at); };
    const Help* h = nullptr;
    uint32_t page = 0, press = 0;
    for (const Help& x : HELP) {
        bool ok = true;
        for (uint32_t r = 0; r < 5; r++) ok = ok && w(x.rows + 20 * r + 4) == 15 && w(x.rows + 20 * r + 8) == ~0u && w(x.rows + 20 * r + 12) == (r ? r + 1 : 0);
        if (ok) h = &x;
    }
    if (!h) return false;
    for (uint32_t a = h->rows - 0x400; a < h->rows; a += 4) if (w(a) == h->rows && w(a + 4) == 5) page = a;
    for (uint32_t a = h->rows; a < h->rows + 0x6000; a += 4) if (w(a) == 0x48000000 && w(a + 4) == REG && w(a + 8) == 3 && w(a + 12) == 0x0803133F) { press = a; break; }
    if (!page || !press) return false;
    uint32_t end = press + 12;           // behind the reading of the row's number into the variable 0B; then the way out
    while (end < press + 0x50 && w(end) != (REG | 0x0B)) end += 4;
    uint32_t out = end += 4;
    while (out < press + 0x70 && w(out) != 0x01320000) out += 4;
    if (w(out) != 0x01320000) return false;
    out = w(out + 4);
    uint32_t back = 0;                   // the wheel leaves with every A; these four calls bring it back from a page
    for (uint32_t a = press; a < press + 0x1000 && !back; a += 4)
        if (w(a) == 0x013C0000 && w(a + 8) == 0x013C0000 && w(a + 16) == 0x013C0000 && w(a + 24) == 0x013C0000 && w(a + 32) == 0x01000001) back = a;
    if (!back) return false;

    uint32_t to = g_own_memory;
    auto put = [&](uint32_t v) { mem_w32(to, v); to += 4; };
    const uint32_t help = to - s;
    for (const char16_t* t = h->text; *t; t++) put(*t == u' ' ? 0xFFFC : *t == u'\n' ? 0xFFFE : *t);
    put(0xFFFF);
    const uint32_t rows = to - s;
    for (uint32_t i = 0; i < 25; i++) put(w(h->rows + 4 * i));
    put(MENU_FIRST_PICTURE); put(15); put(~0u); put(OUR_ROW); put(help);
    const uint32_t code = to - s;
    for (uint32_t a = press + 12; a < end; a += 4) put(w(a));
    const uint32_t ours = to - s + 16 + 20;
    for (uint32_t v : {0x47010000u, ours, REG | 0x0B, OUR_ROW, 0x48000000u, REG, 3u, 0x01320000u, press + 12}) put(v);
    for (uint32_t v : {0x48000000u, REG | SIGNAL, CHOSEN, 0x48000000u, REG | 0x2C, OUR_ROW}) put(v);
    for (uint32_t i = 0; i < 32; i += 4) put(w(back + i));
    for (uint32_t v : {0x48000000u, REG, 2u, 0x01320000u, out}) put(v);
    if (to > g_own_memory + PICTURES) fatal("the menu's new code is too long");
    mem_w32(s + press, 0x01320000); mem_w32(s + press + 4, code);
    mem_w32(s + page, rows); mem_w32(s + page + 4, 6);
    return true;
}

// The game keeps a piece of its own for each picture of an archive (0xD0 bytes: how to load it, where its dots and colours lie),
// and finds them by the archive's number: its place and how many. The menu's gets a longer copy of these in our memory.
uint32_t g_to;
template <class T, size_t N> uint32_t place(const T (&p)[N]) {
    const uint32_t to = g_to = (g_to + 31) & ~31u;
    for (uint32_t i = 0; i < N; i++) if constexpr (sizeof(T) == 1) mem_w8(to + i, p[i]); else mem_w16(to + 2 * i, p[i]);
    g_to += (uint32_t)sizeof p;
    return to;
}
bool pictures() {                        // true: they are there
    constexpr uint32_t PIECE = 0xD0;
    uint32_t group = 0;
    for (uint32_t i = 0; i < 16 && !group; i++) if (mem_r32(MENU_GROUPS + 8 * i) == MENU_GROUP << 16) group = mem_r32(MENU_GROUPS + 8 * i + 4);
    if (!in_ram(group)) return false;
    const uint32_t from = mem_r32(group + 8), n = mem_r32(group + 12);
    if (from == g_own_memory + PICTURES) return true;
    if (n != MENU_PICTURE_COUNT || !in_ram(from)) return false;
    const uint32_t like = from + MENU_LIKE * PIECE;
    for (uint32_t k = 0; k < 2; k++) if (!mem_r32(like + k * PIECE + 48) || mem_r32(like + k * PIECE + 52) != 0x00E8002E || mem_r32(like + k * PIECE + 24) != 9 - k) return false;
    const uint32_t to = g_own_memory + PICTURES;
    for (uint32_t i = 0; i < n * PIECE; i += 4) mem_w32(to + i, mem_r32(from + i));
    g_to = to + (n + 2) * PIECE;
    const uint32_t a[2][2] = {{place(LABEL_EN_CHOSEN), place(LABEL_EN_CHOSEN_COLOURS)}, {place(LABEL_EN_PLAIN), place(LABEL_EN_PLAIN_COLOURS)}};
    if (g_to > g_own_memory + OWN_MEMORY) fatal("the menu's new pictures are too large");
    for (uint32_t k = 0; k < 2; k++) {   // the first row's, with other places
        const uint32_t p = to + (n + k) * PIECE;
        for (uint32_t i = 0; i < PIECE; i += 4) mem_w32(p + i, mem_r32(like + k * PIECE + i));
        auto low = [&](uint32_t at, uint32_t v) { mem_w32(at, (mem_r32(at) & 0xFF000000) | (v & 0x1FFFFFFF) >> 5); };
        low(p + 16, a[k][0]); low(p + 40, a[k][1]); mem_w32(p + 48, a[k][0]);
    }
    mem_w32(group + 8, to); mem_w32(group + 12, n + 2);
    return true;
}
void frame(uint32_t) {
    static bool there;
    const uint32_t s = file(MENU_FILE, ".seq");
    if (!s || !pictures()) { there = false; return; }
    if (patch(s)) { there = true; fprintf(stderr, "[menu] the settings are in the Options menu\n"); fflush(stderr); }
    if (there && mem_r32(MENU_VARIABLES + 4 * SIGNAL) == CHOSEN) { mem_w32(MENU_VARIABLES + 4 * SIGNAL, 0); settings::request_open(); }
}
#endif
#if defined MENU_BUTTONS || defined MENU_TABLE || defined MENU_BUTTON
}
extern void (*g_retrace_hook)();         // hw/vi.cpp
namespace {
[[maybe_unused]] const bool g_hooked = (g_retrace_hook = frame, true);
#else
[[maybe_unused]] const bool g_hooked = (gx::set_guest_frame_hook(frame), true);
#endif
}  // namespace
#elif defined MENU_SCRIPT
#ifdef MENU_VARIABLES
#define MENU_STATE mem_r32(MENU_VARIABLES)
#else                                    // it lies right before the script
#define MENU_STATE (s - 0x44)
#endif
extern uint32_t g_own_memory;            // boot.cpp: OWN_MEMORY bytes the game does not know of
namespace {
constexpr uint32_t REG = 0x7FFFFF00;     // variable n of the script
constexpr uint32_t ORANGE = 0xFF8020FF, WHITE = 0xFFFFFFFF;
#ifndef MENU_SIGNAL
#define MENU_SIGNAL 0x70
#endif
constexpr uint32_t SIGNAL = MENU_SIGNAL; // a variable no menu uses: 1 when the row was chosen
constexpr uint32_t OBJECT = 0xE8;        // the row's words on the screen

struct Code {                            // new script code at a guest address, addressed from the script's start
    uint32_t base, at;
    std::vector<uint32_t> w;
    uint32_t here() const { return at + (uint32_t)w.size() * 4 - base; }
    Code& op(std::initializer_list<uint32_t> v) { w.insert(w.end(), v); return *this; }
    Code& go(uint32_t to) { return op({0x01320000, to}); }
    Code& call(uint32_t to) { return op({0x013C0000, to}); }
    Code& set(uint32_t v, uint32_t reg) { return op({0x3C000000, v, REG | reg}); }
    uint32_t text(const char* s) {       // its place from the script's start
        const uint32_t from = here();
        const size_t n = strlen(s) + 1;
        for (size_t i = 0; i < (n + 3) / 4 * 4; i += 4) {
            uint32_t v = 0;
            for (size_t k = 0; k < 4; k++) v = v << 8 | (i + k < n ? (uint8_t)s[i + k] : 0);
            w.push_back(v);
        }
        return from;
    }
};

#ifdef MENU_PICTURES
// The words of these menus are pictures, in lists: how many, the kind of dots and of palette, width, height, a flag, then where
// each picture lies and where each palette does. The game has turned the places in the file into addresses by now.
#include MENU_LABELS
uint32_t g_to;                           // where the next new picture goes, behind the script's new code
bool in_file(uint32_t a) { return a >= 0x80003000 && a < 0x81700000 && !(a & 3); }
uint32_t list(uint32_t entry, uint32_t n, uint32_t w, uint32_t h) {   // 0: not the list it should be, or longer already
    const uint32_t at = mem_r32(mem_r32(MENU_PICTURES) + 4 + 4 * entry);
    return in_file(at) && mem_r32(at) == n && mem_r32(at + 12) == w && mem_r32(at + 16) == h ? at : 0;
}
uint32_t place(const unsigned char* p, uint32_t n) { const uint32_t to = g_to; for (uint32_t i = 0; i < n; i++) mem_w8(to + i, p[i]); g_to = (to + n + 31) & ~31u; return to; }
uint32_t place(const unsigned short* c, uint32_t n) { const uint32_t to = g_to; for (uint32_t i = 0; i < n; i++) mem_w16(to + 2 * i, c[i]); g_to = (to + 2 * n + 31) & ~31u; return to; }
void longer(uint32_t entry, uint32_t at, uint32_t dots, uint32_t colours) {   // the list with one more picture
    const uint32_t n = mem_r32(at), head = g_to;
    mem_w32(head, n + 1);
    for (uint32_t i = 1; i < 6; i++) mem_w32(head + 4 * i, mem_r32(at + 4 * i));
    for (uint32_t i = 0; i < n; i++) { mem_w32(head + 24 + 4 * i, mem_r32(at + 24 + 4 * i)); mem_w32(head + 28 + 4 * (n + i), mem_r32(at + 24 + 4 * (n + i))); }
    mem_w32(head + 24 + 4 * n, dots); mem_w32(head + 28 + 8 * n, colours);
    g_to = (head + 32 + 8 * n + 31) & ~31u;
    if (g_to > g_own_memory + OWN_MEMORY) fatal("the menu's new pictures are too large");
    mem_w32(mem_r32(MENU_PICTURES) + 4 + 4 * entry, head);
}
#define PLACE(x) place(x, sizeof(x) / sizeof(*x))
#endif

#if defined MENU_WHEEL
// Gekitou Ninja Taisen! 3: the rows turn on a wheel, which has its places for up to nine of them, and each is a scroll with a
// picture of its words, from two lists: plain and chosen. The new row is the last, the one above the first.
constexpr uint32_t MARK = 0x430;         // a word of the script that patch() changes, to see whether it is still changed
void labels() {
    const uint32_t file = mem_r32(MENU_PICTURES);
    if (!in_file(file) || mem_r32(file) != 15) return;
    const uint32_t plain = list(11, 5, 232, 46), chosen = list(12, 5, 232, 46);
    if (!plain || !chosen) return;
    g_to = g_own_memory + 0x800;
    const uint32_t a = g_translated ? PLACE(LABEL_EN_PLAIN) : PLACE(LABEL_JA_PLAIN), ac = g_translated ? PLACE(LABEL_EN_PLAIN_COLOURS) : PLACE(LABEL_JA_PLAIN_COLOURS);
    const uint32_t b = g_translated ? PLACE(LABEL_EN_CHOSEN) : PLACE(LABEL_JA_CHOSEN), bc = g_translated ? PLACE(LABEL_EN_CHOSEN_COLOURS) : PLACE(LABEL_JA_CHOSEN_COLOURS);
    longer(11, plain, a, ac); longer(12, chosen, b, bc);
}
bool patch(uint32_t s) {
    auto is = [&](uint32_t at, uint32_t v) { return mem_r32(s + at) == v; };
    if (!is(0x28, 0x3C000000) || !is(0x2C, 5) || !is(0x40C, 0x3E010013) || !is(0x418, 6) || !is(MARK, 0x434) || !is(0x5704, 0)) return false;
    Code c{s, g_own_memory, {}};
    const uint32_t help = c.text(MENU_HELP), chosen = c.here();
    c.set(1, SIGNAL).op({0x01000001}).go(0x16C);   // (a frame passes first)
    for (uint32_t i = 0; i < c.w.size(); i++) mem_w32(g_own_memory + i * 4, c.w[i]);
    mem_w32(s + 0x2C, 6);                // rows
    mem_w32(s + 0x5704, help);           // the sixth help text
    mem_w32(s + 0x430, chosen);          // where A on the sixth goes
    return true;
}
#elif defined MENU_CARDS
// Gekitou Ninja Taisen! 4 and Super Clash of Ninja 4: the options are cards in a fan. How many there are is a number, and the
// tables have room for a sixth: card 31, words 26.
constexpr uint32_t MARK = 0x1C19C;
#undef MENU_STATE
#define MENU_STATE (s - 0x40)
void labels() {
    const uint32_t file = mem_r32(MENU_PICTURES);
    if (!in_file(file) || mem_r32(file) != 5) return;
    const uint32_t cards = list(1, 31, 160, 196), words = list(3, 26, 170, 60);
    if (!cards || !words) return;
    g_to = g_own_memory + 0x800;
    // The frame of the game's own first card with another picture in it. The two share 256 colours: ours come last, and what the
    // frame has beyond the rest takes the nearest of those it uses most.
    constexpr uint32_t N = sizeof ART_COLOURS / 2, KEEP = 256 - N, X = 11, Y = 10, AW = 138, AH = 111, SIZE = 160 * 196;
    const uint32_t from = mem_r32(cards + 24 + 4 * 26), colours = mem_r32(cards + 24 + 4 * (31 + 26)), dots = g_to;
    auto at = [](uint32_t x, uint32_t y) { return y / 4 * 640 + x / 8 * 32 + (y & 3) * 8 + (x & 7); };
    auto ours = [](uint32_t x, uint32_t y) { return x >= X && x < X + AW && y >= Y && y < Y + AH; };
    std::vector<uint32_t> used(256), order(256), now(256);
    for (uint32_t y = 0; y < 196; y++) for (uint32_t x = 0; x < 160; x++) if (!ours(x, y)) used[mem_r8(from + at(x, y))]++;
    for (uint32_t i = 0; i < 256; i++) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return used[a] > used[b]; });
    auto part = [&](uint32_t i, int k) {   // of a colour, k: opacity, red, green, blue
        const uint32_t v = mem_r16(colours + 2 * i);
        if (v & 0x8000) return k ? (int)(v >> (15 - 5 * k) & 31) * 8 : 255;
        return k ? (int)(v >> (12 - 4 * k) & 15) * 17 : (int)(v >> 12 & 7) * 36;
    };
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t best = 0, how = ~0u;
        for (uint32_t j = 0; j < KEEP; j++) {
            uint32_t d = 0;
            for (int k = 0; k < 4; k++) { const int e = part(order[i], k) - part(order[j], k); d += (uint32_t)(e * e) * (k ? 1 : 4); }
            if (d < how) { how = d; best = j; }
        }
        now[order[i]] = i < KEEP ? i : best;
    }
    for (uint32_t y = 0; y < 196; y++) for (uint32_t x = 0; x < 160; x++)
        mem_w8(dots + at(x, y), (uint8_t)(ours(x, y) ? KEEP + ART[(y - Y) * AW + x - X] : now[mem_r8(from + at(x, y))]));
    const uint32_t palette = g_to = dots + SIZE;
    for (uint32_t i = 0; i < 256; i++) mem_w16(palette + 2 * i, i < KEEP ? mem_r16(colours + 2 * order[i]) : ART_COLOURS[i - KEEP]);
    g_to += 512;
    longer(1, cards, dots, palette);
    const uint32_t w = PLACE(MENU_WORDS), wc = PLACE(MENU_WORDS_COLOURS);
    longer(3, words, w, wc);
}
bool patch(uint32_t s) {
    auto is = [&](uint32_t at, uint32_t v) { return mem_r32(s + at) == v; };
    if (!is(MARK, 5) || !is(0x1C1DC, 0x1A) || !is(0x1C2BC, 0x1A) || !is(0x153B8, 0x3C160000) || !is(0x153BC, 0x1C160) || !is(0x153C8, 0x61150000)) return false;
    Code c{s, g_own_memory, {}};
    const uint32_t help = c.here();        // a word for each letter, its two bytes the other way round
    for (const char* t = MENU_HELP; *t; t++) if (*t == '\n') c.op({10}); else { c.op({(uint32_t)(uint8_t)t[1] << 8 | (uint8_t)t[0]}); t++; }
    c.op({0x1A, 0});
    const uint32_t press = c.here(), ours = press + 40;   // A on a card: which one is it
    c.op({0x3C160000, 0x1C160, REG | 0x29, REG | 0x21}).op({0x3B010000, ours, 0x1F, REG | 0x21}).go(0x153C8);
    c.set(1, SIGNAL).op({0x01000001}).go(0x153AC);
    for (uint32_t i = 0; i < c.w.size(); i++) mem_w32(g_own_memory + i * 4, c.w[i]);
    mem_w32(s + 0x153B8, 0x01320000); mem_w32(s + 0x153BC, press);
    mem_w32(s + 0x32490 + 4 * 0x1F, help);
    mem_w32(s + MARK, 6);                  // cards
    return true;
}
#elif defined MENU_SETUP
// Clash of Ninja 2 and Gekitou Ninja Taisen! 2: the first page of the options, Game Setup, has six rows, 38 apart, the last one
// Return. The new one goes above it. The rows' words are pictures from a list: rows 6. MENU_SETUP: how far this region's script
// is shifted from the other's.
constexpr uint32_t MARK = 0x1258 + MENU_SETUP, ROW = 0x54, YELLOW = 0xFFFF00FF;
void labels() {
    const uint32_t file = mem_r32(MENU_PICTURES);
    if (!in_file(file) || mem_r32(file) != 20) return;
    const uint32_t rows = list(0, 6, 150, 26);
    if (!rows) return;
    g_to = g_own_memory + 0x400;
    const uint32_t w = PLACE(WORDS), c = PLACE(WORDS_COLOURS);
    longer(0, rows, w, c);
}
bool patch(uint32_t s) {
    const uint32_t d = s + MENU_SETUP;     // for all but the table of help texts
    auto is = [&](uint32_t at, uint32_t v) { return mem_r32(d + at) == v; };
    auto l = [](uint32_t at) { return at + MENU_SETUP; };
    if (!is(0x1258, 0x3B010000) || !is(0x125C, l(0x1094)) || !is(0x1260, 5) || !is(0x1274, 0x3C0C0000) || !is(0x1284, 6) || !is(0x12A0, 0x3C0D0000)
        || !is(0x12AC, 6) || !is(0x10A4, 0x3C000000) || !is(0x10B0, 0x3C180000) || !is(0x14F4, 0x3C180000) || !is(0x15BC, 0x3C000000) || !is(0x1848, 0x37040000)
        || !is(0x1858, 0x37000000) || !is(0x187C, 0x37000000) || !is(0x1B84, 0x3A030000) || !is(0xE14, MENU_HELPS) || mem_r32(s + MENU_HELPS + 24)) return false;
    Code c{s, g_own_memory, {}};
    const uint32_t help = c.text(MENU_HELP);
    auto put = [&](uint32_t at, std::initializer_list<uint32_t> v) { for (uint32_t x : v) { mem_w32(d + at, x); at += 4; } };
    // Seven rows, 32 apart.
    for (uint32_t at = 0x17B8; at < 0x1B34; at += 4)
        if (is(at, 0x37040000) && mem_r32(d + at + 4) >= 0x3C && mem_r32(d + at + 4) <= 0x53)
            if (const uint32_t y = mem_r32(d + at + 12); y >= 0x7E && y <= 0x116 && (y - 0x7E) % 38 == 0) put(at + 12, {0x7E + (y - 0x7E) / 38 * 32});
    put(0x10B8, {32}); put(0x14FC, {32});
    put(0x1284, {7}); put(0x12AC, {7}); put(0x10A8, {6});
    put(0x1B8C, {ROW});
    // Its words, with those of Return below.
    uint32_t to = c.here();
    c.op({0x37000000, 0x41, 0x86000005, 5, 7}).op({0x37040000, 0x41, 0x98, 0x7E + 6 * 32}).op({0x37000000, ROW, 0x86000006, 6, 7}).op({0x37040000, ROW, 0x98, 0x7E + 5 * 32}).go(l(0x187C));
    put(0x1858, {0x01320000, to});
    // The chosen row is yellow.
    to = c.here();
    c.op({0x3A010000, ROW, WHITE});
    const uint32_t a = c.here(), ours = a + 2 * 16 + 9 * 4 + 4, last = ours + 4 * 4;
    c.op({0x3B010000, ours, 5, REG | 0xB6}).op({0x3B010000, last, 6, REG | 0xB6});
    c.op({0x3C000000, 0x3C, REG | 1}).op({0x3C010000, REG | 0xB6, REG | 1}).op({0x3A010000, REG | 1, YELLOW}).op({0x01450000});
    c.op({0x3A010000, ROW, YELLOW, 0x01450000}).op({0x3A010000, 0x41, YELLOW, 0x01450000});
    put(0x15BC, {0x01320000, to});
    // A on a row: ours opens the page, Return leaves.
    to = c.here();
    const uint32_t open = to + 2 * 16 + 8;
    c.op({0x3B010000, open, 5, REG | 0xB6}).op({0x3B010000, l(0x1094), 6, REG | 0xB6}).go(l(0x1268));
    c.set(1, SIGNAL).go(l(0x1268));
    put(0x1258, {0x01320000, to});
    mem_w32(s + MENU_HELPS + 24, mem_r32(s + MENU_HELPS + 20)); mem_w32(s + MENU_HELPS + 20, help);
    if (c.w.size() * 4 > 0x400) fatal("the menu's new code is too long");
    for (size_t i = 0; i < c.w.size(); i++) mem_w32(g_own_memory + (uint32_t)i * 4, c.w[i]);
    return true;
}
#else
constexpr uint32_t MARK = 0x1040;
void labels() {}
// Clash of Ninja and Gekitou Ninja Taisen!: six rows, 36 apart, the last one Return; the new one goes above it.
bool patch(uint32_t s) {
    auto is = [&](uint32_t at, uint32_t v) { return mem_r32(s + at) == v; };
    if (!is(0x1040, 0x3E010002) || !is(0x1044, REG | 0x10) || !is(0x104C, 6) || !is(0x1200, 0x3E010002) || !is(0x13B8, 0x3E010002)
        || !is(0xE44, 0x013C0000) || !is(0xA74, 0x3A010000) || !is(0x718, 0x3C000000) || !is(0x8E8, 0x3C000000)) return false;
    Code c{s, g_own_memory, {}};
    const uint32_t label = c.text(MENU_LABEL), help = c.text(MENU_HELP);
    auto put = [&](uint32_t at, std::initializer_list<uint32_t> v) { for (uint32_t x : v) { mem_w32(s + at, x); at += 4; } };
    auto entry = [&](uint32_t table, uint32_t row) { return mem_r32(s + table + 16 + 4 * row); };
    const uint32_t help_size = mem_r32(s + 0x124C), create_help = mem_r32(s + 0xE48);

    // Seven rows fit when they stand 30 apart: the cursor, then the six there are.
    put(0x71C, {30}); put(0x8EC, {30});
    static const uint32_t y_at[] = {0xD8C, 0xDB0, 0xDD4, 0xDF8, 0xE1C};
    for (uint32_t i = 0; i < 5; i++) put(y_at[i], {120 + 30 * i});
    // (Return stands at 300 already, now the seventh place.)
    put(0xA34, {6}); put(0x11C0, {7}); put(0x11D4, {6});

    uint32_t to = c.here();              // the page is set up
    c.op({0x39130000, OBJECT, 14, MENU_LABEL_X, 270 + MENU_LABEL_Y, 375, 120, label}).op({0x37040000, OBJECT, MENU_LABEL_X, 270 + MENU_LABEL_Y}).op({0x61100000, OBJECT, MENU_LABEL_W, MENU_LABEL_H})
        .op({0x3A010000, OBJECT, WHITE}).set(0, SIGNAL).call(create_help).go(0xE4C);
    put(0xE44, {0x01320000, to});

    to = c.here();                       // B: Return is the row, all others lose the colour
    c.op({0x3A010000, 0x1A, WHITE}).op({0x3A010000, OBJECT, WHITE}).go(0xA80);
    put(0xA74, {0x01320000, to});

    uint32_t leave[7];                   // A on a row
    for (uint32_t i = 0; i < 5; i++) leave[i] = entry(0x1040, i);
    leave[5] = c.here(); c.set(1, SIGNAL).op({0x01000001}).go(0xE70);   // (a frame passes first)
    leave[6] = entry(0x1040, 5);
    to = c.here();
    c.op({0x3E010002, REG | 0x10, 0x01500002, 7}); for (uint32_t v : leave) c.op({v});
    put(0x1040, {0x01320000, to});

    const uint32_t chosen = c.here();    // the row becomes the chosen one: its help line, then its words turn orange
    c.op({0x39070000, 0x1D, help}).op({0x37040000, 0x1D, 0x78, 0x170}).op({0x61100000, 0x1D, help_size, help_size}).set(OBJECT, 1).go(0x13A8);
    to = c.here();
    c.op({0x3E010002, REG | 0x10, 0x01500002, 7});
    for (uint32_t i = 0; i < 7; i++) c.op({i == 5 ? chosen : entry(0x1200, i > 5 ? 5 : i)});
    put(0x1200, {0x01320000, to});

    const uint32_t left = c.here();      // and white again
    c.set(OBJECT, 1).go(0x1458);
    to = c.here();
    c.op({0x3E010002, REG | 0x10, 0x01500002, 7});
    for (uint32_t i = 0; i < 7; i++) c.op({i == 5 ? left : entry(0x13B8, i > 5 ? 5 : i)});
    put(0x13B8, {0x01320000, to});

    if (c.w.size() * 4 > OWN_MEMORY) fatal("the menu's new code is too long");
    for (size_t i = 0; i < c.w.size(); i++) mem_w32(g_own_memory + (uint32_t)i * 4, c.w[i]);
    return true;
}

#endif

bool in_ram(uint32_t a) { return a >= 0x80003000 && a < 0x81800000 - 0x10000 && !(a & 3); }
void frame(uint32_t) {
    static bool there;
    static uint32_t seen, word;          // looked at once for each script the game loads
    const uint32_t s = mem_r32(MENU_SCRIPT);
    if (!in_ram(s)) { seen = 0; return; }
    if (s != seen || mem_r32(s + MARK) != word) {
        const bool ok = patch(s);
        seen = s; word = mem_r32(s + MARK); there = ok;
        if (ok) { fprintf(stderr, "[menu] the settings are in the Options menu\n"); fflush(stderr); }
    }
    if (!there) return;
    labels();
    const uint32_t state = MENU_STATE, vars = in_ram(state) ? mem_r32(state) : 0;
    if (in_ram(vars) && mem_r32(state + 4) > SIGNAL && mem_r32(vars + 4 * SIGNAL) == 1) { mem_w32(vars + 4 * SIGNAL, 0); settings::request_open(); }
}
[[maybe_unused]] const bool g_hooked = (gx::set_guest_frame_hook(frame), true);
}  // namespace
#endif
