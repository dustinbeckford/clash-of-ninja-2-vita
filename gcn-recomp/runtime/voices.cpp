// The fight voices of the game's other language, straight from the disc of the other region (GAME_VOICES: that disc's ID).
// Every character's sounds are one MusyX project of 128 slots, fpack/chr/<name>3000.fpk, and a slot means the same on both
// discs; what differs is the numbers. A file with the other disc's sounds and this disc's numbers is laid behind the end
// of the disc, and the disc's directory in the game's memory points to it while the other voices are chosen.
// The announcer and the shouts of the menus (GAME_VOICE_BANKS) are such projects too; where one disc has a line that the other
// lacks, GAME_SLOT_SHIFT (bank, slot, by) moves the slots from that one on.
// What else belongs to a disc's language is streamed: the story's narration and the music (audio/) and the films (movie/).
// Those are taken from the other disc as they are, where the two differ.
#include "game.h"
#include "runtime.h"
#ifdef GAME_VOICES
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

bool di_open_second(const char* path);
bool di_second_read(uint64_t offset, void* dst, uint32_t len);
bool di_first_read(uint64_t offset, void* dst, uint32_t len);

namespace {
using std::string;
typedef std::vector<uint8_t> Bytes;
constexpr uint32_t BASE = 0x58000000, END = 0x80000000, BANK_MAX = 0x400000;   // behind the largest disc there is
struct File { uint32_t entry, at, size; };               // its line in the directory, where it is
struct Piece { uint32_t from, size; int where; uint32_t at; };   // where in the new file; 0: in head, 1: on this disc, 2: on the other
struct Laid { uint32_t entry, at, size, new_at, new_size; Bytes head; std::vector<Piece> pieces; string name; bool used; };
std::vector<Laid> g_laid;                                // in the order of new_at
uint32_t g_next = BASE;
bool lay(Laid&& l) {
    if (l.new_size > END - g_next) { fprintf(stderr, "[voices] no room for %s\n", l.name.c_str()); return false; }
    l.new_at = g_next;
    g_next += (l.new_size + 0x7FFF) & ~0x7FFFu;          // a stream starts on a block of 32 KB
    g_laid.push_back(std::move(l));
    return true;
}
uint32_t g_fst;

uint32_t r32(const uint8_t* p) { return p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint32_t r16(const uint8_t* p) { return p[0] << 8 | p[1]; }
void w32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
void w16(uint8_t* p, uint32_t v) { p[0] = v >> 8; p[1] = v; }

bool unpack(const Bytes& b, uint32_t size, Bytes& out) {   // Eighting's PRS
    size_t p = 0; int left = 0; uint32_t ctl = 0; bool ok = true;
    auto byte = [&]() -> uint32_t { if (p < b.size()) return b[p++]; ok = false; return 0; };
    auto bit = [&]() { if (!left) { ctl = byte(); left = 8; } return ctl >> --left & 1; };
    out.clear(); out.reserve(size);
    while (out.size() < size && ok) {
        if (bit()) { out.push_back((uint8_t)byte()); continue; }
        int n, back;
        if (bit()) { uint32_t w = byte() << 8; w |= byte(); n = w & 7; back = 0x2000 - (int)(w >> 3); n = n ? n + 2 : (int)byte() + 1; }
        else { n = bit() << 1; n = (n | bit()) + 2; back = 0x100 - (int)byte(); }
        if (back <= 0 || (size_t)back > out.size()) return false;
        while (n-- && out.size() < size) out.push_back(out[out.size() - back]);
    }
    return ok;
}

typedef bool (*Read)(uint64_t, void*, uint32_t);
std::map<string, File> directory(const uint8_t* t, uint32_t size) {
    std::map<string, File> out;
    if (size < 12) return out;
    const uint32_t n = r32(t + 8);
    if (n > size / 12) return out;
    std::vector<std::pair<uint32_t, string>> in{{n, ""}};
    for (uint32_t i = 1; i < n; i++) {
        while (in.size() > 1 && i >= in.back().first) in.pop_back();
        const uint8_t* e = t + i * 12;
        const uint32_t name = n * 12 + (r32(e) & 0xFFFFFF);
        if (name >= size) return out;
        string path = in.back().second + string((const char*)t + name, strnlen((const char*)t + name, size - name));
        for (char& c : path) c = (char)tolower((unsigned char)c);
        if (*e) in.push_back({r32(e + 8), path + "/"});
        else out[path] = {i, r32(e + 4), r32(e + 8)};
    }
    return out;
}

struct Part { uint32_t at, packed, size; };              // in an .fpk
struct Bank { Bytes raw_head; std::map<string, Part> part; uint32_t at = 0; };
bool open_bank(Read read, const File& f, Bank& b) {
    uint8_t h[16];
    if (!read(f.at, h, 16)) return false;
    const uint32_t n = r32(h + 4);
    if (!n || n > 64) return false;
    b.at = f.at; b.raw_head.resize(16 + 32 * n);
    if (!read(f.at, b.raw_head.data(), (uint32_t)b.raw_head.size())) return false;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* e = b.raw_head.data() + 16 + 32 * i;
        const string name((const char*)e, strnlen((const char*)e, 16));
        const Part p{r32(e + 20), r32(e + 24), r32(e + 28)};
        if (name.size() < 4 || (uint64_t)p.at + p.packed > f.size || p.size > 0x200000) return false;
        b.part[name.substr(name.size() - 3)] = p;
    }
    return b.part.count("poo") && b.part.count("pro") && b.part.count("sdi") && b.part.count("sam");
}
bool get(Read read, const Bank& b, const char* what, Bytes& out) {
    const Part p = b.part.at(what);
    Bytes raw(p.packed);
    if (!read(b.at + p.at, raw.data(), p.packed)) return false;
    if (p.packed == p.size) { out = std::move(raw); return true; }
    return unpack(raw, p.size, out);
}

// The numbers in one of a project's lists (single ones, or 8000 | first, last) get consecutive new ones.
bool renumber(Bytes& p, uint32_t at, uint32_t to, std::map<uint32_t, uint32_t>& m) {
    for (const uint32_t end = to + 0x80;;) {
        if (at + 4 > p.size()) return false;
        uint32_t a = r16(&p[at]), z = a; const bool range = a & 0x8000;
        if (a == 0xFFFF) return true;
        if (range) { a &= 0x7FFF; z = r16(&p[at + 2]); }
        if (z < a || to + (z - a) >= end) return false;
        for (uint32_t i = a; i <= z; i++) m[i] = to++;
        w16(&p[at], m[a] | (range ? 0x8000 : 0)); at += 2;
        if (range) { w16(&p[at], m[z]); at += 2; }
    }
}
struct Sfx { uint8_t* p; uint32_t n; };
Sfx slots(Bytes& p) {
    const uint32_t t = p.size() > 40 ? r32(&p[28]) : 0;
    if (!t || t + 4 > p.size()) return {nullptr, 0};
    const uint32_t n = r16(&p[t]);
    return t + 4 + n * 10 <= p.size() ? Sfx{&p[t + 4], n} : Sfx{nullptr, 0};
}

// The slot of the other disc that holds what our slot i does; -1: it has no such line.
struct Shift { const char* bank; int from, by; };
int partner(const Shift& s, int i) {
    if (!s.by || i < s.from + std::min(s.by, 0)) return i;
    return i < s.from ? -1 : i + s.by;
}

bool convert(const File& mine, const File& other, uint32_t numbers, const Shift& shift, Laid& out) {
    Bank a, b; Bytes ours, pro, poo, sdi;
    if (!open_bank(di_first_read, mine, a) || !open_bank(di_second_read, other, b)) return false;
    if (!get(di_first_read, a, "pro", ours) || !get(di_second_read, b, "pro", pro) || !get(di_second_read, b, "poo", poo) || !get(di_second_read, b, "sdi", sdi)) return false;
    Part sam = b.part.at("sam");
    Bytes loose;                                         // small banks have their sounds packed too: those are kept unpacked in memory
    if (sam.packed != sam.size && (sam.size > 0x100000 || !get(di_second_read, b, "sam", loose))) return false;
    std::map<uint32_t, uint32_t> macro, sample;
    const Sfx to = slots(ours), from = slots(pro);
    if (!to.n || !from.n || !renumber(pro, r32(&pro[8]), numbers, macro) || !renumber(pro, r32(&pro[12]), numbers, sample)) return false;
    memcpy(&pro[4], &ours[4], 2);                        // the group
    const uint32_t table = r32(&pro[28]);
    Bytes list;                                          // our slots with the other disc's sounds
    for (uint32_t i = 0; i < to.n; i++) {
        const uint8_t* own = to.p + 10 * i;
        int k = partner(shift, (int)i);
        for (uint32_t j = 0; (k < 0 || (uint32_t)k >= from.n) && j < to.n; j++)   // a second slot for a sound that has one
            if (r16(to.p + 10 * j + 2) == r16(own + 2) && partner(shift, (int)j) >= 0 && (uint32_t)partner(shift, (int)j) < from.n) k = partner(shift, (int)j);
        const bool silent = k < 0 || (uint32_t)k >= from.n;
        uint8_t e[10];
        memcpy(e, from.p + 10 * (silent ? 0 : k), 10);
        const auto m = macro.find(r16(e + 2));
        if (m == macro.end()) return false;
        memcpy(e, own, 2); w16(e + 2, m->second);
        if (silent) e[6] = 0;                            // its loudness
        list.insert(list.end(), e, e + 10);
    }
    if (to.n != from.n) {                                // the list is what the project ends with
        if (table + 4 + from.n * 10 + 32 < pro.size()) return false;
        pro.resize(table + 4); w16(&pro[table], to.n);
        pro.insert(pro.end(), list.begin(), list.end());
        pro.resize((pro.size() + 3) & ~3u);
        w32(&pro[0], (uint32_t)pro.size());              // where the next project would start: none
        pro.resize(pro.size() + 4, 0xFF);
    } else memcpy(from.p, list.data(), list.size());
    for (uint32_t o = r32(&poo[0]); o + 8 < poo.size();) {   // the macros: number, then commands of 8 bytes; 10 starts a sample
        const uint32_t z = r32(&poo[o]);
        if (!z || z == 0xFFFFFFFF) break;
        const auto m = macro.find(r16(&poo[o + 4]));
        if (m == macro.end() || z < 8 || o + z > poo.size()) return false;
        w16(&poo[o + 4], m->second);
        for (uint32_t k = o + 8; k + 8 <= o + z; k += 8)
            if (poo[k + 3] == 0x10) {
                const auto s = sample.find(r16(&poo[k + 1]));
                if (s == sample.end()) return false;
                w16(&poo[k + 1], s->second);
            }
        o += z;
    }
    for (uint32_t o = 0; o + 32 <= sdi.size() && r32(&sdi[o]) != 0xFFFFFFFF; o += 32) {
        const auto s = sample.find(r16(&sdi[o]));
        if (s == sample.end()) return false;
        w16(&sdi[o], s->second);
    }
    Bytes& h = out.head; h = a.raw_head; h.resize((h.size() + 31) & ~31u);
    const uint32_t n = r32(&h[4]), top = (uint32_t)h.size();
    uint32_t end = top;
    out.pieces.push_back({0, top, 0, 0});
    for (uint32_t i = 0; i < n; i++) {                   // what is not a sound stays on its disc, and so do large sounds
        const uint32_t e = 16 + 32 * i;
        const string name((const char*)&h[e], strnlen((const char*)&h[e], 16)), k = name.substr(name.size() - 3);
        const Bytes* d = k == "pro" ? &pro : k == "poo" ? &poo : k == "sdi" ? &sdi : k == "sam" && !loose.empty() ? &loose : nullptr;
        Piece q{end, 0, 0, 0};
        uint32_t size;
        if (d) { q.at = (uint32_t)h.size(); q.size = size = (uint32_t)d->size(); h.insert(h.end(), d->begin(), d->end()); }
        else if (k == "sam") { q.where = 2; q.at = b.at + sam.at; q.size = size = sam.size; }
        else { q.where = 1; q.at = a.at + r32(&h[e + 20]); q.size = r32(&h[e + 24]); size = r32(&h[e + 28]); }
        w32(&h[e + 20], end); w32(&h[e + 24], q.size); w32(&h[e + 28], size);
        out.pieces.push_back(q);
        end += (q.size + 31) & ~31u;
    }
    out.new_size = end;
    w32(&h[12], end);
    out.entry = mine.entry; out.at = mine.at; out.size = mine.size;
    return out.new_size <= BANK_MAX;
}
}  // namespace

// A read behind the disc's end.
bool voices_read(uint64_t offset, uint8_t* p, uint32_t len) {
    if (offset < BASE) return false;
    memset(p, 0, len);
    size_t i = 0, z = g_laid.size();
    while (i < z) { const size_t m = (i + z) / 2; if (g_laid[m].new_at <= offset) i = m + 1; else z = m; }
    if (!i) return true;
    Laid& l = g_laid[i - 1];
    uint64_t at = offset - l.new_at;
    if (!l.used) { l.used = true; fprintf(stderr, "[voices] %s from the other disc\n", l.name.c_str()); }
    for (const Piece& q : l.pieces) {
        const uint64_t from = std::max<uint64_t>(at, q.from), to = std::min<uint64_t>(at + len, (uint64_t)q.from + q.size);
        if (from >= to) continue;
        uint8_t* d = p + (from - at);
        const uint32_t in = (uint32_t)(from - q.from), n = (uint32_t)(to - from);
        if (!q.where) memcpy(d, &l.head[q.at + in], n);
        else if (!(q.where == 1 ? di_first_read : di_second_read)((uint64_t)q.at + in, d, n)) return false;
    }
    return true;
}

bool voices_there() { return !g_laid.empty(); }
void voices_choose(bool other) {     // from the next time the game loads a character
    for (const Laid& l : g_laid) {
        mem_w32(g_fst + l.entry * 12 + 4, other ? l.new_at : l.at);
        mem_w32(g_fst + l.entry * 12 + 8, other ? l.new_size : l.size);
    }
    fprintf(stderr, "[voices] %s\n", g_laid.empty() ? "only this disc's" : other ? "the other language's" : "this disc's"); fflush(stderr);
}

// GCN_DISC2: the other region's disc image. GCN_VOICES=1 starts with its voices.
void voices_start(uint32_t fst, uint32_t size) {
    const char *path = getenv("GCN_DISC2"), *on = getenv("GCN_VOICES");
    uint8_t h[0x440];
    if (!path || !*path) return;
    if (!di_open_second(path) || !di_second_read(0, h, sizeof h) || memcmp(h, GAME_VOICES, 6)) { fprintf(stderr, "[voices] %s is not the other disc\n", path); return; }
    Bytes t(std::min(r32(h + 0x428), 0x100000u));
    if (!di_second_read(r32(h + 0x424), t.data(), (uint32_t)t.size())) return;
    g_fst = fst;
    const auto a = directory((const uint8_t*)mem_ptr(fst), size), b = directory(t.data(), (uint32_t)t.size());
    int fighters = 0, banks = 0, streams = 0;
    static const Shift shifts[] = {
#ifdef GAME_SLOT_SHIFT
        GAME_SLOT_SHIFT,
#endif
        {"", 0, 0}};
    auto bank = [&](const string& name, const File& f) {
        const auto o = b.find(name);
        const Shift* s = shifts;
        while (*s->bank && name != s->bank) s++;
        Laid l{};
        l.name = name;
        if (o == b.end() || !convert(f, o->second, 0x400 + 0x80 * (uint32_t)g_laid.size(), *s, l)) { fprintf(stderr, "[voices] %s: kept\n", name.c_str()); return false; }
        return lay(std::move(l));
    };
    for (const auto& [name, f] : a)
        if (!name.compare(0, 10, "fpack/chr/") && name.size() >= 18 && !name.compare(name.size() - 8, 8, "3000.fpk")) fighters += bank(name, f);
#ifdef GAME_VOICE_BANKS
    for (const char* name : {GAME_VOICE_BANKS}) if (const auto f = a.find(name); f != a.end()) banks += bank(name, f->second);
#endif
    for (const auto& [name, f] : a) {
        if (name.compare(0, 6, "audio/") && name.compare(0, 6, "movie/")) continue;
        const auto o = b.find(name);
        if (o == b.end()) continue;
        if (o->second.size == f.size) {                  // the same on both discs?
            uint8_t x[512], y[512]; bool same = true;
            for (uint32_t part = 1; same && part < 4; part++) {
                const uint32_t at = f.size / 4 * part & ~0x7FFu;
                if (at + sizeof x > f.size) break;
                same = di_first_read(f.at + at, x, sizeof x) && di_second_read(o->second.at + at, y, sizeof y) && !memcmp(x, y, sizeof x);
            }
            if (same) continue;
        }
        Laid l{};
        l.entry = f.entry; l.at = f.at; l.size = f.size; l.name = name;
        l.new_size = o->second.size; l.pieces.push_back({0, o->second.size, 2, o->second.at});
        streams += lay(std::move(l));
    }
    fprintf(stderr, "[voices] %d characters, %d other banks and %d tracks and films from %s\n", fighters, banks, streams, path);
    voices_choose(on && *on == '1');
}
#endif
