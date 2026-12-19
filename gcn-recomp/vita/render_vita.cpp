// The GX renderer for the PS Vita, on vitaGL with Cg shaders. It takes the same batches as
// runtime/gx/render_gl.cpp and leaves out everything that file does for headsets.
//
// Known gaps, each logged once when a game reaches it: copies of the depth buffer, Z
// textures, Z freeze, logic ops, a constant destination alpha under a blend that reads the
// source's, and writing copies back to RAM.
#include "render_vita.h"
#include "shadergen_vita.h"
#include "runtime.h"
#include <vitaGL.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>

namespace gx {

static constexpr int EFB_W = 640, EFB_H = 528;
static constexpr int SCREEN_W = 960, SCREEN_H = 544;

static uint32_t g_present_count;
uint32_t present_count() { return g_present_count; }
static VitaRenderStats g_stats;
VitaRenderStats render_vita_take_stats() { VitaRenderStats s = g_stats; g_stats = {}; return s; }

static void once(uint32_t bit, const char* what) {
    static uint32_t seen;
    if (seen & (1u << bit)) return;
    seen |= 1u << bit;
    fprintf(stderr, "[vita-gx] not supported yet: %s\n", what);
}

// ---- programs ----
struct Program {
    GLuint id = 0;
    GLint row, psize, fog, fogcolor, indmtx, indscale, indcs, texsize, reg, konst, aref;
};
static std::unordered_map<VitaKey, Program, VitaKeyHash> g_programs;
static GLuint g_vs[9][2];

static GLuint compile(GLenum type, const std::string& src) {
    GLuint s = glCreateShader(type);
    const char* p = src.c_str();
    const GLint n = (GLint)src.size();
    glShaderSource(s, 1, &p, &n);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = {};
        glGetShaderInfoLog(s, sizeof log - 1, nullptr, log);
        fprintf(stderr, "[vita-gx] shader failed to compile:\n%s\n--- source ---\n%s\n", log, src.c_str());
        fflush(stderr);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link(GLuint vs, GLuint fs, uint32_t ntex) {
    if (!vs || !fs) return 0;
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "a_pos");
    glBindAttribLocation(p, 1, "a_col0");
    glBindAttribLocation(p, 2, "a_col1");
    for (uint32_t i = 0; i < ntex; i++) {
        char n[16];
        snprintf(n, sizeof n, "a_tex%u", i);
        glBindAttribLocation(p, 3 + i, n);
    }
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { fprintf(stderr, "[vita-gx] a program failed to link\n"); glDeleteProgram(p); return 0; }
    return p;
}

static const Program& get_program(const VitaKey& k) {
    auto it = g_programs.find(k);
    if (it != g_programs.end()) return it->second;
    const uint64_t t0 = host_ns();
    const bool fog = k.fog != 0;
    GLuint& vs = g_vs[k.ntex][fog];
    if (!vs) vs = compile(GL_VERTEX_SHADER, gen_vita_vs(k.ntex, fog));
    GLuint fs = compile(GL_FRAGMENT_SHADER, gen_vita_fs(k));
    Program p;
    p.id = link(vs, fs, k.ntex);
    if (p.id) {
        auto u = [&](const char* n) { return glGetUniformLocation(p.id, n); };
        p.row = u("u_row"); p.psize = u("u_psize"); p.fog = u("u_fog"); p.fogcolor = u("u_fogcolor");
        p.indmtx = u("u_indmtx"); p.indscale = u("u_indscale"); p.indcs = u("u_indcs"); p.texsize = u("u_texsize");
        p.reg = u("u_reg"); p.konst = u("u_konst"); p.aref = u("u_aref");
        glUseProgram(p.id);
        for (int m = 0; m < 8; m++) {
            char n[8];
            snprintf(n, sizeof n, "u_tex%d", m);
            GLint l = u(n);
            if (l != -1) glUniform1i(l, m);
            snprintf(n, sizeof n, "u_pal%d", m);
            l = u(n);
            if (l != -1) glUniform1i(l, 8 + m);
        }
    }
    g_stats.programs++;
    g_stats.compile_ms += (host_ns() - t0) / 1e6;
    return g_programs.emplace(k, p).first->second;
}

// ---- the EFB and full-screen passes ----
static GLuint g_efb_fbo, g_efb_color, g_efb_depth, g_copy_fbo, g_quad_vbo;
static GLuint g_copy_prog, g_blit_prog;
static GLint g_copy_rect, g_copy_mode, g_blit_rect;
static GLuint g_vbo[3], g_ebo[3];
static int g_ring;

static const char* kQuadVS =
    "void main(float2 a_pos, uniform float4 u_rect, float2 out v_uv : TEXCOORD0, float4 out o_pos : POSITION) {\n"
    " v_uv = lerp(u_rect.xy, u_rect.zw, a_pos); o_pos = float4(a_pos * 2.0 - 1.0, 0.0, 1.0); }\n";
static const char* kBlitFS =
    "float4 main(float2 v_uv : TEXCOORD0, uniform sampler2D u_src) : COLOR { return float4(tex2D(u_src, v_uv).rgb, 1.0); }\n";
// u_mode picks the copy format: a row of weights per output component, the offset, and the
// number of steps to truncate to (0: none).
static const char* kCopyFS =
    "float4 main(float2 v_uv : TEXCOORD0, uniform sampler2D u_src, uniform float4 u_mode[6]) : COLOR {\n"
    " float4 c = tex2D(u_src, v_uv);\n"
    " float4 o = float4(dot(u_mode[0], c), dot(u_mode[1], c), dot(u_mode[2], c), dot(u_mode[3], c)) + u_mode[4];\n"
    " float4 q = floor(o * u_mode[5].x + u_mode[5].y) * u_mode[5].z;\n"
    " return saturate(lerp(o, q, u_mode[5].w)); }\n";

static void copy_mode(uint32_t format, float m[24]) {
    memset(m, 0, 24 * sizeof(float));
    const uint32_t fmt = format & 15;
    const bool intensity = format & 16;
    auto all = [&](int from, int to, int src) { for (int i = from; i < to; i++) m[i * 4 + src] = 1.0f; };
    if (intensity) {
        const int n = fmt <= 1 ? 4 : 3;   // I4 and I8 read back in all four components
        for (int i = 0; i < n; i++) { m[i * 4] = 0.257f; m[i * 4 + 1] = 0.504f; m[i * 4 + 2] = 0.098f; m[16 + i] = 16.0f / 255.0f; }
        if (n == 3) m[15] = 1.0f;
        if (fmt == 0) { m[20] = 255.0f / 16.0f; m[21] = 0.5f / 16.0f; m[22] = 1.0f / 15.0f; m[23] = 1.0f; }
        return;
    }
    switch (fmt) {
    case 0: all(0, 4, 0); m[20] = 15.0f; m[21] = 0.5f; m[22] = 1.0f / 15.0f; m[23] = 1.0f; break;
    case 1: case 8: all(0, 4, 0); break;
    case 7: all(0, 4, 3); break;
    case 9: all(0, 4, 1); break;
    case 10: all(0, 4, 2); break;
    case 11: all(0, 3, 1); m[12] = 1.0f; break;
    case 12: all(0, 3, 2); m[13] = 1.0f; break;
    default: m[0] = m[5] = m[10] = 1.0f; if (fmt == 4) m[19] = 1.0f; else m[15] = 1.0f; break;
    }
}

void render_vita_init() {
    glGenTextures(1, &g_efb_color);
    glBindTexture(GL_TEXTURE_2D, g_efb_color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, EFB_W, EFB_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &g_efb_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_efb_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_efb_color, 0);
    glGenRenderbuffers(1, &g_efb_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, g_efb_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, EFB_W, EFB_H);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_efb_depth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fatal("the frame buffer could not be made");
    glClearColor(0, 0, 0, 1);
    glClearDepthf(1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glGenFramebuffers(1, &g_copy_fbo);

    static const float quad[8] = {0, 0, 1, 0, 0, 1, 1, 1};
    glGenBuffers(1, &g_quad_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_quad_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glGenBuffers(3, g_vbo);
    glGenBuffers(3, g_ebo);

    const GLuint vs = compile(GL_VERTEX_SHADER, kQuadVS);
    g_copy_prog = link(vs, compile(GL_FRAGMENT_SHADER, kCopyFS), 0);
    g_blit_prog = link(vs, compile(GL_FRAGMENT_SHADER, kBlitFS), 0);
    if (!g_copy_prog || !g_blit_prog)
        fatal("the shader compiler does not work; is ur0:data/libshacccg.suprx installed?");
    g_copy_rect = glGetUniformLocation(g_copy_prog, "u_rect");
    g_copy_mode = glGetUniformLocation(g_copy_prog, "u_mode");
    g_blit_rect = glGetUniformLocation(g_blit_prog, "u_rect");
}

static void draw_quad() {
    for (int i = 1; i < 11; i++) glDisableVertexAttribArray(i);
    glBindBuffer(GL_ARRAY_BUFFER, g_quad_vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, nullptr);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void plain_state() {
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDepthMask(GL_FALSE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

// ---- textures ----
struct GlTex { GLuint tex; uint32_t w, h, levels; bool efb; };
static std::unordered_map<uint32_t, GlTex> g_textures;
static std::vector<uint32_t> g_dead;

static void upload_texture(const TexData& t) {
    GlTex g{0, t.width, t.height, (uint32_t)t.levels.size(), false};
    glGenTextures(1, &g.tex);
    glBindTexture(GL_TEXTURE_2D, g.tex);
    uint32_t w = t.width, h = t.height;
    for (size_t l = 0; l < t.levels.size(); l++) {
        glTexImage2D(GL_TEXTURE_2D, (GLint)l, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, t.levels[l].data());
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    auto old = g_textures.find(t.id);
    if (old != g_textures.end()) glDeleteTextures(1, &old->second.tex);
    g_textures[t.id] = g;
    g_stats.textures++;
}

static void drop_textures(const Batch& b) {
    // A batch late: what it names may still be on the GPU.
    for (uint32_t id : g_dead) {
        auto it = g_textures.find(id);
        if (it == g_textures.end()) continue;
        glDeleteTextures(1, &it->second.tex);
        g_textures.erase(it);
    }
    g_dead = b.dead_textures;
}

static std::unordered_map<uint32_t, GLuint> g_samplers;
static GLuint get_sampler(uint32_t mode0, uint32_t levels) {
    const uint32_t key = (mode0 & 0xFF) | (levels > 1 ? 0x100 : 0);
    auto it = g_samplers.find(key);
    if (it != g_samplers.end()) return it->second;
    GLuint s;
    glGenSamplers(1, &s);
    static const GLenum wrap[4] = {GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT, GL_REPEAT};
    glSamplerParameteri(s, GL_TEXTURE_WRAP_S, wrap[mode0 & 3]);
    glSamplerParameteri(s, GL_TEXTURE_WRAP_T, wrap[(mode0 >> 2) & 3]);
    const uint32_t minf = (mode0 >> 5) & 7, mip = minf & 3;
    const bool lin = minf & 4;
    glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, (mode0 >> 4) & 1 ? GL_LINEAR : GL_NEAREST);
    glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER,
                        !mip || levels <= 1 ? (lin ? GL_LINEAR : GL_NEAREST)
                        : mip == 1 ? (lin ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST)
                                   : (lin ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR));
    return g_samplers[key] = s;
}

// ---- state ----
static inline int sx11(uint32_t v) { return (int)(v << 21) >> 21; }
static float fog_float(uint32_t v) {
    const uint32_t bits = (((v >> 19) & 1) << 31) | (((v >> 11) & 0xFF) << 23) | ((v & 0x7FF) << 12);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

static bool g_bound_valid;             // false after a pass that bound its own things
static uint32_t g_bound_tex[16];
static GLuint g_bound_samp[16];
static void bind_tex(int unit, uint32_t id, const GlTex* t, GLuint sampler) {
    if (g_bound_valid && g_bound_tex[unit] == id && g_bound_samp[unit] == sampler) return;
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, t ? t->tex : 0);
    glBindSampler(unit, sampler);
    g_bound_tex[unit] = id;
    g_bound_samp[unit] = sampler;
}

static void stage_konsts(const uint32_t* bp, const float konst[16], float out[64]) {
    static const float frac[8] = {1.0f, 223 / 255.0f, 191 / 255.0f, 159 / 255.0f, 128 / 255.0f, 96 / 255.0f, 64 / 255.0f, 32 / 255.0f};
    for (uint32_t st = 0; st < 16; st++) {
        const uint32_t ks = bp[0xF6 + st / 2] >> (10 * (st & 1));
        const uint32_t kc = (ks >> 4) & 31, ka = (ks >> 9) & 31;
        float* o = out + 4 * st;
        if (kc >= 12 && kc <= 15) memcpy(o, konst + 4 * (kc - 12), 12);
        else o[0] = o[1] = o[2] = kc < 8 ? frac[kc] : kc >= 16 ? konst[4 * ((kc - 16) & 3) + ((kc - 16) >> 2)] : 1.0f;
        o[3] = ka < 8 ? frac[ka] : ka >= 16 ? konst[4 * ((ka - 16) & 3) + ((ka - 16) >> 2)] : 1.0f;
    }
}

static bool apply_state(const PixelState& st, int prim) {
    const uint32_t* bp = st.bp;
    const VitaKey key = make_vita_key(st);
    const Program& pr = get_program(key);
    if (!pr.id) return false;
    if ((bp[0xF5] >> 2) & 3) once(0, "a Z texture");
    if ((bp[0] >> 19) & 1) once(1, "Z freeze");
    glUseProgram(pr.id);

    // The game's projection and viewport as one matrix, by rows.
    const float* p = st.proj;
    const bool persp = (int)p[6] == 0;
    float P[4][4] = {};
    if (persp) {
        P[0][0] = p[0]; P[0][2] = p[1]; P[1][1] = p[2]; P[1][2] = p[3]; P[2][2] = p[4]; P[2][3] = p[5]; P[3][2] = -1.0f;
    } else {
        P[0][0] = p[0]; P[0][3] = p[1]; P[1][1] = p[2]; P[1][3] = p[3]; P[2][2] = p[4]; P[2][3] = p[5]; P[3][3] = 1.0f;
    }
    const int xoff = (int)(bp[0x59] & 0x3FF) * 2, yoff = (int)((bp[0x59] >> 10) & 0x3FF) * 2;
    const float* vp = st.viewport;
    const float ax = 2.0f * (vp[3] - xoff) / EFB_W - 1.0f, sx = 2.0f * vp[0] / EFB_W;
    const float ay = 2.0f * (vp[4] - yoff) / EFB_H - 1.0f, sy = 2.0f * vp[1] / EFB_H;
    const float az = 2.0f * std::min(vp[5], 16777215.0f) / 16777215.0f - 1.0f, sz = 2.0f * vp[2] / 16777215.0f;
    float row[16];
    for (int c = 0; c < 4; c++) {
        row[c] = ax * P[3][c] + sx * P[0][c];
        row[4 + c] = -(ay * P[3][c] + sy * P[1][c]);
        row[8 + c] = az * P[3][c] + sz * P[2][c];
        row[12 + c] = P[3][c];
    }
    glUniform4fv(pr.row, 4, row);
    if (pr.psize != -1) glUniform1f(pr.psize, std::max(1.0f, ((bp[0x22] >> 8) & 0xFF) / 6.0f));

    float regs[16], kon[16], ks[64];
    for (int r = 0; r < 4; r++) {
        const uint32_t ra = st.tev_reg[r][0], bg = st.tev_reg[r][1], ka = st.tev_konst[r][0], kb = st.tev_konst[r][1];
        regs[r * 4] = sx11(ra) / 255.0f; regs[r * 4 + 3] = sx11(ra >> 12) / 255.0f;
        regs[r * 4 + 2] = sx11(bg) / 255.0f; regs[r * 4 + 1] = sx11(bg >> 12) / 255.0f;
        kon[r * 4] = (ka & 0xFF) / 255.0f; kon[r * 4 + 3] = ((ka >> 12) & 0xFF) / 255.0f;
        kon[r * 4 + 2] = (kb & 0xFF) / 255.0f; kon[r * 4 + 1] = ((kb >> 12) & 0xFF) / 255.0f;
    }
    if (pr.reg != -1) glUniform4fv(pr.reg, 4, regs);
    if (pr.konst != -1) { stage_konsts(bp, kon, ks); glUniform4fv(pr.konst, 16, ks); }
    if (pr.aref != -1) glUniform2f(pr.aref, (float)(bp[0xF3] & 0xFF), (float)((bp[0xF3] >> 8) & 0xFF));
    if (pr.fog != -1) {
        const float A = fog_float(bp[0xEE]);
        glUniform4f(pr.fog, key.fog & 8 ? A : A * 16777216.0f, fog_float(bp[0xF1]), (float)(bp[0xEF] & 0xFFFFFF),
                    16777215.0f / exp2f((float)(bp[0xF0] & 0x1F)));
        glUniform3f(pr.fogcolor, ((bp[0xF2] >> 16) & 0xFF) / 255.0f, ((bp[0xF2] >> 8) & 0xFF) / 255.0f, (bp[0xF2] & 0xFF) / 255.0f);
    }
    if (pr.indmtx != -1) {
        float im[18], isc[4] = {};
        for (int m = 0; m < 3; m++) {
            const uint32_t r0 = bp[6 + 3 * m], r1 = bp[7 + 3 * m], r2 = bp[8 + 3 * m];
            const uint32_t r[3] = {r0, r1, r2};
            for (int c = 0; c < 3; c++) { im[m * 6 + c] = sx11(r[c]); im[m * 6 + 3 + c] = sx11(r[c] >> 11); }
            isc[m] = exp2f((float)((int)(((r0 >> 22) & 3) | (((r1 >> 22) & 3) << 2) | (((r2 >> 22) & 3) << 4)) - 17)) / 1024.0f;
        }
        glUniform3fv(pr.indmtx, 6, im);
        if (pr.indscale != -1) glUniform4fv(pr.indscale, 1, isc);
    }
    if (pr.indcs != -1) {
        float ics[8];
        for (int i = 0; i < 4; i++) {
            const uint32_t ss = bp[0x25 + i / 2] >> ((i & 1) * 8);
            ics[i * 2] = 1.0f / (1u << (ss & 15));
            ics[i * 2 + 1] = 1.0f / (1u << ((ss >> 4) & 15));
        }
        glUniform2fv(pr.indcs, 4, ics);
    }

    uint32_t maps = 0;
    for (uint32_t s = 0; s < key.nstages; s++) if (key.order[s] & 0x40) maps |= 1u << (key.order[s] & 7);
    for (uint32_t i = 0; i < key.nind; i++) maps |= 1u << ((key.iref >> (6 * i)) & 7);
    float tsz[16];
    for (int m = 0; m < 8; m++) {
        tsz[m * 2] = tsz[m * 2 + 1] = 1.0f;
        if (!((maps >> m) & 1)) continue;
        const uint32_t base = m < 4 ? 0x80 + m : 0xA0 + (m - 4), img0 = bp[base + 8];
        tsz[m * 2] = (float)((img0 & 0x3FF) + 1);
        tsz[m * 2 + 1] = (float)(((img0 >> 10) & 0x3FF) + 1);
        auto it = g_textures.find(st.tex_id[m]);
        const GlTex* t = it == g_textures.end() ? nullptr : &it->second;
        bind_tex(m, t ? st.tex_id[m] : 0, t, t ? get_sampler(bp[base], t->levels) : 0);
        if (((key.pal >> m) | (key.pal >> (8 + m))) & 1) {
            auto pi = g_textures.find(st.tex_pal[m]);
            const GlTex* pt = pi == g_textures.end() ? nullptr : &pi->second;
            bind_tex(8 + m, pt ? st.tex_pal[m] : 0, pt, get_sampler(0, 1));
        }
    }
    g_bound_valid = true;
    if (pr.texsize != -1) glUniform2fv(pr.texsize, 8, tsz);

    static const GLenum src[8] = {GL_ZERO, GL_ONE, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
    static const GLenum dst[8] = {GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
    const uint32_t bm = bp[0x41];
    if ((bm >> 11) & 1) {
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
        glBlendFunc(GL_ONE, GL_ONE);
    } else if (bm & 1) {
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(src[(bm >> 8) & 7], dst[(bm >> 5) & 7]);
    } else {
        glDisable(GL_BLEND);
        if ((bm >> 1) & 1 && (bm >> 12) != 3) once(2, "a logic op");
    }
    const bool has_alpha = (bp[0x43] & 7) == 1;
    if (((bp[0x42] >> 8) & 1) && has_alpha && ((bm >> 4) & 1)) once(3, "a constant destination alpha");
    const GLboolean cw = (bm >> 3) & 1, aw = ((bm >> 4) & 1) && has_alpha;
    glColorMask(cw, cw, cw, aw);

    static const GLenum zf[8] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
    const uint32_t zm = bp[0x40];
    if (zm & 1) { glEnable(GL_DEPTH_TEST); glDepthFunc(zf[(zm >> 1) & 7]); }
    else glDisable(GL_DEPTH_TEST);
    glDepthMask((zm & 1) && ((zm >> 4) & 1));

    const uint32_t cull = prim == 0 ? (bp[0] >> 14) & 3 : 0;
    if (!cull) glDisable(GL_CULL_FACE);
    else {
        glEnable(GL_CULL_FACE);
        glCullFace(cull == 3 ? GL_FRONT_AND_BACK : cull == 2 ? GL_BACK : GL_FRONT);
    }
    const int x0 = std::clamp((int)(bp[0x20] >> 12 & 0x7FF) - xoff, 0, EFB_W), y0 = std::clamp((int)(bp[0x20] & 0x7FF) - yoff, 0, EFB_H);
    const int x1 = std::clamp((int)(bp[0x21] >> 12 & 0x7FF) - xoff + 1, x0, EFB_W), y1 = std::clamp((int)(bp[0x21] & 0x7FF) - yoff + 1, y0, EFB_H);
    if (x1 == x0 || y1 == y0) return false;
    glEnable(GL_SCISSOR_TEST);
    glScissor(x0, EFB_H - y1, x1 - x0, y1 - y0);
    return true;
}

static void bind_vertices(uint32_t ntex) {
    const GLsizei stride = (GLsizei)packed_stride(ntex);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo[g_ring]);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ebo[g_ring]);
    for (uint32_t i = 0; i < 11; i++) {
        if (i < 3 + ntex) glEnableVertexAttribArray(i);
        else glDisableVertexAttribArray(i);
    }
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (void*)0);
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, (void*)12);
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, (void*)16);
    for (uint32_t i = 0; i < ntex; i++) glVertexAttribPointer(3 + i, 3, GL_FLOAT, GL_FALSE, stride, (void*)(uintptr_t)(20 + 12 * i));
}

// ---- copies ----
static void source_rect(const EfbCopyCmd& c, bool top_first, float r[4]) {
    // The EFB's texture has its top line at t = 1.
    r[0] = (float)c.src_x / EFB_W;
    r[2] = (float)(c.src_x + c.src_w) / EFB_W;
    const float top = 1.0f - (float)c.src_y / EFB_H, bottom = 1.0f - (float)(c.src_y + c.src_h) / EFB_H;
    r[1] = top_first ? top : bottom;
    r[3] = top_first ? bottom : top;
}

static void do_efb_copy(const EfbCopyCmd& c) {
    if (c.depth) once(4, "a copy of the depth buffer (its colour is copied instead)");
    if (!c.to_xfb && c.tex_id) {
        plain_state();
        GlTex& t = g_textures[c.tex_id];
        if (!t.tex || !t.efb || t.w != c.dst_w || t.h != c.dst_h) {
            if (t.tex) glDeleteTextures(1, &t.tex);
            t = GlTex{0, c.dst_w, c.dst_h, 1, true};
            glGenTextures(1, &t.tex);
            glBindTexture(GL_TEXTURE_2D, t.tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, c.dst_w, c.dst_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, g_copy_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.tex, 0);
        glViewport(0, 0, c.dst_w, c.dst_h);
        glUseProgram(g_copy_prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_efb_color);
        glBindSampler(0, 0);
        float r[4], m[24];
        source_rect(c, true, r);
        copy_mode(c.format, m);
        glUniform4fv(g_copy_rect, 1, r);
        glUniform4fv(g_copy_mode, 6, m);
        draw_quad();
        g_bound_valid = false;
        g_stats.copies++;
        glBindFramebuffer(GL_FRAMEBUFFER, g_efb_fbo);
        glViewport(0, 0, EFB_W, EFB_H);
    }
    if (c.clear) {
        GLbitfield bits = 0;
        glEnable(GL_SCISSOR_TEST);
        glScissor(c.src_x, EFB_H - (int)c.src_y - (int)c.src_h, c.src_w, c.src_h);
        glColorMask(c.clear_color, c.clear_color, c.clear_color, c.clear_alpha);
        if (c.clear_color || c.clear_alpha) bits |= GL_COLOR_BUFFER_BIT;
        if (c.clear_z) { bits |= GL_DEPTH_BUFFER_BIT; glDepthMask(GL_TRUE); }
        glClearColor(((c.clear_rgba >> 24) & 0xFF) / 255.0f, ((c.clear_rgba >> 16) & 0xFF) / 255.0f,
                     ((c.clear_rgba >> 8) & 0xFF) / 255.0f, (c.clear_rgba & 0xFF) / 255.0f);
        glClearDepthf(c.clear_z_value / 16777215.0f);
        if (bits) glClear(bits);
    }
}

static void present(const EfbCopyCmd& c) {
    g_present_count++;
    plain_state();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, SCREEN_W, SCREEN_H);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    const int w = SCREEN_H * 4 / 3;   // a 4:3 picture, the height of the screen
    glViewport((SCREEN_W - w) / 2, 0, w, SCREEN_H);
    glUseProgram(g_blit_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_efb_color);
    glBindSampler(0, 0);
    float r[4];
    source_rect(c, false, r);
    glUniform4fv(g_blit_rect, 1, r);
    draw_quad();
    g_bound_valid = false;
    glBindFramebuffer(GL_FRAMEBUFFER, g_efb_fbo);
    glViewport(0, 0, EFB_W, EFB_H);
}

bool render_vita_execute(Batch& b) {
    drop_textures(b);
    for (auto& t : b.new_textures) upload_texture(*t);
    g_bound_valid = false;
    g_ring = (g_ring + 1) % 3;
    if (!b.packed.empty()) {
        glBindBuffer(GL_ARRAY_BUFFER, g_vbo[g_ring]);
        glBufferData(GL_ARRAY_BUFFER, b.packed.size(), b.packed.data(), GL_STREAM_DRAW);
    }
    if (!b.indices.empty()) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ebo[g_ring]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, b.indices.size() * 4, b.indices.data(), GL_STREAM_DRAW);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, g_efb_fbo);
    glViewport(0, 0, EFB_W, EFB_H);
    uint32_t state = ~0u, ntex = ~0u;
    int prim = -1;
    bool visible = false, presented = false;
    for (const Cmd& c : b.cmds) {
        if (c.type == CmdType::Draw) {
            if (c.state != state || c.prim != prim) {
                visible = apply_state(b.states[c.state], c.prim);
                state = c.state;
                prim = c.prim;
            }
            if (!visible || !c.count) continue;
            const uint32_t n = draw_ntex(b.states[c.state]);
            if (n != ntex) { bind_vertices(n); ntex = n; }
            static const GLenum mode[3] = {GL_TRIANGLES, GL_LINES, GL_POINTS};
            glDrawElementsBaseVertex(mode[c.prim], c.count, GL_UNSIGNED_INT, (const void*)(uintptr_t)(c.first * 4), c.base_vertex);
            g_stats.draws++;
            continue;
        }
        // What reaches the display is the copy to the XFB, taken before its clear.
        if (c.type == CmdType::EfbCopy) {
            if (c.copy.to_xfb && c.copy.completes_frame) { present(c.copy); presented = true; }
            do_efb_copy(c.copy);
        }
        state = ntex = ~0u;
    }
    return presented;
}

}  // namespace gx
