#include "font.h"

#include "gx/gl.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <vector>

// The rasterizer, header-only and public domain (see third_party/LICENSE.stb).
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "third_party/stb_truetype.h"

namespace ui {
namespace {

constexpr int kFirst = 32, kLast = 126;
constexpr int kCount = kLast - kFirst + 1;
constexpr float kAtlasPx = 512.0f;

struct Glyph {
    float x0, y0, x1, y1;  // placement in pixels, relative to the pen
    float s0, t0, s1, t1;  // atlas texture coordinates
    float advance;
};

Glyph g_glyphs[kCount];
stbtt_fontinfo g_font;
std::vector<unsigned char> g_ttf;
GLuint g_tex = 0, g_prog = 0, g_vbo = 0, g_vao = 0;
float g_px = 0, g_line = 0;
bool g_ok = false;

const char* kVS = R"(#version 300 es
layout(location=0) in vec2 a_pos;
layout(location=1) in vec2 a_uv;
layout(location=2) in vec4 a_col;
uniform vec2 u_size;
out vec2 v_uv; out vec4 v_col;
void main() {
    vec2 p = a_pos / u_size * 2.0 - 1.0;
    gl_Position = vec4(p.x, -p.y, 0.0, 1.0);
    v_uv = a_uv; v_col = a_col;
}
)";

const char* kFS = R"(#version 300 es
precision mediump float;
in vec2 v_uv; in vec4 v_col;
uniform sampler2D u_tex;
out vec4 o;
void main() {
    float a = texture(u_tex, v_uv).r;
    o = vec4(v_col.rgb, v_col.a * a);
}
)";

GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        fprintf(stderr, "font shader: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

// The serif faces a device might carry, best first. Noto Serif is the one Android ships;
// the others are on devices with a stripped system.
const char* kFaces[] = {
    "/system/fonts/NotoSerif-Regular.ttf",
    "/system/fonts/NotoSerif-Regular.otf",
    "/system/fonts/DroidSerif-Regular.ttf",
    "/system/fonts/Serif.ttf",
};

bool read_file(const char* path, std::vector<unsigned char>& out) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return false; }
    out.resize((size_t)n);
    const bool ok = fread(out.data(), 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    return ok;
}

}  // namespace

bool font_init(float px) {
    g_px = px;
    for (const char* face : kFaces) {
        if (read_file(face, g_ttf) && stbtt_InitFont(&g_font, g_ttf.data(), 0)) break;
        g_ttf.clear();
    }
    if (g_ttf.empty()) {
        fprintf(stderr, "font: no serif face found; text is off\n");
        return false;
    }

    std::vector<unsigned char> atlas((size_t)(kAtlasPx * kAtlasPx), 0);
    stbtt_bakedchar baked[kCount];
    if (stbtt_BakeFontBitmap(g_ttf.data(), 0, px, atlas.data(), (int)kAtlasPx, (int)kAtlasPx,
                             kFirst, kCount, baked) < 0) {
        fprintf(stderr, "font: glyphs did not fit the atlas\n");
        return false;
    }
    for (int i = 0; i < kCount; i++) {
        const stbtt_bakedchar& b = baked[i];
        // A baked quad is axis-aligned in the atlas: recover the glyph's own box from the
        // char data by asking the font, so the position is exact rather than the baked
        // bitmap's padded box.
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&g_font, i + kFirst, &adv, &lsb);
        const float sc = stbtt_ScaleForPixelHeight(&g_font, px);
        g_glyphs[i].advance = adv * sc;
        g_glyphs[i].s0 = b.x0 / kAtlasPx;
        g_glyphs[i].t0 = b.y0 / kAtlasPx;
        g_glyphs[i].s1 = b.x1 / kAtlasPx;
        g_glyphs[i].t1 = b.y1 / kAtlasPx;
    }
    int ascent = 0, descent = 0, gap = 0;
    stbtt_GetFontVMetrics(&g_font, &ascent, &descent, &gap);
    const float sc = stbtt_ScaleForPixelHeight(&g_font, px);
    g_line = (ascent - descent + gap) * sc;
    // The baked chars' bearings are what the atlas holds; the placement uses them.
    for (int i = 0; i < kCount; i++) {
        g_glyphs[i].x0 = baked[i].xoff;
        g_glyphs[i].y0 = baked[i].yoff;
        g_glyphs[i].x1 = baked[i].xoff + (baked[i].x1 - baked[i].x0);
        g_glyphs[i].y1 = baked[i].yoff + (baked[i].y1 - baked[i].y0);
        g_glyphs[i].advance = baked[i].xadvance;
    }

    glGenTextures(1, &g_tex);
    glBindTexture(GL_TEXTURE_2D, g_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, (int)kAtlasPx, (int)kAtlasPx, 0, GL_RED,
                 GL_UNSIGNED_BYTE, atlas.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    GLuint vs = compile(GL_VERTEX_SHADER, kVS), fs = compile(GL_FRAGMENT_SHADER, kFS);
    if (!vs || !fs) return false;
    g_prog = glCreateProgram();
    glAttachShader(g_prog, vs);
    glAttachShader(g_prog, fs);
    glLinkProgram(g_prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
    if (!ok) return false;

    glGenVertexArrays(1, &g_vao);
    glGenBuffers(1, &g_vbo);
    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 8 * sizeof(float), (void*)(2 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 8 * sizeof(float), (void*)(4 * sizeof(float)));
    glBindVertexArray(0);

    g_ok = true;
    return true;
}

void font_shutdown() {
    if (g_vbo) glDeleteBuffers(1, &g_vbo);
    if (g_vao) glDeleteVertexArrays(1, &g_vao);
    if (g_tex) glDeleteTextures(1, &g_tex);
    if (g_prog) glDeleteProgram(g_prog);
    g_vbo = g_vao = g_tex = g_prog = 0;
    g_ok = false;
}

float font_line_height() { return g_line > 0 ? g_line : g_px; }

namespace {
// Screen size is needed by the shader; the caller (overlay.cpp) owns it, so it is passed
// to the drawing calls through this file-scope pair.
float g_sw = 1, g_sh = 1;
}  // namespace

void font_set_screen(float w, float h) { g_sw = w; g_sh = h; }

float font_width(const char* text) {
    float x = 0;
    for (const char* p = text; *p; p++) {
        if (*p < kFirst || *p > kLast) continue;
        x += g_glyphs[*p - kFirst].advance;
    }
    return x;
}

float font_draw(float x, float y, const char* text, uint32_t rgba) {
    if (!g_ok) return 0;
    std::vector<float> v;
    v.reserve(strlen(text) * 48);
    const float r = ((rgba >> 24) & 0xFF) / 255.0f, g = ((rgba >> 16) & 0xFF) / 255.0f;
    const float b = ((rgba >> 8) & 0xFF) / 255.0f, a = (rgba & 0xFF) / 255.0f;
    float pen = x;
    for (const char* p = text; *p; p++) {
        if (*p < kFirst || *p > kLast) { pen += g_px * 0.28f; continue; }
        const Glyph& gl = g_glyphs[*p - kFirst];
        const float x0 = pen + gl.x0, y0 = y + gl.y0, x1 = pen + gl.x1, y1 = y + gl.y1;
        const float verts[6][8] = {
            {x0, y0, gl.s0, gl.t0, r, g, b, a}, {x1, y0, gl.s1, gl.t0, r, g, b, a},
            {x1, y1, gl.s1, gl.t1, r, g, b, a}, {x0, y0, gl.s0, gl.t0, r, g, b, a},
            {x1, y1, gl.s1, gl.t1, r, g, b, a}, {x0, y1, gl.s0, gl.t1, r, g, b, a},
        };
        for (auto& vv : verts) v.insert(v.end(), vv, vv + 8);
        pen += gl.advance;
    }
    if (v.empty()) return pen - x;
    glUseProgram(g_prog);
    glUniform2f(glGetUniformLocation(g_prog, "u_size"), g_sw, g_sh);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_tex);
    glUniform1i(glGetUniformLocation(g_prog, "u_tex"), 0);
    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(v.size() * sizeof(float)), v.data(), GL_STREAM_DRAW);
    // The atlas holds coverage in .r and nothing else in the frontend enables blending,
    // so without this every glyph would land as a solid rectangle of ink. Toggle it
    // around the draw: the caller's own quads are opaque and want it off again.
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(v.size() / 8));
    glDisable(GL_BLEND);
    return pen - x;
}

void font_draw_centred(float cx, float y, const char* text, uint32_t rgba) {
    font_draw(cx - font_width(text) * 0.5f, y, text, rgba);
}

}  // namespace ui