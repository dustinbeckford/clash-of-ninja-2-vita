// PC only. GCN_SHADER_DUMP=<dir>: writes the Vita shader source of every distinct pixel
// state the game draws with, so that the sources can be checked without a Vita.
#include "shadergen_vita.h"
#include <cstdio>
#include <cstdlib>
#include <unordered_set>
extern void (*g_batch_hook)(const gx::Batch&);
static void dump_vita_shaders(const gx::Batch& b) {
    static const char* dir = getenv("GCN_SHADER_DUMP");
    if (!dir) return;
    static std::unordered_set<gx::VitaKey, gx::VitaKeyHash> seen;
    static bool vs[16][2];
    auto put = [](const std::string& name, const std::string& text) {
        if (FILE* f = fopen((std::string(dir) + "/" + name).c_str(), "wb")) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
    };
    for (const auto& st : b.states) {
        const gx::VitaKey k = gx::make_vita_key(st);
        if (!seen.insert(k).second) continue;
        put("f" + std::to_string(seen.size()) + ".cg", gx::gen_vita_fs(k));
        if (!vs[k.ntex][k.fog != 0]) {
            vs[k.ntex][k.fog != 0] = true;
            put("v" + std::to_string(k.ntex) + (k.fog ? "fog" : "") + ".cg", gx::gen_vita_vs(k.ntex, k.fog != 0));
        }
    }
}
static const bool g_installed = [] { if (getenv("GCN_SHADER_DUMP")) g_batch_hook = dump_vita_shaders; return true; }();
