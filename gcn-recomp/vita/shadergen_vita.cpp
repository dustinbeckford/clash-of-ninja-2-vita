// GX pixel pipeline (TEV) to Cg for the Vita's shader compiler.
//
// The desktop generator (runtime/gx/shadergen.cpp) works in integers, as the hardware does.
// The Vita's GPU does integer arithmetic slowly, so this one works in floats on a 0..1
// scale and simplifies every stage whose inputs are constants as the source is written.
// What that gives up is the last bit of a blend; comparisons, where a bit matters, round
// to the 8-bit value first.
#include "shadergen_vita.h"
#include <cstdio>
#include <cstring>

namespace gx {

VitaKey make_vita_key(const PixelState& st) {
    VitaKey k;
    memset(&k, 0, sizeof k);
    const uint32_t* bp = st.bp;
    k.nstages = ((bp[0] >> 10) & 15) + 1;
    k.nind = (bp[0] >> 16) & 7;
    k.ntex = draw_ntex(st);
    for (uint32_t s = 0; s < k.nstages; s++) {
        k.order[s] = (bp[0x28 + s / 2] >> ((s & 1) * 12)) & 0x3FF;
        k.cenv[s] = bp[0xC0 + 2 * s] & 0xFFFFFF;
        k.aenv[s] = bp[0xC1 + 2 * s] & 0xFFFFFF;
        const uint32_t ind = bp[0x10 + s], bt = ind & 3, bs = (ind >> 7) & 3, mid = (ind >> 9) & 15;
        uint32_t keep = (7u << 13) | (7u << 16) | (1u << 20);
        if (bt < k.nind && (mid || bs)) keep |= 0x1FFF;
        k.ind[s] = ind & keep;
        for (uint32_t t : {k.aenv[s] & 3, (k.aenv[s] >> 2) & 3}) {
            k.swap[2 * t] = bp[0xF6 + 2 * t] & 15;
            k.swap[2 * t + 1] = bp[0xF6 + 2 * t + 1] & 15;
        }
    }
    k.iref = k.nind ? bp[0x27] & ((1u << (6 * k.nind)) - 1) : 0;
    k.alpha = (bp[0xF3] >> 16) & 0xFF;
    const uint32_t f0 = k.alpha & 7, f1 = (k.alpha >> 3) & 7, logic = (k.alpha >> 6) & 3;
    if ((logic == 0 && f0 == 7 && f1 == 7) || (logic == 1 && (f0 == 7 || f1 == 7))) k.alpha = 0x3F;
    const uint32_t fsel = (bp[0xF1] >> 21) & 7;
    if (fsel >= 2) k.fog = fsel | (((bp[0xF1] >> 20) & 1) << 3);
    for (int m = 0; m < 8; m++)
        if (st.tex_is_efb[m] && st.tex_pal[m]) k.pal |= 1u << (st.tex_pal_bits[m] == 8 ? 8 + m : m);
    return k;
}

std::string gen_vita_vs(uint32_t ntex, bool fog) {
    std::string s = "void main(float3 a_pos, float4 a_col0, float4 a_col1,\n";
    char b[160];
    for (uint32_t i = 0; i < ntex; i++) { snprintf(b, sizeof b, " float3 a_tex%u,\n", i); s += b; }
    s += " uniform float4 u_row[4],\n uniform float u_psize,\n";
    for (uint32_t i = 0; i < ntex; i++) { snprintf(b, sizeof b, " float3 out v_tex%u : TEXCOORD%u,\n", i, i); s += b; }
    if (fog) s += " float2 out v_fog : TEXCOORD9,\n";
    s += " float4 out v_col0 : COLOR0,\n float4 out v_col1 : COLOR1,\n float out o_ps : PSIZE,\n float4 out o_pos : POSITION) {\n"
         " float4 p = float4(a_pos, 1.0);\n"
         " o_pos = float4(dot(u_row[0], p), dot(u_row[1], p), dot(u_row[2], p), dot(u_row[3], p));\n"
         " o_ps = u_psize; v_col0 = a_col0; v_col1 = a_col1;\n";
    for (uint32_t i = 0; i < ntex; i++) { snprintf(b, sizeof b, " v_tex%u = a_tex%u;\n", i, i); s += b; }
    if (fog) s += " v_fog = float2(0.5 * o_pos.z + 0.5 * o_pos.w, o_pos.w);\n";
    return s + "}\n";
}

static std::string swz(const VitaKey& k, uint32_t t) {
    static const char* c = "rgba";
    return {c[k.swap[2 * t] & 3], c[(k.swap[2 * t] >> 2) & 3], c[k.swap[2 * t + 1] & 3], c[(k.swap[2 * t + 1] >> 2) & 3]};
}

namespace {
// A combiner input: its source text, and what is known of it when the shader is written.
struct In { std::string s; bool zero = false, one = false; };
const char* kReg[4] = {"prev", "c0", "c1", "c2"};

struct Gen {
    // Whether a register may hold a value outside 0..1 (11-bit signed): only then does
    // reading it as an 8-bit input need the wrap.
    bool wide_c[4] = {true, true, true, true}, wide_a[4] = {true, true, true, true};

    In color(uint32_t sel, bool wrap) const {
        if (sel < 8) {
            const uint32_t r = sel >> 1;
            const bool al = sel & 1;
            std::string v = std::string(kReg[r]) + (al ? ".aaa" : ".rgb");
            if (wrap && (al ? wide_a[r] : wide_c[r])) v = "wrap3(" + v + ")";
            return {v};
        }
        switch (sel) {
        case 8: return {"tex.rgb"};
        case 9: return {"tex.aaa"};
        case 10: return {"ras.rgb"};
        case 11: return {"ras.aaa"};
        case 12: return {"float3(1.0,1.0,1.0)", false, true};
        case 13: return {"float3(0.50196,0.50196,0.50196)"};
        case 14: return {"konst.rgb"};
        default: return {"float3(0.0,0.0,0.0)", true};
        }
    }
    In alpha(uint32_t sel, bool wrap) const {
        if (sel < 4) {
            std::string v = std::string(kReg[sel]) + ".a";
            if (wrap && wide_a[sel]) v = "wrap1(" + v + ")";
            return {v};
        }
        if (sel == 4) return {"tex.a"};
        if (sel == 5) return {"ras.a"};
        if (sel == 6) return {"konst.a"};
        return {"0.0", true};
    }
};

// a*(1-c) + b*c, with what is constant folded away. Empty when it is zero.
std::string mix_expr(const In& a, const In& b, const In& c) {
    if (c.zero || a.s == b.s) return a.zero ? "" : a.s;
    if (c.one) return b.zero ? "" : b.s;
    if (a.zero && b.zero) return "";
    if (a.zero) return b.one ? c.s : "(" + b.s + " * " + c.s + ")";
    if (b.zero) return a.one ? "(1.0 - " + c.s + ")" : "(" + a.s + " * (1.0 - " + c.s + "))";
    return "lerp(" + a.s + ", " + b.s + ", " + c.s + ")";
}

std::string combine(const In& a, const In& b, const In& c, const In& d, uint32_t bias, uint32_t op, uint32_t scale,
                    const char* zero) {
    const std::string m = mix_expr(a, b, c);
    std::string e;
    if (d.zero && m.empty()) e = zero;
    else if (m.empty()) e = d.s;
    else if (d.zero) e = op ? "-" + m : m;
    else e = d.s + (op ? " - " : " + ") + m;
    if (bias == 1) e += " + 0.50196";
    else if (bias == 2) e += " - 0.50196";
    if (scale) e = "(" + e + ")" + (scale == 1 ? " * 2.0" : scale == 2 ? " * 4.0" : " * 0.5");
    return e;
}

const char* kCmp[8] = {"false", "(%s < %s)", "(%s == %s)", "(%s <= %s)", "(%s > %s)", "(%s != %s)", "(%s >= %s)", "true"};
}  // namespace

std::string gen_vita_fs(const VitaKey& k) {
    std::string s;
    char buf[640];
    auto W = [&](const char* f, auto... a) {
        if constexpr (sizeof...(a) == 0) s += f;
        else { snprintf(buf, sizeof buf, f, a...); s += buf; }
    };
    uint32_t maps = 0;
    for (uint32_t i = 0; i < k.nstages; i++) if (k.order[i] & 0x40) maps |= 1u << (k.order[i] & 7);
    for (uint32_t i = 0; i < k.nind; i++) maps |= 1u << ((k.iref >> (6 * i)) & 7);

    s += "#define r8(x) floor((x) * 255.0 + 0.5)\n"
         "float3 wrap3(float3 x) { return x - floor(x * 0.99609375 + 0.001) * 1.00392157; }\n"
         "float wrap1(float x) { return x - floor(x * 0.99609375 + 0.001) * 1.00392157; }\n"
         "float4 main(\n";
    for (uint32_t i = 0; i < k.ntex; i++) W(" float3 v_tex%u : TEXCOORD%u,\n", i, i);
    if (k.fog) s += " float2 v_fog : TEXCOORD9,\n uniform float4 u_fog,\n uniform float3 u_fogcolor,\n";
    for (int m = 0; m < 8; m++) {
        if (!((maps >> m) & 1)) continue;
        W(" uniform sampler2D u_tex%d,\n", m);
        if (((k.pal >> m) | (k.pal >> (8 + m))) & 1) W(" uniform sampler2D u_pal%d,\n", m);
    }
    if (k.nind) s += " uniform float3 u_indmtx[6],\n uniform float4 u_indscale,\n uniform float2 u_indcs[4],\n";
    s += " uniform float2 u_texsize[8],\n uniform float4 u_reg[4],\n uniform float4 u_konst[16],\n uniform float2 u_aref,\n"
         " float4 v_col0 : COLOR0,\n float4 v_col1 : COLOR1) : COLOR {\n"
         " float4 prev = u_reg[0], c0 = u_reg[1], c1 = u_reg[2], c2 = u_reg[3];\n"
         " float4 tex, ras, konst; float bump = 0.0; float2 tc, tcp = float2(0.0, 0.0);\n";
    for (uint32_t i = 0; i < 8; i++) {
        if (i < k.ntex) W(" float2 uv%u = v_tex%u.xy / v_tex%u.z;\n", i, i, i);
        else W(" float2 uv%u = float2(0.0, 0.0);\n", i);
    }
    for (uint32_t i = 0; i < k.nind; i++) {
        const uint32_t map = (k.iref >> (6 * i)) & 7, coord = (k.iref >> (6 * i + 3)) & 7;
        W(" float4 ind%u = r8(tex2D(u_tex%u, uv%u * u_indcs[%u]));\n", i, map, coord, i);
    }
    Gen g;
    for (uint32_t st = 0; st < k.nstages; st++) {
        const uint32_t order = k.order[st], map = order & 7, coord = (order >> 3) & 7, chan = (order >> 7) & 7;
        const uint32_t ind = k.ind[st], bt = ind & 3, fmt = (ind >> 2) & 3, bias = (ind >> 4) & 7, bs = (ind >> 7) & 3;
        const uint32_t mid = (ind >> 9) & 15, sw = (ind >> 13) & 7, tw = (ind >> 16) & 7;
        const bool fb = (ind >> 20) & 1, tex_en = (order >> 6) & 1;
        const bool warped = bt < k.nind && (mid || bs);
        const bool moved = warped || sw || tw || fb;
        if (moved || k.nind) {
            // The coordinate in texels, as the indirect unit works on it.
            W(" tc = uv%u * u_texsize[%u];\n", coord, map);
            if (warped) {
                static const float div[4] = {256, 32, 16, 8};
                W(" float3 ic%u = fmod(ind%u.abg, %.1f);\n", st, bt, div[fmt]);
                if (bs) {
                    static const char* ch[4] = {"", "a", "b", "g"};
                    static const float step[4] = {8, 32, 16, 8};
                    W(" bump = floor(ind%u.%s / %.1f) * %.1f / 255.0;\n", bt, ch[bs], step[fmt], step[fmt]);
                }
                const float b = fmt == 0 ? -128.0f : 1.0f;
                if (bias) W(" ic%u += float3(%.1f, %.1f, %.1f);\n", st, bias & 1 ? b : 0.0f, bias & 2 ? b : 0.0f, bias & 4 ? b : 0.0f);
            }
            static const float wrapsz[8] = {0, 256, 128, 64, 32, 16, 0, 0};
            static const char axis[2] = {'x', 'y'};
            // The dynamic matrices scale the coordinate from before the wrap.
            if (warped && mid >= 5) W(" float2 raw%u = tc;\n", st);
            for (int a = 0; a < 2; a++) {
                const uint32_t w = a ? tw : sw;
                if (w >= 6) W(" tc.%c = 0.0;\n", axis[a]);
                else if (w) W(" tc.%c -= floor(tc.%c / %.1f) * %.1f;\n", axis[a], axis[a], wrapsz[w], wrapsz[w]);
            }
            if (warped) {
                if (mid >= 1 && mid <= 3)
                    W(" tc += float2(dot(u_indmtx[%u], ic%u), dot(u_indmtx[%u], ic%u)) * u_indscale.%c;\n", 2 * (mid - 1), st,
                      2 * (mid - 1) + 1, st, "xyz"[mid - 1]);
                else if (mid >= 5 && mid <= 7) W(" tc += raw%u * ic%u.x * u_indscale.%c * 4.0;\n", st, st, "xyz"[mid - 5]);
                else if (mid >= 9 && mid <= 11) W(" tc += raw%u * ic%u.y * u_indscale.%c * 4.0;\n", st, st, "xyz"[mid - 9]);
            }
            if (fb) s += " tc += tcp;\n";
            s += " tcp = tc;\n";
        }
        if (tex_en) {
            const std::string sz = swz(k, (k.aenv[st] >> 2) & 3);
            if (moved) W(" tex = tex2D(u_tex%u, tc / u_texsize[%u]);\n", map, map);
            else W(" tex = tex2D(u_tex%u, uv%u);\n", map, coord);
            const bool p4 = (k.pal >> map) & 1, p8 = (k.pal >> (8 + map)) & 1;
            if (p4 || p8)
                W(" tex = tex2D(u_pal%u, float2((floor(tex.r * %.1f + 0.5) + 0.5) / %.1f, 0.5));\n", map, p8 ? 255.0 : 15.0,
                  p8 ? 256.0 : 16.0);
            if (sz != "rgba") W(" tex = tex.%s;\n", sz.c_str());
        } else {
            s += " tex = float4(1.0, 1.0, 1.0, 1.0);\n";
        }
        const std::string rz = swz(k, k.aenv[st] & 3);
        if (chan == 0 || chan == 1) W(" ras = v_col%u.%s;\n", chan, rz.c_str());
        else if (chan == 5 || chan == 6) s += " ras = float4(bump, bump, bump, bump);\n";
        else s += " ras = float4(0.0, 0.0, 0.0, 0.0);\n";
        W(" konst = u_konst[%u];\n", st);

        const uint32_t ce = k.cenv[st], ae = k.aenv[st];
        const uint32_t cb = (ce >> 16) & 3, cop = (ce >> 18) & 1, ccl = (ce >> 19) & 1, csc = (ce >> 20) & 3, cd = (ce >> 22) & 3;
        const uint32_t ab = (ae >> 16) & 3, aop = (ae >> 18) & 1, acl = (ae >> 19) & 1, asc = (ae >> 20) & 3, ad = (ae >> 22) & 3;
        const In ca = g.color((ce >> 12) & 15, true), cbb = g.color((ce >> 8) & 15, true), cc = g.color((ce >> 4) & 15, true),
                 cdd = g.color(ce & 15, false);
        const In aa = g.alpha((ae >> 13) & 7, true), abb = g.alpha((ae >> 10) & 7, true), ac = g.alpha((ae >> 7) & 7, true),
                 add = g.alpha((ae >> 4) & 7, false);
        // Both combiners read the registers as they stood before the stage.
        auto wide = [&](uint32_t mode, bool comp_alpha) {
            static const char* w[3] = {"dot(r8(%s), float3(1.0,0.0,0.0))", "dot(r8(%s), float3(1.0,256.0,0.0))",
                                       "dot(r8(%s), float3(1.0,256.0,65536.0))"};
            char x[200], y[200];
            snprintf(x, sizeof x, w[mode], ca.s.c_str());
            snprintf(y, sizeof y, w[mode], cbb.s.c_str());
            (void)comp_alpha;
            return std::pair<std::string, std::string>(x, y);
        };
        std::string ce_s, ae_s;
        if (cb != 3) {
            ce_s = combine(ca, cbb, cc, cdd, cb, cop, csc, "float3(0.0,0.0,0.0)");
        } else if (csc < 3) {
            auto [x, y] = wide(csc, false);
            ce_s = cdd.s + " + ((" + x + (cop ? " == " : " > ") + y + ") ? " + cc.s + " : float3(0.0,0.0,0.0))";
        } else {
            ce_s = cdd.s + " + " + cc.s + (cop ? " * (1.0 - saturate(abs(r8(" + ca.s + ") - r8(" + cbb.s + "))))"
                                               : " * saturate(r8(" + ca.s + ") - r8(" + cbb.s + "))");
        }
        if (ab != 3) {
            ae_s = combine(aa, abb, ac, add, ab, aop, asc, "0.0");
        } else if (asc < 3) {
            auto [x, y] = wide(asc, true);
            ae_s = add.s + " + ((" + x + (aop ? " == " : " > ") + y + ") ? " + ac.s + " : 0.0)";
        } else {
            ae_s = add.s + " + ((r8(" + aa.s + ")" + (aop ? " == " : " > ") + "r8(" + abb.s + ")) ? " + ac.s + " : 0.0)";
        }
        s += " {\n  float3 cr = " + ce_s + ";\n  float ar = " + ae_s + ";\n";
        s += std::string("  ") + kReg[cd] + ".rgb = " + (ccl ? "saturate(cr)" : "clamp(cr, -4.0157, 4.0118)") + ";\n";
        s += std::string("  ") + kReg[ad] + ".a = " + (acl ? "saturate(ar)" : "clamp(ar, -4.0157, 4.0118)") + ";\n }\n";
        g.wide_c[cd] = !ccl;
        g.wide_a[ad] = !acl;
    }
    // The pixel is what the last stage wrote, whichever register that is.
    const uint32_t last_c = (k.cenv[k.nstages - 1] >> 22) & 3, last_a = (k.aenv[k.nstages - 1] >> 22) & 3;
    if (last_c) W(" prev.rgb = %s.rgb;\n", kReg[last_c]), g.wide_c[0] = g.wide_c[last_c];
    if (last_a) W(" prev.a = %s.a;\n", kReg[last_a]), g.wide_a[0] = g.wide_a[last_a];
    if (g.wide_c[0]) s += " prev.rgb = wrap3(prev.rgb);\n";
    if (g.wide_a[0]) s += " prev.a = wrap1(prev.a);\n";
    if (k.alpha != 0x3F) {
        static const char* lop[4] = {"&&", "||", "!=", "=="};
        char t0[64], t1[64];
        snprintf(t0, sizeof t0, kCmp[k.alpha & 7], "at", "u_aref.x");
        snprintf(t1, sizeof t1, kCmp[(k.alpha >> 3) & 7], "at", "u_aref.y");
        W(" float at = r8(prev.a);\n if (!(%s %s %s)) discard;\n", t0, lop[(k.alpha >> 6) & 3], t1);
    }
    if (k.fog) {
        s += " float zs = saturate(v_fog.x / v_fog.y);\n";
        // u_fog: A (already scaled for the projection), C, B, 1 / 2^shift in 24-bit depth.
        s += k.fog & 8 ? " float f = saturate(u_fog.x * zs - u_fog.y);\n"
                       : " float f = saturate(u_fog.x / (u_fog.z - zs * u_fog.w) - u_fog.y);\n";
        switch (k.fog & 7) {
        case 4: s += " f = 1.0 - exp2(-8.0 * f);\n"; break;
        case 5: s += " f = 1.0 - exp2(-8.0 * f * f);\n"; break;
        case 6: s += " f = exp2(-8.0 * (1.0 - f));\n"; break;
        case 7: s += " f = exp2(-8.0 * (1.0 - f) * (1.0 - f));\n"; break;
        }
        s += " prev.rgb = lerp(prev.rgb, u_fogcolor, f);\n";
    }
    return s + " return prev;\n}\n";
}

}  // namespace gx
