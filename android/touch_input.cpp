#include "touch_input.h"

namespace ui {

OverlayLayout OverlayLayout::for_screen(float w, float h) {
    OverlayLayout L;
    const float s = (w < h ? w : h) / 1080.0f;   // 1.0 at a 1080-wide short side
    const float side = 140.0f * s;      // clear a landscape navigation strip either side
    const float bottom = 80.0f * s;     // clear the bottom gesture area
    const float top = 120.0f * s;       // clear the status bar and any cutout
    const float stick_r = 184.0f * s;
    const float face_r = 66.0f * s;

    L.stick = {side + stick_r, h - bottom - stick_r, stick_r};

    // The arcade panel on the right: a row of shoulder plates, then a 2x2 block of
    // equal, well-spaced face buttons. A is the bottom-right one, nearest a resting
    // right thumb; B sits bottom-left, Y top-left, X top-right. The old diamond put
    // the rims on top of each other and pushed the cluster into the gesture edge.
    const float gap = face_r * 2.45f;   // centre spacing: a finger's width between rims
    const float cx = w - side - face_r - gap * 0.5f;
    const float cy = h - bottom - face_r - gap * 0.5f;
    face_buttons(cx, cy, face_r, gap, L.face);

    const float sw = gap * 0.92f;
    const float sh = face_r * 1.12f;
    const float sy = cy - gap * 0.5f - face_r - sh - 22.0f * s;
    L.shoulders[0] = {cx - gap * 0.5f - sw * 0.5f, sy, sw, sh, PAD_L, "L"};
    L.shoulders[1] = {cx + gap * 0.5f - sw * 0.5f, sy, sw, sh, PAD_R, "R"};

    // Z, in the space above the shoulder row: one wide, thin plate over both of them.
    {
        const float zw = L.shoulders[1].x + sw - L.shoulders[0].x;
        const float zh = sh * 0.72f;
        L.z = {L.shoulders[0].x, sy - zh - 12.0f * s, zw, zh, PAD_Z, "Z"};
    }

    // The secondary stick, between the main stick and the button panel, level with the
    // face buttons: small, so it reads as a hint rather than a second control, but far
    // from the main stick so two thumbs (or a thumb and a finger) can hold both. On a
    // narrow screen it shrinks to fit the gap rather than overlapping the main stick.
    {
        const float face_left = cx - gap * 0.5f - face_r;
        const float avail = face_left - (L.stick.cx + L.stick.r) - 48.0f * s;
        float cs_r = 92.0f * s;
        if (avail < cs_r * 2.0f) cs_r = avail * 0.5f;
        if (cs_r < 24.0f * s) cs_r = 24.0f * s;
        L.cstick = {face_left - 24.0f * s - cs_r, cy, cs_r};
    }

    // Start is deliberately out of the action: top centre, below the status bar, where
    // it cannot be caught by a thumb reaching for A.
    L.pause_r = 38.0f * s;
    L.pause_x = w * 0.5f;
    L.pause_y = top + L.pause_r;

    // NET: the one control that never leaves, in the top right corner below the
    // status bar. It clears the side gesture strip and does not sit under a thumb
    // reaching for A or R.
    L.net = {w - side - 168.0f * s, top + 4.0f * s, 168.0f * s, 64.0f * s, 0, "NET"};
    return L;
}

void SceneWatch::observe(const Hint& h) {
    const bool gameplay = h.any_draws && h.perspective;
    if (gameplay) {
        m_missing = 0;
        if (!m_shown && ++m_seen >= kEnterFrames) { m_shown = true; m_seen = 0; }
    } else {
        m_seen = 0;
        if (m_shown && ++m_missing >= kExitFrames) { m_shown = false; m_missing = 0; }
    }
}

void SceneWatch::tick(float dt) {
    const float target = m_shown ? 1.0f : 0.0f;
    const float step = kFadePerSec * dt;
    if (m_weight < target) m_weight = m_weight + step > target ? target : m_weight + step;
    else if (m_weight > target) m_weight = m_weight - step < target ? target : m_weight - step;
}

void SceneWatch::hide() {
    m_shown = false;
    m_seen = 0;
    m_missing = 0;
    m_weight = 0.0f;
}

void MenuGesture::begin(int id, float x, float y, float w, float h) {
    if (m_down) return;  // one finger drives a menu; a second one is ignored
    m_down = true;
    m_dragged = false;
    m_id = id;
    m_unit = w < h ? w : h;
    m_ax = m_x = x;
    m_ay = m_y = y;
    m_zone = menu_zone_at(menu_layout_for(w, h), x, y);
}

void MenuGesture::move(int id, float x, float y) {
    if (!m_down || id != m_id) return;
    m_x = x;
    m_y = y;
    if (m_dragged) return;
    const float dx = x - m_ax, dy = y - m_ay;
    // Leaving the dead zone makes this a drag for good: the finger may wander back
    // over the anchor afterwards without the release turning into a press.
    const float dead = m_unit * 0.015f;
    if (dx * dx + dy * dy > dead * dead) m_dragged = true;
}

uint16_t MenuGesture::end(int id) {
    if (!m_down || id != m_id) return 0;
    const uint16_t tap = m_dragged ? 0 : m_zone;
    m_down = false;
    m_dragged = false;
    m_id = -1;
    m_zone = 0;
    return tap;
}

void MenuGesture::release_all() {
    m_down = false;
    m_dragged = false;
    m_id = -1;
    m_zone = 0;
}

void MenuGesture::stick(uint8_t* sx, uint8_t* sy) const {
    *sx = *sy = 0x80;
    if (!m_down) return;
    // Menus walk on one axis, so only the vertical travel counts: a thumb that slants a
    // little on the way up must not also push the list sideways.
    const float dead = m_unit * 0.015f;  // a thumb resting: no drift
    const float full = m_unit * 0.09f;   // a short, comfortable drag, not a swipe
    const float dy = m_y - m_ay;
    const float len = dy < 0 ? -dy : dy;
    if (len <= dead) return;
    float mag = (len - dead) / (full - dead);
    if (mag > 1.0f) mag = 1.0f;
    // Up is a drag toward the top of the screen (negative dy), and the pad's vertical
    // axis is up-positive, so the sign is flipped.
    *sy = (uint8_t)(128.0f - (dy < 0 ? -1.0f : 1.0f) * mag * 127.0f);
}

void TouchPad::begin(int id, float x, float y, const OverlayLayout& L) {
    end(id);  // a re-used pointer id replaces its old touch
    if (m_count < kMaxTouches) m_touches[m_count++] = {id, x, y};
    // The stick is captured when a finger first lands on it, not re-found by distance
    // every frame: once a thumb is on the stick it owns it until it lifts, so pulling
    // past the rim is full deflection rather than a sudden recentre. The capture circle
    // is wider than the drawn well, because a thumb usually lands a little outside it.
    if (m_stick_id < 0) {
        const float dx = x - L.stick.cx, dy = y - L.stick.cy;
        const float capture = L.stick.r * 1.35f;
        if (dx * dx + dy * dy <= capture * capture) { m_stick_id = id; return; }
    }
    // The secondary stick captures the same way, and only a touch that did not take the
    // main stick can take it.
    if (m_cstick_id < 0 && L.cstick.r > 0) {
        const float dx = x - L.cstick.cx, dy = y - L.cstick.cy;
        const float capture = L.cstick.r * 1.35f;
        if (dx * dx + dy * dy <= capture * capture) m_cstick_id = id;
    }
}
void TouchPad::move(int id, float x, float y) {
    for (int i = 0; i < m_count; i++)
        if (m_touches[i].id == id) { m_touches[i].x = x; m_touches[i].y = y; return; }
}
void TouchPad::end(int id) {
    for (int i = 0; i < m_count; i++)
        if (m_touches[i].id == id) {
            m_touches[i] = m_touches[--m_count];
            if (m_stick_id == id) m_stick_id = -1;
            if (m_cstick_id == id) m_cstick_id = -1;
            return;
        }
}
void TouchPad::release_all() { m_count = 0; m_stick_id = -1; m_cstick_id = -1; }

void TouchPad::fill(PadState& pad, const OverlayLayout& L) const {
    pad.connected = true;
    pad.trig_l = pad.trig_r = 0;

    // The stick is the captured pointer, wherever it has since travelled. A thumb at
    // the rim, or well past it, stays the stick until it lifts.
    const Touch* stick = nullptr;
    if (m_stick_id >= 0) {
        for (int i = 0; i < m_count; i++)
            if (m_touches[i].id == m_stick_id) { stick = &m_touches[i]; break; }
    }
    if (stick) stick_from_touch(stick->x, stick->y, L.stick, 0.12f, &pad.stick_x, &pad.stick_y);
    else pad.stick_x = pad.stick_y = 0x80;

    const Touch* cstick = nullptr;
    if (m_cstick_id >= 0) {
        for (int i = 0; i < m_count; i++)
            if (m_touches[i].id == m_cstick_id) { cstick = &m_touches[i]; break; }
    }
    if (cstick && L.cstick.r > 0)
        stick_from_touch(cstick->x, cstick->y, L.cstick, 0.15f, &pad.cstick_x, &pad.cstick_y);
    else pad.cstick_x = pad.cstick_y = 0x80;

    // Buttons: each touch that lands on one holds it, so two thumbs press A and B at
    // once. A stick's pointer does not also press buttons when it travels over them.
    for (int i = 0; i < m_count; i++) {
        const Touch& t = m_touches[i];
        if (stick && &t == stick) continue;
        if (cstick && &t == cstick) continue;
        for (const CircleButton& b : L.face)
            if (hit_circle(t.x, t.y, b)) pad.buttons |= b.mask;
        for (const RectButton& b : L.shoulders) {
            if (!hit_rect(t.x, t.y, b)) continue;
            pad.buttons |= b.mask;
            // A shoulder plate is the whole analog trigger as well as its click: a game
            // that reads the L/R pressure (shielding) must see it from touch, not just
            // the digital bit.
            if (b.mask == PAD_L) pad.trig_l = 255;
            if (b.mask == PAD_R) pad.trig_r = 255;
        }
        if (hit_rect(t.x, t.y, L.z)) pad.buttons |= L.z.mask;
        const float dx = t.x - L.pause_x, dy = t.y - L.pause_y;
        if (L.pause_r > 0 && dx * dx + dy * dy <= L.pause_r * L.pause_r) pad.buttons |= PAD_START;
    }
}

}  // namespace ui