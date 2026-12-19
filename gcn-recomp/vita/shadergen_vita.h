#pragma once
#include "gx/render.h"
#include <cstring>
#include <string>

namespace gx {

// What a pixel shader's source depends on, and nothing else: anything here that the
// generator does not read would build the same program twice.
struct VitaKey {
    uint32_t nstages, nind, ntex;
    uint32_t order[16], cenv[16], aenv[16], ind[16];
    uint32_t swap[8];
    uint32_t iref, alpha, fog, pal;
    bool operator==(const VitaKey& o) const { return memcmp(this, &o, sizeof *this) == 0; }
};
struct VitaKeyHash {
    size_t operator()(const VitaKey& k) const {
        const uint32_t* p = (const uint32_t*)&k;
        uint32_t h = 2166136261u;
        for (size_t i = 0; i < sizeof k / 4; i++) { h = (h ^ p[i]) * 16777619u; h ^= h >> 15; }
        return h;
    }
};

VitaKey make_vita_key(const PixelState& st);
std::string gen_vita_vs(uint32_t ntex, bool fog);
std::string gen_vita_fs(const VitaKey& k);

}  // namespace gx
