// A serif text renderer for the launcher and the in-match overlays: glyphs baked from a
// TrueType face into one alpha atlas, drawn as textured quads.
//
// The face is the system's Noto Serif, which every Android since 7.0 carries: a
// Times-family serif, which is the letterform the Shrek films' book pages use. Reading
// it from /system/fonts rather than bundling it keeps the APK free of a font licence and
// means the text matches the platform's own serif. If it is missing, the renderer falls
// back to whatever serif the system names, and if none of those work, to no text (the
// book plate and the pad do not need lettering to be usable).
#pragma once
#include <cstdint>

namespace ui {

// Bakes the face at `px`, atlas sized for ASCII 32..126. Call once, with the GL context
// current and after the GL functions are loaded. Returns false when no face could be
// read; text drawing then does nothing.
bool font_init(float px);
void font_shutdown();

// The line height at the baked size, for laying out a page.
float font_line_height();

// The surface size the shader projects into. Called by whoever owns the frame, before
// drawing text.
void font_set_screen(float w, float h);

// Draws `text` at `x`,`y` (the baseline's left end), in `rgba`, into the current frame.
// Returns the advance in pixels, so a caller can centre or chain runs.
float font_draw(float x, float y, const char* text, uint32_t rgba);

// Draws a run centred on `cx`.
void font_draw_centred(float cx, float y, const char* text, uint32_t rgba);

// The width `text` would occupy, without drawing it.
float font_width(const char* text);

}  // namespace ui