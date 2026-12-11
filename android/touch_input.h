// The on-screen gamepad's layout for one screen size, the touch -> PadState mapping
// built on it, and the rule that decides when the pad belongs on screen at all.
//
// Drawing (frontend_render.cpp) and hit testing (TouchPad) both take their geometry
// from `OverlayLayout`, so a control can never be drawn somewhere it cannot be touched.
#pragma once
#include <cstdint>
#include "hw/pad.h"
#include "ui_layout.h"

namespace ui {

// The overlay's controls for a screen, in pixels. Built from the shorter screen edge so
// the pad keeps its proportion on any phone or tablet.
struct OverlayLayout {
    StickPad stick{};
    // The secondary (C) stick: small and faint, left of the face cluster, feeding the
    // pad's C-stick axes (the game reads them for rolls and camera).
    StickPad cstick{};
    CircleButton face[4]{};
    RectButton shoulders[2]{};
    // The Z button, a thin plate above the shoulders (set_z): the GameCube Z has no
    // place on an Xbox-style pad, and a stage or menu that asks for it needs one.
    RectButton z{};
    float pause_x = 0, pause_y = 0, pause_r = 0;
    // The always-visible NET plate, top right. It is drawn and hit-tested in every
    // scene, including menus and cutscenes, and it is never hidden with the pad.
    RectButton net{};

    static OverlayLayout for_screen(float w, float h);
};

// The Net panel, centred over the game. Every rectangle here is both drawn and hit
// tested, so a button cannot be painted somewhere its touch does not land. Only the
// page's own controls are drawn and live; the rest are still laid out.
struct NetPanelLayout {
    RectButton panel{};
    RectButton quick{};
    RectButton host{};
    RectButton join{};
    RectButton leave{};      // right half of the bottom row (Host page)
    RectButton leave_wide{}; // the whole bottom row (Main page)
    RectButton back{};       // left half of the bottom row (Host/Join pages)
    RectButton refresh{};    // right half of the bottom row (Join page)
    RectButton room[kNetRooms]{};
    RectButton close{};
    float title_y = 0;
    float body_y = 0;
};

inline NetPanelLayout net_panel_for(float w, float h, NetPage page = NetPage::Main) {
    const float s = (w < h ? w : h) / 1080.0f;
    const float pw = 880.0f * s, ph = 640.0f * s;
    const float x = (w - pw) * 0.5f, y = (h - ph) * 0.5f;
    const float m = 44.0f * s;
    const float bh = 76.0f * s, gap = 16.0f * s;
    NetPanelLayout N;
    N.panel = {x, y, pw, ph, 0, ""};
    N.title_y = y + 32.0f * s;
    N.body_y = y + 104.0f * s;
    const float ink_w = pw - 2.0f * m;
    const float half = (ink_w - gap) * 0.5f;
    float by = y + ph - m - bh;
    N.leave_wide = {x + m, by, ink_w, bh, 0, "LEAVE"};
    N.back = {x + m, by, half, bh, 0, "BACK"};
    N.leave = {x + m + half + gap, by, half, bh, 0, "LEAVE"};
    N.refresh = {x + m + half + gap, by, half, bh, 0, "REFRESH"};
    by -= bh + gap;
    N.host = {x + m, by, half, bh, 0, "HOST"};
    N.join = {x + m + half + gap, by, half, bh, 0, "JOIN"};
    by -= bh + gap;
    N.quick = {x + m, by, ink_w, bh, 0, "QUICK MATCH"};
    for (int i = 0; i < kNetRooms; i++)
        N.room[i] = {x + m, y + 200.0f * s + i * 78.0f * s, ink_w, 66.0f * s, 0, ""};
    N.close = {x + pw - 80.0f * s, y + 16.0f * s, 64.0f * s, 64.0f * s, 0, "X"};
    (void)page;  // all pages share one panel; the caller decides which controls are live
    return N;
}

// ---------------------------------------------------------------------------
// When the pad is shown. A pad over the main menu or a cutscene looks broken, and the
// game cannot be asked whether it is in a match, so the frontend infers it from what a
// frame drew:
//   * a fight draws a world through a perspective projection; the menus draw flat
//     orthographic art, and a 2D projection's type (proj[6]) is not perspective;
//   * a cutscene draws nothing at all through GX -- the movie player decodes into RAM
//     and is presented by render_present_cpu_xfb -- so no draws means no pad.
// Both directions are debounced, so a menu transition frame does not flash the pad.
class SceneWatch {
public:
    struct Hint {
        bool any_draws = false;
        bool perspective = false;
    };
    void observe(const Hint& h);
    void tick(float dt);
    // The scene stopped presenting GX frames (a movie, or the guest loading): the pad
    // does not belong over it. The next perspective frames bring it back as usual.
    void hide();

    bool in_match() const { return m_shown; }
    float weight() const { return m_weight; }
    bool touchable() const { return m_weight >= kTouchable; }

private:
    static constexpr int kEnterFrames = 6;   // perspective frames before the pad appears
    static constexpr int kExitFrames = 40;   // frames without gameplay before it goes
    static constexpr float kTouchable = 0.55f;
    static constexpr float kFadePerSec = 5.0f;

    int m_seen = 0;        // consecutive gameplay frames
    int m_missing = 0;     // consecutive non-gameplay frames
    bool m_shown = false;
    float m_weight = 0.0f;
};

// The menu gesture. In a menu the pad is hidden, and the whole screen is one floating
// stick: dragging up or down anywhere walks the list. A touch that never leaves the dead
// zone is a tap, and where it landed chooses the button: the right side (and the middle)
// is A, the left column is B and the strip across the top is START.
class MenuGesture {
public:
    void begin(int id, float x, float y, float w, float h);
    void move(int id, float x, float y);
    // Ends the touch; returns the PAD_* button a tap in this touch's zone asks for, or 0
    // when it was a drag and only navigated.
    uint16_t end(int id);
    void release_all();

    bool down() const { return m_down; }
    bool dragged() const { return m_dragged; }
    // The button this touch would press if it were released now, for the overlay's hint:
    // its zone, before the tap/drag decision is made.
    uint16_t zone() const { return m_zone; }
    float anchor_x() const { return m_ax; }
    float anchor_y() const { return m_ay; }
    float x() const { return m_x; }
    float y() const { return m_y; }

    // The stick this gesture makes, 0..255 on the vertical axis (128 centred); the
    // horizontal axis is always left centred, since a menu walks only up and down.
    void stick(uint8_t* sx, uint8_t* sy) const;

private:
    bool m_down = false, m_dragged = false;
    int m_id = -1;
    uint16_t m_zone = 0;
    float m_unit = 1080.0f;  // the screen's short edge, for the dead and full radii
    float m_ax = 0, m_ay = 0, m_x = 0, m_y = 0;
};

// Merge what the touch pad produced into the frame's pad: buttons OR, a deflected
// stick wins over an idle one, analog triggers take the stronger value. Every field
// is merged -- dropping the C-stick or the triggers here is exactly what made them do
// nothing on the phone.
inline void merge_touch_pad(PadState& p, const PadState& t) {
    p.buttons |= t.buttons;
    if (t.stick_x != 0x80 || t.stick_y != 0x80) { p.stick_x = t.stick_x; p.stick_y = t.stick_y; }
    if (t.cstick_x != 0x80 || t.cstick_y != 0x80) { p.cstick_x = t.cstick_x; p.cstick_y = t.cstick_y; }
    if (t.trig_l > p.trig_l) p.trig_l = t.trig_l;
    if (t.trig_r > p.trig_r) p.trig_r = t.trig_r;
}

class TouchPad {
public:
    // `L` is only used to decide whether this touch starts on the stick; the pointer
    // then owns the stick until it lifts, however far it travels.
    void begin(int id, float x, float y, const OverlayLayout& L);
    void move(int id, float x, float y);
    void end(int id);
    void release_all();
    bool any_touch() const { return m_count > 0; }

    // The pad state the touches make, on this layout.
    void fill(PadState& pad, const OverlayLayout& L) const;

private:
    struct Touch { int id = -1; float x = 0, y = 0; };
    static constexpr int kMaxTouches = 10;
    Touch m_touches[kMaxTouches];
    int m_count = 0;
    int m_stick_id = -1;   // the pointer steering the main stick, until it lifts
    int m_cstick_id = -1;  // and the one steering the secondary stick
};

}  // namespace ui