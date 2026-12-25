// The Wii's second processor, seen from the game: the IPC registers, and the IOS devices a
// disc game opens through them -- the disc (/dev/di), the NAND file system (/dev/fs and the
// files themselves), title information (/dev/es) and the power buttons (/dev/stm). A device
// that is not here does not exist, which is what a game is told.
#include "../runtime.h"
#ifdef GCN_WII
#include "../platform.h"
#include "wii.h"
#include <algorithm>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <string>
#include <vector>
namespace fs = std::filesystem;

enum : int32_t { IPC_OK = 0, IPC_EINVAL = -4, IPC_ENOENT = -6, FS_EINVAL = -101, FS_EEXIST = -105, FS_ENOENT = -106 };
enum class Dev { File, Fs, Es, Di, StmImm, StmHook, Bt };
struct Handle { Dev dev; std::string path; std::vector<uint8_t> data; uint32_t pos = 0, mode = 0; bool dirty = false; };
static std::map<int32_t, Handle> g_open;
static uint32_t g_stm_hook;       // the event hook's request, held until something happens
static uint8_t g_hdr[0x20];
static const bool g_ioslog = getenv("GCN_IOSLOG") != nullptr;
#define IOSLOG(...) do { if (g_ioslog) { fprintf(stderr, "[ios] " __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint32_t pr32(uint32_t pa) { return mem_r32(0x80000000u | (pa & 0x1FFFFFFF)); }
static void pw32(uint32_t pa, uint32_t v) { mem_w32(0x80000000u | (pa & 0x1FFFFFFF), v); }
static uint8_t* room(uint32_t pa, uint32_t len) { return dma_fit("IOS", pa, len) == len ? phys_ptr(pa) : nullptr; }
static std::string path_at(uint32_t pa) {
    char s[65] = {};
    if (uint8_t* p = room(pa, 64)) memcpy(s, p, 64);
    return s;
}

// ---- NAND: a folder on the host, beside the saves ----
static fs::path nand(const std::string& p) {
    static const fs::path root = (g_save_dir ? fs::path(g_save_dir) : fs::path("saves")) / "nand";
    std::string rel;
    for (char c : p) rel += (c == ':' || c == '\\') ? '_' : c;
    while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
    if (rel.find("..") != std::string::npos) rel = "bad";
    return root / rel;
}
static std::string title_dir() {
    char b[64];
    snprintf(b, sizeof(b), "/title/00010000/%02x%02x%02x%02x/data", g_hdr[0], g_hdr[1], g_hdr[2], g_hdr[3]);
    return b;
}
static bool slurp(const fs::path& p, std::vector<uint8_t>& out) {
    FILE* f = fopen(p.string().c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); out.resize((size_t)ftell(f)); fseek(f, 0, SEEK_SET);
    const bool ok = out.empty() || fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}
static bool spill(const fs::path& p, const std::vector<uint8_t>& d) {
    fs::path t = p; t += ".new";
    FILE* f = fopen(t.string().c_str(), "wb");
    if (!f) return false;
    bool ok = d.empty() || fwrite(d.data(), 1, d.size(), f) == d.size();
    ok = fclose(f) == 0 && ok;
    std::error_code ec;
#ifdef __vita__
    if (ok) fs::remove(p, ec), ec.clear();     // renaming does not replace a file there
#endif
    if (ok) fs::rename(t, p, ec);
    return ok && !ec;
}

// SYSCONF: the console's settings, as the menu would have left them.
static void make_sysconf() {
    const fs::path p = nand("/shared2/sys/SYSCONF");
    std::error_code ec;
    if (fs::exists(p, ec)) return;
    fs::create_directories(p.parent_path(), ec);
    struct Item { const char* name; int type; std::vector<uint8_t> v; };  // 1 big array, 2 array, 3 byte, 5 long, 7 bool
    std::vector<Item> items = {
        {"IPL.CB", 5, {0, 0, 0, 0}}, {"IPL.AR", 3, {1}}, {"IPL.SSV", 3, {0}}, {"IPL.LNG", 3, {1}}, {"IPL.PGS", 3, {0}},
        {"IPL.E60", 3, {1}}, {"IPL.SND", 3, {1}}, {"IPL.IDL", 2, {0, 0}}, {"IPL.CD", 7, {1}}, {"IPL.EULA", 7, {1}},
        {"IPL.UPT", 3, {2}}, {"BT.SENS", 5, {0, 0, 0, 3}}, {"BT.BAR", 3, {1}}, {"BT.SPKV", 3, {0x58}}, {"BT.MOT", 3, {1}},
        {"IPL.NIK", 2, std::vector<uint8_t>(0x16, 0)},
        {"BT.DINF", 1, std::vector<uint8_t>(0x461, 0)}, {"BT.CDIF", 1, std::vector<uint8_t>(0x205, 0)},
        {"IPL.SADR", 1, std::vector<uint8_t>(0x1008, 0)}, {"IPL.PC", 2, std::vector<uint8_t>(0x4A, 0)},
    };
    items[15].v[1] = 'W'; items[15].v[3] = 'i'; items[15].v[5] = 'i'; items[15].v[0x15] = 3;
    const uint8_t country = g_hdr[3] == 'J' ? 1 : g_hdr[3] == 'E' ? 49 : 110;
    items[18].v[0] = country;
    if (g_hdr[3] == 'J') items[3].v[0] = 0;   // the menu's language: Japanese
    std::vector<uint8_t> f = {'S', 'C', 'v', '0', (uint8_t)(items.size() >> 8), (uint8_t)items.size()};
    std::vector<uint8_t> body;
    const uint32_t start = 6 + 2 * ((uint32_t)items.size() + 1);
    auto at = [&] { const uint32_t o = start + (uint32_t)body.size(); f.push_back((uint8_t)(o >> 8)); f.push_back((uint8_t)o); };
    for (auto& i : items) {
        at();
        body.push_back((uint8_t)(i.type << 5 | (strlen(i.name) - 1)));
        body.insert(body.end(), i.name, i.name + strlen(i.name));
        if (i.type == 1) { body.push_back((uint8_t)((i.v.size() - 1) >> 8)); body.push_back((uint8_t)(i.v.size() - 1)); }
        if (i.type == 2) body.push_back((uint8_t)(i.v.size() - 1));
        body.insert(body.end(), i.v.begin(), i.v.end());
    }
    at();
    f.insert(f.end(), body.begin(), body.end());
    f.resize(0x4000);
    memcpy(&f[0x3FFC], "SCed", 4);
    spill(p, f);
}

// GCN_LANGUAGE=<number>: the language of the console's menu, which a game with several languages follows.
static void set_language() {
    const char* e = getenv("GCN_LANGUAGE");
    std::vector<uint8_t> f;
    if (!e || !*e || !slurp(nand("/shared2/sys/SYSCONF"), f)) return;
    static const char name[] = "IPL.LNG";
    const auto at = std::search(f.begin(), f.end(), name, name + 7);
    if (f.end() - at < 8 || at[7] == (uint8_t)atoi(e)) return;
    at[7] = (uint8_t)atoi(e);
    spill(nand("/shared2/sys/SYSCONF"), f);
}

// The folders a console has. Making one, or only looking whether it is there, is slow on the Vita's memory card
// (seven seconds for all of them), so it is done once: SYSCONF, the last thing made, says that all of it is there.
static void make_nand() {
    std::error_code ec;
    const std::string title = title_dir();
    if (fs::exists(nand("/shared2/sys/SYSCONF"), ec) && fs::exists(nand(title), ec)) return;
    fs::create_directories(nand(""), ec);
    for (const std::string& d : std::initializer_list<std::string>{
             "/tmp", "/tmp/sys", "/import", "/meta", "/ticket", "/shared1", "/shared2", "/shared2/test2", "/shared2/title", "/shared2/sys", "/sys",
             "/title", "/title/00000001", "/title/00000001/00000002", "/title/00000001/00000002/data", "/title/00010000",
             title.substr(0, title.rfind('/')), title, "/title/00010001", "/title/00010002", "/title/00010003", "/title/00010004",
             "/title/00010005", "/title/00010006", "/title/00010007"})
        fs::create_directory(nand(d), ec);
    make_sysconf();
}

static int32_t nand_open(const std::string& path, uint32_t mode) {
    Handle h{Dev::File, path};
    h.mode = mode;
    std::error_code ec;
    if (fs::is_directory(nand(path), ec) || !slurp(nand(path), h.data)) return FS_ENOENT;
    int32_t fd = 32;
    while (g_open.count(fd)) fd++;
    g_open[fd] = std::move(h);
    return fd;
}
static int32_t dev_open(const std::string& path, uint32_t mode) {
    static const struct { const char* name; Dev dev; } devs[] = {
        {"/dev/fs", Dev::Fs}, {"/dev/es", Dev::Es}, {"/dev/di", Dev::Di},
        {"/dev/stm/immediate", Dev::StmImm}, {"/dev/stm/eventhook", Dev::StmHook}, {"/dev/usb/oh1/57e/305", Dev::Bt}};
    for (auto& d : devs)
        if (path == d.name) {
            int32_t fd = 1;
            while (g_open.count(fd)) fd++;
            g_open[fd] = Handle{d.dev, path};
            return fd;
        }
    return path.rfind("/dev/", 0) == 0 ? IPC_ENOENT : nand_open(path, mode);
}
static int32_t make_node(uint32_t in, bool dir) {   // uid, gid, path[64], ...
    const std::string path = path_at(in + 6);
    std::error_code ec;
    const fs::path p = nand(path);
    if (fs::exists(p, ec)) return FS_EEXIST;
    if (!fs::is_directory(p.parent_path(), ec)) return FS_ENOENT;
    IOSLOG("create %s%s", path.c_str(), dir ? "/" : "");
    if (dir) return fs::create_directory(p, ec) ? IPC_OK : FS_EINVAL;
    return spill(p, {}) ? IPC_OK : FS_EINVAL;
}
static int32_t fs_ioctl(Handle& h, uint32_t num, uint32_t in, uint32_t out, uint32_t outlen) {
    std::error_code ec;
    switch (num) {
    case 2: {
        static const uint32_t stats[7] = {0x4000, 0x5DEC, 0x1DD4, 0x10, 0x2F0, 0x146B, 0x0394};
        for (int i = 0; i < 7 && 4u * i + 4 <= outlen; i++) pw32(out + 4 * i, stats[i]);
        return IPC_OK;
    }
    case 3: return make_node(in, true);
    case 9: return make_node(in, false);
    case 5: return fs::exists(nand(path_at(in + 6)), ec) ? IPC_OK : FS_ENOENT;
    case 6: {
        const std::string p = path_at(in);
        if (!fs::exists(nand(p), ec)) return FS_ENOENT;
        uint8_t* o = room(out, 0x4C);
        if (!o) return FS_EINVAL;
        memset(o, 0, 0x4C);
        o[2] = 0x10; o[4] = g_hdr[4]; o[5] = g_hdr[5];
        memcpy(o + 6, p.c_str(), std::min<size_t>(p.size(), 63));
        o[0x46] = o[0x47] = o[0x48] = 3;
        return IPC_OK;
    }
    case 7: return fs::remove_all(nand(path_at(in)), ec) > 0 && !ec ? IPC_OK : FS_ENOENT;
    case 8: {
        const fs::path a = nand(path_at(in)), b = nand(path_at(in + 64));
        if (!fs::exists(a, ec)) return FS_ENOENT;
        if (fs::is_directory(b, ec)) fs::remove_all(b, ec);
#ifdef __vita__
        fs::remove(b, ec);
#endif
        fs::rename(a, b, ec);
        return ec ? FS_EINVAL : IPC_OK;
    }
    case 11:
        if (h.dev != Dev::File) return FS_EINVAL;
        pw32(out, (uint32_t)h.data.size()); pw32(out + 4, h.pos);
        return IPC_OK;
    }
    return IPC_OK;
}

struct Vec { uint32_t ptr, len; };
static int32_t fs_ioctlv(uint32_t num, const std::vector<Vec>& v, uint32_t nin) {
    std::error_code ec;
    if (v.empty()) return FS_EINVAL;
    const fs::path p = nand(path_at(v[0].ptr));
    if (num == 4) {
        if (!fs::is_directory(p, ec)) return fs::exists(p, ec) ? FS_EINVAL : FS_ENOENT;
        std::vector<std::string> names;
        for (auto& e : fs::directory_iterator(p, ec)) names.push_back(e.path().filename().string());
        uint32_t n = (uint32_t)names.size();
        if (nin >= 2 && v.size() >= 4) {
            n = std::min(n, pr32(v[1].ptr));
            std::string all;
            for (uint32_t i = 0; i < n; i++) all += names[i] + '\0';
            if (all.size() > v[2].len) return FS_EINVAL;
            if (uint8_t* o = room(v[2].ptr, v[2].len)) { memset(o, 0, v[2].len); memcpy(o, all.data(), all.size()); }
        }
        pw32(v.back().ptr, n);
        return IPC_OK;
    }
    if (num == 12 && v.size() >= 3) {
        if (!fs::exists(p, ec)) return FS_ENOENT;
        uint32_t blocks = 0, nodes = 1;
        if (fs::is_directory(p, ec))
            for (auto& e : fs::recursive_directory_iterator(p, ec)) {
                nodes++;
                if (e.is_regular_file(ec)) blocks += (uint32_t)((e.file_size(ec) + 0x3FFF) / 0x4000);
            }
        pw32(v[1].ptr, blocks); pw32(v[2].ptr, nodes);
        return IPC_OK;
    }
    return IPC_OK;
}

static int32_t es_ioctlv(uint32_t num, const std::vector<Vec>& v, uint32_t nin) {
    for (size_t i = nin; i < v.size(); i++)
        if (uint8_t* o = room(v[i].ptr, v[i].len)) memset(o, 0, v[i].len);
    const uint32_t out = v.size() > nin ? v[nin].ptr : 0;
    switch (num) {
    case 0x07: if (out) pw32(out, 0x04000001); break;                         // device id
    case 0x12: case 0x0E: case 0x0C: case 0x0F: break;                        // counts: none
    case 0x1D: if (out) strcpy((char*)phys_ptr(out), title_dir().c_str()); break;
    case 0x20: if (out) { pw32(out, 0x00010000); memcpy(phys_ptr(out + 4), g_hdr, 4); } break;
    }
    return IPC_OK;
}

// The disc. IOS answers 1 for a command that completed, 2 for one the drive refused; the
// game then asks for the drive's error.
static uint32_t g_di_error;
static int32_t di_ioctl(uint32_t num, uint32_t in, uint32_t out, uint32_t outlen, uint64_t& delay) {
    switch (num) {
    case 0x12: if (uint8_t* o = room(out, 0x20)) { memset(o, 0, 0x20); o[3] = 2; o[4] = 0x20; o[5] = 6; o[6] = 5; o[7] = 0x26; o[8] = 0x41; } return 1;
    case 0x70: if (uint8_t* o = room(out, 0x20)) iso_read(0, o, 0x20); return 1;
    case 0x71: case 0x8D: {
        const uint32_t len = pr32(in + 4);
        const uint64_t off = (uint64_t)pr32(in + 8) << 2;
        LOG(LOG_DVD, "read %llX %X -> %08X", (unsigned long long)off, len, out);
        IOSLOG("read %llX %X -> %08X", (unsigned long long)off, len, out);
        uint8_t* o = room(out, std::min(len, outlen));
        if (!o) return 2;
        if (num == 0x8D && off >= 0x50000) {   // raw reads: only the disc's first blocks
            g_di_error = 0x00052100;           // "logical block address out of range"
            return 2;
        }
        if (num == 0x8D) memset(o, 0, std::min(len, outlen));
        else if (!iso_read(off, o, std::min(len, outlen))) return 2;
        debug_guard_dma("DVD read", out, len);
        delay += (uint64_t)len * TB_FREQ / (64 << 20);
        return 1;
    }
    case 0x7A: pw32(out, 0); return 1;      // cover register: closed
    case 0xA4: g_di_error = 0x00052000; return 2;   // report key: a Wii drive has no such command
    case 0x88: pw32(out, 2); return 1;      // cover status: a disc is in
    case 0xE0: pw32(out, g_di_error); g_di_error = 0; return 1;
    default: if (out && outlen >= 4) pw32(out, 0); return 1;
    }
}

// The Bluetooth adapter's USB endpoints. A read waits until there is an event to give it.
struct BtRead { uint32_t rq, out, len; };
static std::deque<BtRead> g_bt_reads;
static std::deque<std::vector<uint8_t>> g_bt_events;
static void finish(uint32_t rq, int32_t ret, uint64_t delay);
static void bt_deliver() {
    while (!g_bt_reads.empty() && !g_bt_events.empty()) {
        const BtRead r = g_bt_reads.front();
        g_bt_reads.pop_front();
        const auto& e = g_bt_events.front();
        const uint32_t n = std::min<uint32_t>(r.len, (uint32_t)e.size());
        if (uint8_t* o = room(r.out, n)) memcpy(o, e.data(), n);
        g_bt_events.pop_front();
        finish(r.rq, (int32_t)n, TB_FREQ / 2000);
    }
}
static bool bt_ioctlv(uint32_t rq, uint32_t num, const std::vector<Vec>& v, int32_t& ret) {
    ret = IPC_OK;
    if (num == 0 && v.size() >= 7) {          // a control transfer carries a command
        if (uint8_t* p = room(v[6].ptr, v[6].len)) {
            IOSLOG("bluetooth command %02X%02X", p[1], p[0]);
            bt_command(p, v[6].len, g_bt_events);
            ret = (int32_t)v[6].len;
        }
        event_schedule_in(TB_FREQ / 1000, bt_deliver);
        return true;
    }
    if (num == 2 && v.size() >= 3) { g_bt_reads.push_back({rq, v[2].ptr, v[2].len}); bt_deliver(); return false; }
    if (num == 1 && v.size() >= 3) {          // data: nothing ever comes in, what goes out is taken
        if (mem_r8(0x80000000u | (v[0].ptr & 0x1FFFFFFF)) & 0x80) return false;
        ret = (int32_t)v[2].len;
        return true;
    }
    IOSLOG("bluetooth ioctlv %u with %u vectors", num, (unsigned)v.size());
    return true;
}

// Runs one request; false when it is not answered yet.
static bool execute(uint32_t rq, int32_t& ret, uint64_t& delay) {
    const uint32_t cmd = pr32(rq);
    const int32_t fd = (int32_t)pr32(rq + 8);
    const uint32_t a0 = pr32(rq + 12), a1 = pr32(rq + 16), a2 = pr32(rq + 20), a3 = pr32(rq + 24), a4 = pr32(rq + 28);
    if (cmd == 1) {
        const std::string path = path_at(a0);
        ret = dev_open(path, a1);
        IOSLOG("open %s mode %u -> %d", path.c_str(), a1, ret);
        return true;
    }
    auto it = g_open.find(fd);
    if (it == g_open.end()) { ret = IPC_EINVAL; IOSLOG("command %u on closed handle %d", cmd, fd); return true; }
    Handle& h = it->second;
    switch (cmd) {
    case 2:
        if (h.dirty && !spill(nand(h.path), h.data)) IOSLOG("could not write %s", h.path.c_str());
        g_open.erase(it);
        ret = IPC_OK;
        return true;
    case 3: case 4: {
        uint8_t* p = room(a0, a1);
        if (h.dev != Dev::File || !p) { ret = FS_EINVAL; return true; }
        if (cmd == 3) {
            const uint32_t n = h.pos >= h.data.size() ? 0 : std::min<uint32_t>(a1, (uint32_t)h.data.size() - h.pos);
            memcpy(p, h.data.data() + h.pos, n);
            h.pos += n;
            ret = (int32_t)n;
        } else {
            if (h.pos + a1 > h.data.size()) h.data.resize(h.pos + a1);
            memcpy(h.data.data() + h.pos, p, a1);
            h.pos += a1;
            h.dirty = true;
            ret = (int32_t)a1;
        }
        return true;
    }
    case 5: {
        const int64_t base = a1 == 0 ? 0 : a1 == 1 ? h.pos : (int64_t)h.data.size();
        const int64_t to = base + (int32_t)a0;
        if (to < 0 || to > (int64_t)h.data.size()) { ret = FS_EINVAL; return true; }
        ret = (int32_t)(h.pos = (uint32_t)to);
        return true;
    }
    case 6:
        switch (h.dev) {
        case Dev::Fs: case Dev::File: ret = fs_ioctl(h, a0, a1, a3, a4); break;
        case Dev::Di: ret = di_ioctl(a0, a1, a3, a4, delay); break;
        case Dev::StmHook: g_stm_hook = rq; return false;
        case Dev::StmImm:
            ret = IPC_OK;
            if (a0 == 0x3002 && g_stm_hook) { pw32(a3, 0); }
            break;
        default: ret = IPC_OK; break;
        }
        if (h.dev != Dev::Di || a0 != 0x71) IOSLOG("ioctl %s %X -> %d", h.path.c_str(), a0, ret);
        return true;
    case 7: {
        std::vector<Vec> v;
        for (uint32_t i = 0; i < std::min(a1 + a2, 16u); i++) v.push_back({pr32(a3 + 8 * i), pr32(a3 + 8 * i + 4)});
        if (h.dev == Dev::Bt) return bt_ioctlv(rq, a0, v, ret);
        if (h.dev == Dev::Fs) ret = fs_ioctlv(a0, v, a1);
        else if (h.dev == Dev::Es) ret = es_ioctlv(a0, v, a1);
        else if (h.dev == Dev::Di) { for (size_t i = a1; i < v.size(); i++) if (uint8_t* o = room(v[i].ptr, v[i].len)) memset(o, 0, v[i].len); ret = 1; }
        else ret = IPC_OK;
        IOSLOG("ioctlv %s %X (%u in, %u out) -> %d", h.path.c_str(), a0, a1, a2, ret);
        return true;
    }
    }
    ret = IPC_EINVAL;
    return true;
}

// ---- the registers ----
enum : uint32_t { X1 = 1, Y2 = 2, Y1 = 4, X2 = 8, IY1 = 16, IY2 = 32, IPC_IRQ = 0x40000000 };
static uint32_t g_ppcmsg, g_armmsg, g_ctrl, g_flags, g_mask, g_other[0x400];
static std::deque<uint32_t> g_requests, g_replies;

static void update_irq() {
    if (((g_ctrl & Y1) && (g_ctrl & IY1)) || ((g_ctrl & Y2) && (g_ctrl & IY2))) g_flags |= IPC_IRQ;
    pi_set_interrupt(INT_IPC, (g_flags & g_mask) != 0);
}
static void pump();
static void finish(uint32_t rq, int32_t ret, uint64_t delay) {
    event_schedule_in(delay, [rq, ret] {
        pw32(rq + 8, pr32(rq));
        pw32(rq, 8);
        pw32(rq + 4, (uint32_t)ret);
        g_replies.push_back(rq);
        pump();
    });
}
// The ARM side speaks only when the last thing it said has been taken.
static void pump() {
    if ((g_ctrl & (Y1 | Y2)) || (g_flags & IPC_IRQ)) return;
    if (!g_requests.empty()) {
        const uint32_t rq = g_requests.front();
        g_requests.pop_front();
        g_ctrl |= Y2;
        g_armmsg = rq;
        uint64_t delay = TB_FREQ / 20000;
        int32_t ret = 0;
        if (execute(rq, ret, delay)) finish(rq, ret, delay);
    } else if (!g_replies.empty()) {
        g_armmsg = g_replies.front();
        g_replies.pop_front();
        g_ctrl |= Y1;
    } else return;
    update_irq();
}
static void pump_soon() { event_schedule_in(TB_FREQ / 200000, pump); }

uint32_t hollywood_read32(uint32_t off) {
    switch (off) {
    case 0x00: return g_ppcmsg;
    case 0x04: return g_ctrl;
    case 0x08: return g_armmsg;
    case 0x30: return g_flags;
    case 0x34: return g_mask;
    }
    return g_other[(off & 0xFFF) >> 2];
}
void hollywood_write32(uint32_t off, uint32_t v) {
    switch (off) {
    case 0x00: g_ppcmsg = v; return;
    case 0x04:
        g_ctrl = (g_ctrl & ~(IY1 | IY2)) | (v & (IY1 | IY2));
        g_ctrl &= ~(v & (Y1 | Y2));
        if (v & X1) {
            static bool first = true;
            if (first) { first = false; iso_read(0, g_hdr, sizeof(g_hdr)); make_nand(); set_language(); }
            g_requests.push_back(g_ppcmsg);
        }
        update_irq();
        pump_soon();
        return;
    case 0x30: g_flags &= ~v; update_irq(); pump_soon(); return;
    case 0x34: g_mask = v; update_irq(); return;
    }
    g_other[(off & 0xFFF) >> 2] = v;
}
#endif
