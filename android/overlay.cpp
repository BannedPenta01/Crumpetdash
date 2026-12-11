#include "overlay.h"

#include "font.h"
#include "gx/gl.h"
#include "netplay.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace ui {
namespace {

// A 3x3 box filter for the discs' edges: at 2-3 px of feather the pad's circles read as
// drawn rather than as stair-steps, and it costs one texture fetch.
const char* kVS = R"(#version 300 es
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec4 a_col;
uniform vec2 u_size;
out vec4 v_col;
void main() {
    vec2 p = a_pos / u_size * 2.0 - 1.0;
    gl_Position = vec4(p.x, -p.y, 0.0, 1.0);
    v_col = a_col;
}
)";

const char* kFS = R"(#version 300 es
precision mediump float;
in vec4 v_col;
out vec4 o;
void main() { o = v_col; }
)";

GLuint g_prog, g_vbo, g_vao;

// Shrek's palette: swamp green for the ogre, onion skin for the face buttons. The book's
// browns and parchment stay the frame; these colours are the joke on top of it.
constexpr uint32_t kSwamp      = 0x24401EFFu;
constexpr uint32_t kSwampDeep  = 0x16290FFFu;
constexpr uint32_t kOgre       = 0x74A94CFFu;
constexpr uint32_t kOgreDark   = 0x4A7330FFu;
constexpr uint32_t kOgreLight  = 0x9CCA6FFFu;
constexpr uint32_t kOnion      = 0xE2B65BFFu;
constexpr uint32_t kOnionShade = 0x9E7430FFu;
constexpr uint32_t kOnionLight = 0xF4DA9CFFu;
constexpr uint32_t kOnionLeaf  = 0x5E8B3AFFu;
// The buttons' face: onion (default) or the royal crown alternative. One flip of this
// constant switches every face button; the geometry both shapes use is the same circle.
constexpr bool kOnionFace = true;


void push(std::vector<float>& v, float x, float y, uint32_t rgba) {
    // Unpremultiplied RGBA from the palette's 0xRRGGBBAA.
    v.push_back(x);
    v.push_back(y);
    v.push_back(((rgba >> 24) & 0xFF) / 255.0f);
    v.push_back(((rgba >> 16) & 0xFF) / 255.0f);
    v.push_back(((rgba >> 8) & 0xFF) / 255.0f);
    v.push_back((rgba & 0xFF) / 255.0f);
}

void quad(std::vector<float>& v, float x, float y, float w, float h, uint32_t rgba) {
    push(v, x, y, rgba);
    push(v, x + w, y, rgba);
    push(v, x + w, y + h, rgba);
    push(v, x, y, rgba);
    push(v, x + w, y + h, rgba);
    push(v, x, y + h, rgba);
}

// A disc from a triangle fan, `seg` segments.
void disc(std::vector<float>& v, float cx, float cy, float r, uint32_t rgba, int seg = 40) {
    for (int i = 0; i < seg; i++) {
        const float a0 = 6.2831853f * i / seg, a1 = 6.2831853f * (i + 1) / seg;
        push(v, cx, cy, rgba);
        push(v, cx + cosf(a0) * r, cy + sinf(a0) * r, rgba);
        push(v, cx + cosf(a1) * r, cy + sinf(a1) * r, rgba);
    }
}

// An ellipse, for the ogre's head and eyes and an onion bulb: a disc stretched on each
// axis. The pad's discs stay circles, but the themed shapes need both radii.
void ellipse(std::vector<float>& v, float cx, float cy, float rx, float ry, uint32_t rgba, int seg = 40) {
    for (int i = 0; i < seg; i++) {
        const float a0 = 6.2831853f * i / seg, a1 = 6.2831853f * (i + 1) / seg;
        push(v, cx, cy, rgba);
        push(v, cx + cosf(a0) * rx, cy + sinf(a0) * ry, rgba);
        push(v, cx + cosf(a1) * rx, cy + sinf(a1) * ry, rgba);
    }
}

// A thick line with round ends: the ogre's mouth, the onion's ridges, the crown's band.
void line(std::vector<float>& v, float x0, float y0, float x1, float y1, float w, uint32_t rgba) {
    const float dx = x1 - x0, dy = y1 - y0;
    const float len = sqrtf(dx * dx + dy * dy);
    if (len <= 0.0001f) return;
    const float nx = -dy / len * w * 0.5f, ny = dx / len * w * 0.5f;
    push(v, x0 + nx, y0 + ny, rgba); push(v, x1 + nx, y1 + ny, rgba); push(v, x1 - nx, y1 - ny, rgba);
    push(v, x0 + nx, y0 + ny, rgba); push(v, x1 - nx, y1 - ny, rgba); push(v, x0 - nx, y0 - ny, rgba);
    disc(v, x0, y0, w * 0.5f, rgba, 12);
    disc(v, x1, y1, w * 0.5f, rgba, 12);
}

// A convex polygon from a triangle fan, for ears and onion/crown silhouettes.
void poly(std::vector<float>& v, const float* xy, int n, uint32_t rgba) {
    for (int i = 1; i + 1 < n; i++) {
        push(v, xy[0], xy[1], rgba);
        push(v, xy[i * 2], xy[i * 2 + 1], rgba);
        push(v, xy[(i + 1) * 2], xy[(i + 1) * 2 + 1], rgba);
    }
}

// A ring: an annulus from two radii, for the stick's well and the gold plate rules.
void ring(std::vector<float>& v, float cx, float cy, float r_in, float r_out, uint32_t rgba, int seg = 56) {
    for (int i = 0; i < seg; i++) {
        const float a0 = 6.2831853f * i / seg, a1 = 6.2831853f * (i + 1) / seg;
        const float c0 = cosf(a0), s0 = sinf(a0), c1 = cosf(a1), s1 = sinf(a1);
        const float x0i = cx + c0 * r_in, y0i = cy + s0 * r_in;
        const float x0o = cx + c0 * r_out, y0o = cy + s0 * r_out;
        const float x1i = cx + c1 * r_in, y1i = cy + s1 * r_in;
        const float x1o = cx + c1 * r_out, y1o = cy + s1 * r_out;
        push(v, x0i, y0i, rgba); push(v, x0o, y0o, rgba); push(v, x1o, y1o, rgba);
        push(v, x0i, y0i, rgba); push(v, x1o, y1o, rgba); push(v, x1i, y1i, rgba);
    }
}

// A lettered button's glyph, drawn as strokes so no font is needed. Coordinates are in
// units of the glyph's half-size, with y down (screen space): the 5x7 shapes are simple
// enough that four segments read cleanly at pad size.
void glyph(std::vector<float>& v, char c, float cx, float cy, float s, uint32_t rgba) {
    const float t = s * 0.16f;  // stroke width
    auto seg = [&](float x0, float y0, float x1, float y1) {
        line(v, cx + x0 * s, cy + y0 * s, cx + x1 * s, cy + y1 * s, t, rgba);
    };
    switch (c) {
    case 'A':
        seg(-0.44f, 0.5f, 0.0f, -0.5f);   // left leg
        seg(0.44f, 0.5f, 0.0f, -0.5f);    // right leg
        seg(-0.24f, 0.08f, 0.24f, 0.08f); // crossbar
        break;
    case 'B':
        seg(-0.38f, -0.5f, -0.38f, 0.5f);
        seg(-0.38f, -0.5f, 0.18f, -0.5f);
        seg(-0.38f, 0.0f, 0.18f, 0.0f);
        seg(-0.38f, 0.5f, 0.18f, 0.5f);
        seg(0.18f, -0.5f, 0.18f, 0.0f);
        seg(0.18f, 0.0f, 0.18f, 0.5f);
        break;
    case 'X':
        seg(-0.44f, -0.5f, 0.44f, 0.5f);
        seg(0.44f, -0.5f, -0.44f, 0.5f);
        break;
    case 'Y':
        seg(-0.44f, -0.5f, 0.0f, 0.06f);
        seg(0.44f, -0.5f, 0.0f, 0.06f);
        seg(0.0f, 0.06f, 0.0f, 0.5f);
        break;
    case 'L':
        seg(-0.34f, -0.5f, -0.34f, 0.5f);
        seg(-0.34f, 0.5f, 0.34f, 0.5f);
        break;
    case 'R':
        seg(-0.34f, -0.5f, -0.34f, 0.5f);
        seg(-0.34f, -0.5f, 0.18f, -0.5f);
        seg(0.18f, -0.5f, 0.18f, 0.0f);
        seg(-0.34f, 0.0f, 0.18f, 0.0f);
        seg(0.0f, 0.0f, 0.34f, 0.5f);
        break;
    default:
        break;
    }
}

// The ogre's head for the stick's knob: green, wide, with the trumpet ears, heavy brow,
// broad nose and the tusked grin. Everything is placed in units of the knob radius so it
// keeps its face at any screen size.
void shrek_head(std::vector<float>& v, float cx, float cy, float r,
                uint32_t skin, uint32_t skin_dark, uint32_t skin_light,
                uint32_t ink, uint32_t tusk) {
    // Trumpet ears first, so the head's silhouette sits over their roots. Each is a short
    // flaring cone from the side of the head, opening into a dark bell with a small hole.
    auto ear = [&](float sign) {
        const float root = cx + sign * r * 0.80f;
        const float tip = cx + sign * r * 1.62f;
        const float pts[8] = {root, cy - r * 0.46f,
                              root, cy - r * 0.04f,
                              tip,  cy - r * 0.66f,
                              tip,  cy - r * 0.12f};
        poly(v, pts, 4, skin);
        ellipse(v, tip, cy - r * 0.39f, r * 0.13f, r * 0.30f, skin_dark);
        ellipse(v, tip, cy - r * 0.39f, r * 0.055f, r * 0.17f, ink);
    };
    ear(-1);
    ear(+1);
    // The head, a little wider than tall, with a darker outline to lift it off the well.
    ellipse(v, cx, cy, r * 1.02f, r * 0.96f, skin_dark);
    ellipse(v, cx, cy, r * 0.92f, r * 0.88f, skin);

    // Brow ridge and eyes: the ogre's heavy brow is two low, dark arcs.
    line(v, cx - r * 0.52f, cy - r * 0.30f, cx - r * 0.10f, cy - r * 0.36f, r * 0.10f, skin_dark);
    line(v, cx + r * 0.52f, cy - r * 0.30f, cx + r * 0.10f, cy - r * 0.36f, r * 0.10f, skin_dark);
    ellipse(v, cx - r * 0.30f, cy - r * 0.14f, r * 0.19f, r * 0.21f, tusk);
    ellipse(v, cx + r * 0.30f, cy - r * 0.14f, r * 0.19f, r * 0.21f, tusk);
    disc(v, cx - r * 0.26f, cy - r * 0.12f, r * 0.085f, ink, 16);
    disc(v, cx + r * 0.26f, cy - r * 0.12f, r * 0.085f, ink, 16);

    // Broad nose: a rounded wedge with two nostrils.
    const float nose[8] = {
        cx - r * 0.22f, cy + r * 0.02f,
        cx + r * 0.22f, cy + r * 0.02f,
        cx + r * 0.14f, cy + r * 0.26f,
        cx - r * 0.14f, cy + r * 0.26f,
    };
    poly(v, nose, 4, skin_light);
    disc(v, cx - r * 0.08f, cy + r * 0.20f, r * 0.035f, skin_dark, 10);
    disc(v, cx + r * 0.08f, cy + r * 0.20f, r * 0.035f, skin_dark, 10);

    // The grin and two small tusks turning up from the lower lip.
    line(v, cx - r * 0.44f, cy + r * 0.50f, cx + r * 0.44f, cy + r * 0.50f, r * 0.07f, ink);
    line(v, cx - r * 0.44f, cy + r * 0.50f, cx - r * 0.56f, cy + r * 0.38f, r * 0.06f, ink);
    line(v, cx + r * 0.44f, cy + r * 0.50f, cx + r * 0.56f, cy + r * 0.38f, r * 0.06f, ink);
    {
        const float tl[6] = {cx - r * 0.30f, cy + r * 0.50f,
                             cx - r * 0.23f, cy + r * 0.50f,
                             cx - r * 0.265f, cy + r * 0.30f};
        poly(v, tl, 3, tusk);
        const float tr[6] = {cx + r * 0.23f, cy + r * 0.50f,
                             cx + r * 0.30f, cy + r * 0.50f,
                             cx + r * 0.265f, cy + r * 0.30f};
        poly(v, tr, 3, tusk);
    }
}

// An onion for a face button: a bulb with a pointed top, a little sprout and the ridges
// that make an onion read as one at a glance. Shrek's line -- "ogres are like onions" --
// is the joke the pad is telling.
void onion_button(std::vector<float>& v, float cx, float cy, float r,
                  uint32_t skin, uint32_t shade, uint32_t light, uint32_t leaf) {
    const float by = cy + r * 0.14f;  // the bulb sits low; the point takes the top
    // Silhouette first: a slightly larger copy in the shade colour, so the rim reads.
    {
        const float o[12] = {cx, cy - r * 1.02f,
                             cx + r * 0.74f, cy - r * 0.30f,
                             cx + r * 0.86f, by + r * 0.42f,
                             cx, cy + r * 0.96f,
                             cx - r * 0.86f, by + r * 0.42f,
                             cx - r * 0.74f, cy - r * 0.30f};
        poly(v, o, 6, shade);
    }
    ellipse(v, cx, by + r * 0.14f, r * 0.78f, r * 0.72f, skin);
    {
        const float b[6] = {cx, cy - r * 0.95f,
                            cx + r * 0.66f, cy - r * 0.28f,
                            cx - r * 0.66f, cy - r * 0.28f};
        poly(v, b, 3, skin);
    }
    // Ridges: two lines curving out from the point around the letter, plus a short
    // highlight above it, so the bulb reads as an onion without cutting the glyph.
    line(v, cx - r * 0.30f, cy - r * 0.52f, cx - r * 0.62f, by + r * 0.46f, r * 0.055f, shade);
    line(v, cx + r * 0.30f, cy - r * 0.52f, cx + r * 0.62f, by + r * 0.46f, r * 0.055f, shade);
    line(v, cx, cy - r * 0.66f, cx, cy - r * 0.38f, r * 0.045f, light);
    // The sprout: a short stalk and two little leaves off the point.
    line(v, cx, cy - r * 0.92f, cx, cy - r * 1.22f, r * 0.07f, leaf);
    line(v, cx, cy - r * 1.16f, cx + r * 0.26f, cy - r * 1.30f, r * 0.055f, leaf);
    line(v, cx, cy - r * 1.16f, cx - r * 0.24f, cy - r * 1.28f, r * 0.055f, leaf);
}

// The alternative face: a royal crown, for the "Royal" styling. Three points over a band,
// each tipped with a jewel.
void crown_button(std::vector<float>& v, float cx, float cy, float r,
                  uint32_t gold, uint32_t shade, uint32_t jewel) {
    const float band_y = cy + r * 0.10f, band_h = r * 0.46f;
    quad(v, cx - r * 0.78f, band_y, r * 1.56f, band_h, gold);
    quad(v, cx - r * 0.78f, band_y + band_h - r * 0.10f, r * 1.56f, r * 0.10f, shade);
    const float p[10] = {cx - r * 0.72f, band_y,
                         cx - r * 0.62f, band_y - r * 0.86f,
                         cx, band_y - r * 0.34f,
                         cx + r * 0.62f, band_y - r * 0.86f,
                         cx + r * 0.72f, band_y};
    poly(v, p, 5, gold);
    disc(v, cx - r * 0.62f, band_y - r * 0.90f, r * 0.12f, jewel, 14);
    disc(v, cx, band_y - r * 0.38f, r * 0.12f, jewel, 14);
    disc(v, cx + r * 0.62f, band_y - r * 0.90f, r * 0.12f, jewel, 14);
}

void flush(std::vector<float>& v, float w, float h) {
    if (v.empty()) return;
    // The overlay runs after the renderer's own frame, so its blend and depth state is
    // whatever that left behind (the pad's colours carry alpha; the launcher's do not).
    //
    // The target is the window, not whatever FBO the game's last command happened to
    // leave bound: execute_batch rebinds the EFB after a Present, so without this the
    // pad and the hints were drawn into the game's own framebuffer and never seen. The
    // blit path also leaves its letterboxed viewport behind; the overlay's coordinates
    // are window pixels, so it wants the whole surface.
    //
    // One line, once, for the phone log: what the renderer left bound when the overlay
    // first ran after a game frame. If a later report says the pad is still invisible,
    // this says whether it was drawn somewhere else.
    static bool logged_target = false;
    if (!logged_target) {
        GLint fbo = 0, vp[4] = {0, 0, 0, 0};
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
        if (fbo != 0) {
            glGetIntegerv(GL_VIEWPORT, vp);
            logged_target = true;
            fprintf(stderr, "overlay: game left fbo %d bound (viewport %d,%d %dx%d); drawing to the window\n",
                    (int)fbo, (int)vp[0], (int)vp[1], (int)vp[2], (int)vp[3]);
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, (GLsizei)w, (GLsizei)h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    // A depth-only or masked draw of the game's can leave the colour write off; the
    // overlay is the last thing in the frame and must always be able to write.
    glColorMask(1, 1, 1, 1);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(g_prog);
    glUniform2f(glGetUniformLocation(g_prog, "u_size"), w, h);
    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(v.size() * sizeof(float)), v.data(), GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(v.size() / 6));
    v.clear();
}

GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        fprintf(stderr, "overlay shader: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

}  // namespace

bool overlay_init() {
    GLuint vs = compile(GL_VERTEX_SHADER, kVS);
    GLuint fs = compile(GL_FRAGMENT_SHADER, kFS);
    if (!vs || !fs) return false;
    g_prog = glCreateProgram();
    glAttachShader(g_prog, vs);
    glAttachShader(g_prog, fs);
    glLinkProgram(g_prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(g_prog, sizeof(log), nullptr, log);
        fprintf(stderr, "overlay link: %s\n", log);
        return false;
    }
    glGenVertexArrays(1, &g_vao);
    glGenBuffers(1, &g_vbo);
    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)(2 * sizeof(float)));
    glBindVertexArray(0);
    // The book's lettering: the system serif, at a size that reads on a phone held at
    // arm's length. A device without a serif simply has no text on its plates.
    if (!font_init(34.0f)) fprintf(stderr, "overlay: serif face unavailable; plates are unlettered\n");
    return true;
}

void overlay_draw(const OverlayLayout& L, float w, float h, float alpha, const TouchPad& pad) {
    if (alpha <= 0.001f) return;

    // Alpha into every colour: the pad is translucent over the fight.
    auto a = [&](uint32_t c) -> uint32_t {
        const uint32_t al = (uint32_t)((c & 0xFF) * alpha);
        return (c & 0xFFFFFF00u) | (al > 0xFF ? 0xFF : al);
    };
    // And a second, fainter one for the secondary stick: it should be findable by a
    // thumb without becoming a second main control on the screen.
    auto faint = [&](uint32_t c) -> uint32_t {
        const uint32_t al = (uint32_t)((c & 0xFF) * alpha * 0.45f);
        return (c & 0xFFFFFF00u) | al;
    };
    const uint32_t board = a(kBook.board);
    const uint32_t light = a(kBook.board_light);
    const uint32_t gold = a(kBook.gold);
    const uint32_t page = a(kBook.page);
    const uint32_t ink = a(kBook.page_ink);

    std::vector<float> v;
    v.reserve(8192);

    // The stick's well: a swamp-green pool with ripples and the book's gold rim. The knob
    // is the ogre himself -- green head, trumpet ears, tusked grin -- so the thumb sees
    // Shrek move where the game was told the stick is.
    disc(v, L.stick.cx, L.stick.cy, L.stick.r, a(kSwamp));
    ring(v, L.stick.cx, L.stick.cy, L.stick.r * 0.52f, L.stick.r * 0.54f, a(kSwampDeep), 56);
    // An arcade gate: eight notches around the rim, so the stick reads as a joystick
    // with a physical gate rather than as a target ring.
    for (int i = 0; i < 8; i++) {
        const float ang = 6.2831853f * i / 8.0f;
        const float c = cosf(ang), sn = sinf(ang);
        line(v, L.stick.cx + c * L.stick.r * 0.80f, L.stick.cy + sn * L.stick.r * 0.80f,
             L.stick.cx + c * L.stick.r * 0.96f, L.stick.cy + sn * L.stick.r * 0.96f,
             3.0f, a(kSwampDeep));
    }
    ring(v, L.stick.cx, L.stick.cy, L.stick.r * 0.94f, L.stick.r, gold);

    PadState probe;
    pad.fill(probe, L);
    const float kx = L.stick.cx + (probe.stick_x - 128) / 127.0f * (L.stick.r * 0.50f);
    const float ky = L.stick.cy - (probe.stick_y - 128) / 127.0f * (L.stick.r * 0.50f);
    shrek_head(v, kx, ky, L.stick.r * 0.32f, a(kOgre), a(kOgreDark), a(kOgreLight), ink, page);

    // Face buttons: onion bulbs (or crowns) with the book's gold rim; a held one turns
    // parchment with dark lettering, the same inversion the book plates use.
    for (const CircleButton& b : L.face) {
        const bool held = (probe.buttons & b.mask) != 0;
        if (kOnionFace) {
            onion_button(v, b.x, b.y, b.r, held ? page : a(kOnion),
                         held ? gold : a(kOnionShade), held ? light : a(kOnionLight),
                         held ? ink : a(kOnionLeaf));
            glyph(v, b.face[0], b.x, b.y + b.r * 0.20f, b.r * 0.74f, ink);
        } else {
            crown_button(v, b.x, b.y, b.r, held ? page : gold,
                         held ? gold : a(kOnionShade), held ? ink : a(kOnionLeaf));
            glyph(v, b.face[0], b.x, b.y + b.r * 0.33f, b.r * 0.40f, ink);
        }
    }

    // Shoulders: wide arcade plates with the letter. A full gold rim, not just a top
    // rule, so they read as buttons rather than as labels.
    for (const RectButton& b : L.shoulders) {
        const bool held = (probe.buttons & b.mask) != 0;
        quad(v, b.x, b.y, b.w, b.h, held ? page : board);
        quad(v, b.x, b.y, b.w, 3.0f, gold);
        quad(v, b.x, b.y + b.h - 3.0f, b.w, 3.0f, gold);
        quad(v, b.x, b.y, 3.0f, b.h, gold);
        quad(v, b.x + b.w - 3.0f, b.y, 3.0f, b.h, gold);
        glyph(v, b.label[0], b.x + b.w * 0.5f, b.y + b.h * 0.5f, b.h * 0.5f, held ? ink : light);
    }

    // Z: the same plate, thinner, above the shoulders.
    if (L.z.w > 0) {
        const bool held = (probe.buttons & L.z.mask) != 0;
        const RectButton& b = L.z;
        quad(v, b.x, b.y, b.w, b.h, held ? page : board);
        quad(v, b.x, b.y, b.w, 2.0f, gold);
        quad(v, b.x, b.y + b.h - 2.0f, b.w, 2.0f, gold);
        quad(v, b.x, b.y, 2.0f, b.h, gold);
        quad(v, b.x + b.w - 2.0f, b.y, 2.0f, b.h, gold);
        glyph(v, 'Z', b.x + b.w * 0.5f, b.y + b.h * 0.5f, b.h * 0.44f, held ? ink : light);
    }

    // The secondary stick, faint: a thin ring, a small knob, no pool and no gate. It
    // is drawn last of the controls so it never covers a button, and only as strongly
    // as it needs to be to be found.
    if (L.cstick.r > 0) {
        ring(v, L.cstick.cx, L.cstick.cy, L.cstick.r * 0.90f, L.cstick.r, faint(kBook.board_light));
        ring(v, L.cstick.cx, L.cstick.cy, L.cstick.r * 0.44f, L.cstick.r * 0.47f, faint(kBook.gold));
        const float kx = L.cstick.cx + (probe.cstick_x - 128) / 127.0f * (L.cstick.r * 0.55f);
        const float ky = L.cstick.cy - (probe.cstick_y - 128) / 127.0f * (L.cstick.r * 0.55f);
        disc(v, kx, ky, L.cstick.r * 0.26f, faint(kBook.page));
    }

    // Pause: two gold bars.
    if (L.pause_r > 0) {
        disc(v, L.pause_x, L.pause_y, L.pause_r, board);
        ring(v, L.pause_x, L.pause_y, L.pause_r * 0.86f, L.pause_r * 0.9f, gold);
        const float bw = L.pause_r * 0.22f, bh = L.pause_r * 0.8f;
        quad(v, L.pause_x - L.pause_r * 0.34f, L.pause_y - bh * 0.5f, bw, bh, gold);
        quad(v, L.pause_x + L.pause_r * 0.12f, L.pause_y - bh * 0.5f, bw, bh, gold);
    }

    flush(v, w, h);
}

void overlay_draw_menu(float w, float h, float alpha, const MenuGesture& menu) {
    if (alpha <= 0.001f) return;
    auto a = [&](uint32_t c, float k) -> uint32_t {
        const uint32_t al = (uint32_t)((c & 0xFF) * alpha * k);
        return (c & 0xFFFFFF00u) | (al > 0xFF ? 0xFF : al);
    };

    const MenuLayout M = menu_layout_for(w, h);
    const float unit = w < h ? w : h;
    // A touch that has not moved is still a press, so the zone it is in lights up; once
    // it drags, no button is being held and nothing lights.
    const uint16_t held = menu.down() && !menu.dragged() ? menu.zone() : 0;

    std::vector<float> v;
    v.reserve(4096);

    // The zones' edges, not a fill: two gold rules say where a still touch's button is
    // without covering the menu behind them.
    quad(v, 0, M.start_h, w, 2.0f, a(kBook.gold, 0.30f));
    quad(v, M.b_w, M.start_h, 2.0f, h - M.start_h, a(kBook.gold, 0.24f));

    // A and B: board-dark badges with the gold rim the pad's buttons share, the letter in
    // parchment. The held one inverts to the page, as a held pad button does.
    auto badge = [&](float cx, float cy, float r, uint16_t mask, char letter) {
        const bool on = held == mask;
        disc(v, cx, cy, r, a(on ? kBook.page : kBook.board_dark, on ? 0.70f : 0.42f), 48);
        ring(v, cx, cy, r * 0.90f, r, a(kBook.gold, 0.60f), 48);
        glyph(v, letter, cx, cy, r * 0.92f, a(on ? kBook.page_ink : kBook.page, 0.85f));
    };
    const float br = unit * 0.064f;
    const float by = h - br - h * 0.035f;
    badge(M.b_w * 0.5f, by, br, 0x0200, 'B');
    badge(w - br - w * 0.055f, by, br, 0x0100, 'A');

    // START: a slim plate on the top strip's centre, in the serif face rather than one
    // letter (the glyphs cover A, B, X, Y, L and R only).
    const float start_cy = M.start_h * 0.5f;
    const float sw = unit * 0.24f, sh = unit * 0.070f;
    const bool start_on = held == 0x1000;
    quad(v, w * 0.5f - sw * 0.5f, start_cy - sh * 0.5f, sw, sh,
         a(start_on ? kBook.page : kBook.board_dark, start_on ? 0.70f : 0.42f));
    quad(v, w * 0.5f - sw * 0.5f, start_cy - sh * 0.5f, sw, 2.0f, a(kBook.gold, 0.55f));

    // The instruction, on a slim plate at the bottom edge between the badges.
    font_set_screen(w, h);
    const char* hint = "Drag up / down to move";
    const float lh = font_line_height();
    const float tw = font_width(hint);
    const float bh = lh + 12.0f, bw = tw + 32.0f;
    const float bx = (w - bw) * 0.5f, hy = h - bh - h * 0.018f;
    quad(v, bx, hy, bw, bh, a(kBook.board_dark, 0.55f));
    quad(v, bx, hy, bw, 2.0f, a(kBook.gold, 0.42f));

    // A drag shows the vertical track it is driving: an arrowed line at the anchor and
    // the knob at the finger, clamped to the same full deflection the gesture uses.
    if (menu.down() && menu.dragged()) {
        const float full = unit * 0.09f;
        const float ax = menu.anchor_x(), ay = menu.anchor_y();
        float dy = menu.y() - ay;
        if (dy > full) dy = full; else if (dy < -full) dy = -full;
        line(v, ax, ay - full, ax, ay + full, 3.0f, a(kBook.gold, 0.35f));
        const float t = unit * 0.018f;
        const float up[6] = {ax - t, ay - full + t, ax + t, ay - full + t, ax, ay - full - t};
        const float dn[6] = {ax - t, ay + full - t, ax + t, ay + full - t, ax, ay + full + t};
        poly(v, up, 3, a(kBook.gold, 0.50f));
        poly(v, dn, 3, a(kBook.gold, 0.50f));
        disc(v, ax, ay + dy, unit * 0.030f, a(kBook.board_dark, 0.60f), 28);
        ring(v, ax, ay + dy, unit * 0.026f, unit * 0.030f, a(kBook.gold, 0.70f), 28);
    }
    flush(v, w, h);

    // Text after the quads, as the rest of the overlay draws it.
    font_set_screen(w, h);
    font_draw_centred(w * 0.5f, hy + bh * 0.5f + lh * 0.25f, hint, a(kBook.page, 0.78f));
    font_draw_centred(w * 0.5f, start_cy + lh * 0.25f, "START",
                      a(start_on ? kBook.page_ink : kBook.page, 0.82f));
}

namespace {
void draw_wrapped(float cx, float y, float maxw, const char* text, uint32_t col, float lh) {
    std::string line;
    const char* p = text;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char* q = p;
        while (*q && *q != ' ') q++;
        const std::string word(p, (size_t)(q - p));
        const std::string trial = line.empty() ? word : line + " " + word;
        if (!line.empty() && font_width(trial.c_str()) > maxw) {
            font_draw_centred(cx, y, line.c_str(), col);
            y += lh;
            line = word;
        } else {
            line = trial;
        }
        p = q;
    }
    if (!line.empty()) font_draw_centred(cx, y, line.c_str(), col);
}
}  // namespace

void overlay_draw_net(const OverlayLayout& L, float w, float h, const NetView& net) {
    const uint32_t board = kBook.board;
    const uint32_t gold = kBook.gold;
    const uint32_t page = kBook.page;
    const uint32_t ink = kBook.page_ink;
    const NetPage pg = net.page;

    std::vector<float> v;
    v.reserve(4096);

    // The panel behind everything else, so the NET plate stays on top and tappable.
    if (net.open) {
        quad(v, 0, 0, w, h, 0x120A04A8u);
        const NetPanelLayout N = net_panel_for(w, h, pg);
        const RectButton& p = N.panel;
        quad(v, p.x, p.y, p.w, p.h, board);
        quad(v, p.x + 7, p.y + 7, p.w - 14, p.h - 14, page);
        quad(v, p.x, p.y, p.w, 4, gold);
        quad(v, p.x, p.y + p.h - 4, p.w, 4, gold);
        // Title rule under the heading.
        quad(v, p.x + 38, N.title_y + 44, p.w - 76, 3, gold);
        // Buttons: dark plates on the page with the book's gold rim; the one under the
        // finger inverts to parchment, so a tap is seen to land before it acts.
        auto plate = [&](const RectButton& b, bool pressed) {
            const uint32_t rim = pressed ? 5.0f : 2.0f;
            quad(v, b.x, b.y, b.w, b.h, pressed ? page : board);
            quad(v, b.x, b.y, b.w, rim, gold);
            quad(v, b.x, b.y + b.h - rim, b.w, rim, gold);
            quad(v, b.x, b.y, rim, b.h, gold);
            quad(v, b.x + b.w - rim, b.y, rim, b.h, gold);
        };
        if (pg == NetPage::Main) {
            plate(N.quick, net.pressed == 1);
            plate(N.host, net.pressed == 2);
            plate(N.join, net.pressed == 3);
            plate(N.leave_wide, net.pressed == 4);
            // The quick button is the one-tap path: its rim is thicker.
            quad(v, N.quick.x, N.quick.y, N.quick.w, 5, gold);
            quad(v, N.quick.x, N.quick.y + N.quick.h - 5, N.quick.w, 5, gold);
        } else if (pg == NetPage::Host) {
            plate(N.back, net.pressed == 7);
            plate(N.leave, net.pressed == 4);
        } else {
            for (int i = 0; i < net.rooms && i < kNetRooms; i++)
                plate(N.room[i], net.pressed == 10 + i);
            plate(N.back, net.pressed == 7);
            plate(N.refresh, net.pressed == 6);
        }
        plate(N.close, net.pressed == 5);
    }

    // The NET plate, last so it is never covered by its own panel.
    const RectButton& b = L.net;
    const uint32_t plate_col = net.connected ? kSwamp : board;
    quad(v, b.x, b.y, b.w, b.h, plate_col);
    quad(v, b.x, b.y, b.w, 3, gold);
    quad(v, b.x, b.y + b.h - 3, b.w, 3, gold);
    quad(v, b.x, b.y, 3, b.h, gold);
    quad(v, b.x + b.w - 3, b.y, 3, b.h, gold);
    // A dot for a live session: green once a phone is linked, gold while a room is open
    // or being looked for.
    if (net.connected) disc(v, b.x + b.w - 24, b.y + b.h * 0.5f, 9, kOgreLight, 24);
    else if (net.state == NetState::Hosting || net.state == NetState::Searching)
        disc(v, b.x + b.w - 24, b.y + b.h * 0.5f, 9, gold, 24);

    flush(v, w, h);

    font_set_screen(w, h);
    if (net.open) {
        const NetPanelLayout N = net_panel_for(w, h, pg);
        const RectButton& p = N.panel;
        const float lh = font_line_height();
        font_draw_centred(p.x + p.w * 0.5f, N.title_y + lh * 0.35f, net.title, ink);

        // The status message, wrapped into the space above the buttons.
        const float maxw = p.w - 96.0f;
        draw_wrapped(p.x + p.w * 0.5f, N.body_y, maxw, net.detail, ink, lh);
        // The Host page also says where the room is, for a phone that wants to type it.
        if (pg == NetPage::Host && net.address[0])
            font_draw_centred(p.x + p.w * 0.5f, N.body_y + lh * 1.5f, net.address, gold);
        // The hint sits under the status lines, clear of every button on every page.
        // (Anchoring it to a button's y put it on top of the HOST/JOIN row.)
        font_draw_centred(p.x + p.w * 0.5f, N.body_y + lh * 2.6f, net.hint, gold);

        auto label = [&](const RectButton& r, const char* text, bool pressed) {
            font_draw_centred(r.x + r.w * 0.5f, r.y + r.h * 0.5f + lh * 0.22f, text,
                              pressed ? ink : page);
        };
        if (pg == NetPage::Main) {
            label(N.quick, "QUICK MATCH", net.pressed == 1);
            label(N.host, "HOST", net.pressed == 2);
            label(N.join, "JOIN", net.pressed == 3);
            label(N.leave_wide, "LEAVE", net.pressed == 4);
        } else if (pg == NetPage::Host) {
            label(N.back, "BACK", net.pressed == 7);
            label(N.leave, net.state == NetState::Connected ? "LEAVE" : "STOP HOSTING",
                  net.pressed == 4);
        } else {
            for (int i = 0; i < net.rooms && i < kNetRooms; i++)
                label(N.room[i], net.room_label[i], net.pressed == 10 + i);
            label(N.back, "BACK", net.pressed == 7);
            label(N.refresh, "REFRESH", net.pressed == 6);
        }
        label(N.close, "X", net.pressed == 5);
    }
    const float lh = font_line_height();
    font_draw_centred(b.x + b.w * 0.5f - (net.connected ? 8.0f : 0.0f),
                      b.y + b.h * 0.5f + lh * 0.22f, "NET", page);
}

void overlay_draw_loading(float w, float h, const char* title, float progress) {
    std::vector<float> v;
    // The board, then the page: the book's cover opened to a single plate.
    quad(v, 0, 0, w, h, kBook.board_dark);
    const float m = w * 0.06f;
    quad(v, m, m, w - 2 * m, h - 2 * m, kBook.board);
    const float p = w * 0.10f;
    quad(v, p, p, w - 2 * p, h - 2 * p, kBook.page);
    // The gold rules above and below the title, as the films' plates frame their words.
    const float rule_y = h * 0.30f;
    quad(v, p + w * 0.06f, rule_y, w - 2 * p - w * 0.12f, h * 0.0035f + 2, kBook.gold);
    quad(v, p + w * 0.06f, h * 0.72f, w - 2 * p - w * 0.12f, h * 0.0035f + 2, kBook.gold);
    // Progress: the trough, then the filled length in gold.
    const float bx = p + w * 0.12f, bw = w - 2 * p - w * 0.24f;
    const float by = h * 0.60f, bh = h * 0.012f + 3;
    quad(v, bx, by, bw, bh, kBook.board_light);
    if (progress > 0) quad(v, bx, by, bw * (progress > 1 ? 1 : progress), bh, kBook.gold);
    flush(v, w, h);

    // The title and the caption, in the serif, after the plates are drawn.
    font_set_screen(w, h);
    font_draw_centred(w * 0.5f, h * 0.40f, title, kBook.page_ink);
    font_draw_centred(w * 0.5f, h * 0.50f, "Loading the story...", kBook.board_light);
}

void overlay_draw_message(float w, float h, const char* title, const char* body) {
    std::vector<float> v;
    quad(v, 0, 0, w, h, kBook.board_dark);
    const float p = w * 0.12f;
    const float top = h * 0.28f;
    quad(v, p, top, w - 2 * p, h * 0.44f, kBook.page);
    quad(v, p, top, w - 2 * p, 5, kBook.gold);
    quad(v, p, top + h * 0.44f - 5, w - 2 * p, 5, kBook.gold);
    flush(v, w, h);

    font_set_screen(w, h);
    font_draw_centred(w * 0.5f, top + h * 0.14f, title, kBook.page_ink);
    // The body, wrapped to the plate by words.
    const float line = font_line_height();
    float y = top + h * 0.24f;
    std::string cur;
    const char* s = body;
    while (*s) {
        const char* sp = strchr(s, ' ');
        const size_t n = sp ? (size_t)(sp - s) : strlen(s);
        std::string word(s, n);
        std::string trial = cur.empty() ? word : cur + " " + word;
        if (font_width(trial.c_str()) > (w - 2 * p) * 0.86f && !cur.empty()) {
            font_draw_centred(w * 0.5f, y, cur.c_str(), kBook.page_ink);
            y += line;
            cur = word;
        } else {
            cur = trial;
        }
        if (!sp) break;
        s = sp + 1;
    }
    if (!cur.empty()) font_draw_centred(w * 0.5f, y, cur.c_str(), kBook.page_ink);
}

// ---------------------------------------------------------------------------
// The launcher's page and list. The serif is ASCII only (font.cpp bakes 32..126), so a
// string that does not fit is cut with "..." rather than left to run off the page.
// ---------------------------------------------------------------------------

namespace {

std::string fit(const char* text, float max_w) {
    std::string s = text ? text : "";
    if (max_w <= 0 || font_width(s.c_str()) <= max_w) return s;
    while (!s.empty() && font_width((s + "...").c_str()) > max_w) s.pop_back();
    return s + "...";
}

}  // namespace

ListLayout overlay_list_layout(float w, float h) {
    ListLayout L;
    L.m = (w < h ? w : h) * 0.035f;  // a margin that follows the short edge
    L.p = L.m * 2.0f;                // page inside the board inside the margin
    L.x0 = L.p + L.m;
    L.x1 = w - L.p - L.m;
    L.top = h * 0.27f;               // below the title, its rule and the hint
    L.row_h = h / 18.0f;
    if (L.row_h < 52.0f) L.row_h = 52.0f;  // a row is a touch target first
    L.visible = (int)((h - L.p - L.top - L.row_h * 0.6f) / L.row_h);
    if (L.visible < 3) L.visible = 3;
    return L;
}

void overlay_draw_page(float w, float h, const char* title, const char* hint) {
    const ListLayout L = overlay_list_layout(w, h);
    std::vector<float> v;
    quad(v, 0, 0, w, h, kBook.board_dark);
    quad(v, L.m, L.m, w - 2 * L.m, h - 2 * L.m, kBook.board);
    quad(v, L.p, L.p, w - 2 * L.p, h - 2 * L.p, kBook.page);
    // The gold rule under the title, as the films' plates frame their words.
    quad(v, L.x0, h * 0.165f, L.x1 - L.x0, 4.0f, kBook.gold);
    flush(v, w, h);

    font_set_screen(w, h);
    font_draw_centred(w * 0.5f, h * 0.135f, fit(title, L.x1 - L.x0).c_str(), kBook.page_ink);
    if (hint && *hint)
        font_draw_centred(w * 0.5f, h * 0.225f, fit(hint, L.x1 - L.x0).c_str(), kBook.board);
}

void overlay_draw_list(const std::vector<std::string>& labels, int active, int selected,
                       float w, float h) {
    const ListLayout L = overlay_list_layout(w, h);
    std::vector<float> v;
    for (size_t i = 0; i < labels.size(); i++) {
        if ((int)i != active && (int)i != selected) continue;
        // The row under a finger inverts into gold, as a held face button does.
        quad(v, L.x0, L.top + i * L.row_h, L.x1 - L.x0, L.row_h - 4.0f, kBook.gold);
    }
    flush(v, w, h);

    font_set_screen(w, h);
    const float baseline = 34.0f * 0.25f;  // the baked size, centred in the row
    for (size_t i = 0; i < labels.size(); i++) {
        const float y = L.top + i * L.row_h;
        font_draw(L.x0 + L.m, y + L.row_h * 0.5f + baseline,
                  fit(labels[i].c_str(), L.x1 - L.x0 - 2 * L.m).c_str(), kBook.page_ink);
    }
}

int overlay_list_row_at(float x, float y, int count, float w, float h) {
    const ListLayout L = overlay_list_layout(w, h);
    if (x < L.x0 || x > L.x1 || y < L.top) return -1;
    const int i = (int)((y - L.top) / L.row_h);
    return (i < 0 || i >= count) ? -1 : i;
}

void overlay_draw_credit(float w, float h) {
    const ListLayout L = overlay_list_layout(w, h);
    font_set_screen(w, h);
    const float lh = font_line_height();
    const char* credit = "BannedPenta01 AKA Jan Michael";
    const float tw = font_width(credit);
    const float fw = lh * 1.5f, fh = lh * 0.72f, gap = lh * 0.35f;
    const float y3 = h - L.p - lh * 0.9f;
    const float y2 = y3 - lh * 1.15f;
    const float y1 = y2 - lh * 1.15f;

    // The Puerto Rican flag beside the credit: five stripes, the blue triangle at
    // the hoist, a white star. Drawn because the serif has no emoji glyph.
    std::vector<float> v;
    const float fx = w * 0.5f - (tw + gap + fw) * 0.5f + tw + gap;
    const float fy = y1 - lh * 0.78f;
    const uint32_t red = 0xCE1126FFu, blue = 0x0076BCFFu, white = 0xFFFFFFFFu;
    for (int i = 0; i < 5; i++)
        quad(v, fx, fy + fh * i / 5.0f, fw, fh / 5.0f + 1.0f, i % 2 ? white : red);
    const float tri[6] = {fx, fy, fx, fy + fh, fx + fw * 0.42f, fy + fh * 0.5f};
    poly(v, tri, 3, blue);
    disc(v, fx + fw * 0.15f, fy + fh * 0.5f, fh * 0.09f, white, 10);
    flush(v, w, h);

    font_set_screen(w, h);
    font_draw(w * 0.5f - (tw + gap + fw) * 0.5f, y1, credit, kBook.page_ink);
    font_draw_centred(w * 0.5f, y2,
                      fit("Made with an AI agent, entirely on a phone - no PC was used.",
                          L.x1 - L.x0).c_str(),
                      kBook.board);
    font_draw_centred(w * 0.5f, y3,
                      fit("Fan-made project. Play only a disc image you own.",
                          L.x1 - L.x0).c_str(),
                      kBook.board);
}

void overlay_shutdown() {
    if (g_vbo) glDeleteBuffers(1, &g_vbo);
    if (g_vao) glDeleteVertexArrays(1, &g_vao);
    if (g_prog) glDeleteProgram(g_prog);
    g_vbo = g_vao = g_prog = 0;
    font_shutdown();
}

}  // namespace ui