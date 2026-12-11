// The Shrek-book overlay: the touch pad in a match, the menu's touch controls, and the
// app's own screens, drawn on top of the game's finished frame with a handful of GL ES
// calls.
//
// The look is the book DreamWorks opens both films with: a dark brown board, the page a
// pale parchment yellow, the lettering in a serif face and the cover's rules in gold.
// The pad needs no font -- the letter on a face button is a small GL glyph primitive --
// but the menu hints, the loading plate and the launcher use the baked serif.
//
// Everything here runs on the render thread with the renderer's GL context current,
// after gx::render_execute has presented the frame. The overlay binds the window
// framebuffer itself: the renderer leaves its EFB bound after a Present.
#pragma once
#include <string>
#include <vector>
#include "netplay.h"
#include "touch_input.h"
#include "ui_layout.h"

namespace ui {

// Builds the overlay's GL objects: one program, one dynamic vertex buffer. Called once,
// with the GL context current, after the renderer's own init.
bool overlay_init();

// Draws the pad at `alpha` (0..1) for a `w`x`h` surface, with `held` marking controls a
// finger is on. Called after the frame is presented, with the window framebuffer bound.
void overlay_draw(const OverlayLayout& L, float w, float h, float alpha, const TouchPad& pad);

// The menu's touch controls, drawn in place of the pad while a menu (not a match) is up:
// the A, B and START zones with their badges, a line of type saying where to drag, and,
// while a drag is in progress, a small vertical track at its anchor so the up/down
// navigation is visible. It stays up for as long as the menu does; the zones and the
// type are faint so the game's own list is still the thing being read.
void overlay_draw_menu(float w, float h, float alpha, const MenuGesture& menu);

// The NET plate and, when open, its panel. This is drawn after the pad and the menu in
// every scene, controller or not, so the button is always there to tap. The panel dims
// the game behind it and owns every touch while it is open.
void overlay_draw_net(const OverlayLayout& L, float w, float h, const NetView& net);

// The credit and disclaimer at the foot of the settings page: who made this
// frontend, and how (an AI agent, entirely on a phone). The flag beside the
// credit is drawn, not typeset -- the serif font bakes ASCII 32..126 only, so
// no emoji glyph exists to draw.
void overlay_draw_credit(float w, float h);

// The book plate the launcher shows while the game is loading: a parchment page with the
// gold rule, the title in the serif face and a progress bar, drawn the same way.
void overlay_draw_loading(float w, float h, const char* title, float progress);
void overlay_draw_message(float w, float h, const char* title, const char* body);

// The launcher's page: the board edge to edge, the parchment sheet on it, a title with
// the gold rule under it and a hint line -- the surface the list below sits on.
void overlay_draw_page(float w, float h, const char* title, const char* hint);

// One page of rows on that page. The draw and the hit test (overlay_list_row_at) both
// take their geometry from overlay_list_layout, so a row can never be drawn where it
// cannot be tapped. `active` is the row under a finger, `selected` one to letter in
// gold; either may be -1.
struct ListLayout {
    float m, p;      // the board margin and the page inset derived from it
    float top;       // y of the first row
    float row_h;     // one row's height
    float x0, x1;    // a row's horizontal extent
    int visible;     // rows that fit on the page
};
ListLayout overlay_list_layout(float w, float h);
void overlay_draw_list(const std::vector<std::string>& labels, int active, int selected,
                       float w, float h);
// The index of the row at a touch point, or -1; `count` is how many rows were drawn.
int overlay_list_row_at(float x, float y, int count, float w, float h);

void overlay_shutdown();

}  // namespace ui