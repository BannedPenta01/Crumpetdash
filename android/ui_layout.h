// Touch overlay layouts and the Shrek-book theme's palette, shared by the Android
// frontend's renderer and its hit testing, so a control's drawn place and its touchable
// place can never drift apart.
#pragma once
#include <cstdint>

namespace ui {

// The book Shrek's opening pages are printed in: dark brown board and a pale yellow
// page, with a serif face. Every colour the overlay and launcher draw comes from here.
struct Palette {
    uint32_t page;        // pale parchment yellow, the page
    uint32_t page_ink;    // near-black brown ink on the page
    uint32_t board;       // dark brown cover
    uint32_t board_light; // lighter brown, a raised edge
    uint32_t board_dark;  // shadow line
    uint32_t gold;        // the gold rule and lettering on the cover
    uint32_t pressed;     // a button held down
};

constexpr Palette kBook{
    0xF2E4B8FFu,  // page
    0x2A1A0EFFu,  // page ink
    0x3B2314FFu,  // board
    0x5A3A22FFu,  // board light
    0x241407FFu,  // board dark
    0xC9A227FFu,  // gold
    0x7A5230FFu,  // pressed
};

// A round button on the right-hand pad (A/B/X/Y), in screen pixels.
struct CircleButton {
    float x, y, r;
    uint16_t mask;    // PAD_* bit this button sets
    const char* face; // its letter
};

// The arcade button panel: a two-by-two block, larger than the old overlapping diamond
// and with a finger's width between the rims. A sits at the bottom right, where a right
// thumb rests; B is bottom left, Y top left and X top right. `gap` is the distance
// between the centres of neighbouring buttons, so it must be at least 2*r.
inline void face_buttons(float cx, float cy, float r, float gap, CircleButton out[4]) {
    const float h = gap * 0.5f;
    out[0] = {cx - h, cy - h, r, 0x0800, "Y"};
    out[1] = {cx + h, cy - h, r, 0x0400, "X"};
    out[2] = {cx - h, cy + h, r, 0x0200, "B"};
    out[3] = {cx + h, cy + h, r, 0x0100, "A"};
}

// The stick's home and travel, lower left.
struct StickPad { float cx, cy, r; };

// Shoulder and system buttons along the top.
struct RectButton { float x, y, w, h; uint16_t mask; const char* label; };

// The menu's three tap zones: a START strip across the top, B down the left, and A over
// everything else (the right side and the middle, where a menu's list usually is). The
// whole screen still drags for navigation; a touch that moves is a drag, not a tap, so
// the zones only decide what a still touch on release is. Drawing (overlay.cpp) and hit
// testing (MenuGesture) both take their geometry from here.
struct MenuLayout {
    float w, h;
    float start_h;  // the top strip's height
    float b_w;      // the left column's width
};

inline MenuLayout menu_layout_for(float w, float h) {
    return {w, h, h * 0.16f, w * 0.30f};
}

// The PAD_* button a still touch at (x, y) is: Start, B, or A. Masks match hw/pad.h
// (kept as literals here so this header stays independent of the runtime).
inline uint16_t menu_zone_at(const MenuLayout& m, float x, float y) {
    if (y < m.start_h) return 0x1000;  // START
    if (x < m.b_w) return 0x0200;      // B
    return 0x0100;                     // A
}

// Whether a point is inside a control, for touch routing. Square distance avoids a
// sqrt on every move; the radius check is on the squared radius.
inline bool hit_circle(float px, float py, const CircleButton& b) {
    const float dx = px - b.x, dy = py - b.y;
    return dx * dx + dy * dy <= b.r * b.r;
}
inline bool hit_rect(float px, float py, const RectButton& b) {
    return px >= b.x && px <= b.x + b.w && py >= b.y && py <= b.y + b.h;
}

// A stick position from a touch: the vector from the pad's centre, clamped to its
// radius and scaled to the 0..255 axis the pad reports (128 centred), with a small dead
// zone so a resting thumb never drifts the character.
//
// The pad's vertical axis is *up-positive*: the runtime's input map builds `stick_y` as
// `up - down` and its byte form puts up above 128 (see input_map.cpp). Screen y grows
// downward, so the sign is flipped here. Getting this backwards steers the character
// into the ground when a thumb pushes up.
inline void stick_from_touch(float px, float py, const StickPad& s, float deadzone,
                             uint8_t* out_x, uint8_t* out_y) {
    float dx = px - s.cx, dy = py - s.cy;
    const float len = dx * dx + dy * dy > 0 ? __builtin_sqrtf(dx * dx + dy * dy) : 0.0f;
    const float dead = s.r * deadzone;
    if (len <= dead) { *out_x = 0x80; *out_y = 0x80; return; }
    float nx = dx / len, ny = dy / len;
    float mag = (len - dead) / (s.r - dead);
    if (mag > 1.0f) mag = 1.0f;
    // Fingers do not stop exactly on the rim; a thumb parked at the edge would
    // otherwise wobble between 126 and 127 and tick the stick every frame. Snap the
    // last few percent to full deflection so a held edge is a steady full tilt.
    if (mag > 0.95f) mag = 1.0f;
    *out_x = (uint8_t)(128.0f + nx * mag * 127.0f);
    *out_y = (uint8_t)(128.0f - ny * mag * 127.0f);
}

// Which page of the NET panel is up. The layout, the drawing and the hit testing all
// take it, so a button is never drawn on one page and tapped on another.
enum class NetPage : uint8_t { Main, Host, Join };

// Rooms the Join page lists at once.
constexpr int kNetRooms = 4;

}  // namespace ui
