/* An empty guest, for building the phone frontend without a disc image.
 *
 * recomp.py writes the same objects from the game's DOL: the function table the runtime
 * dispatches through, the interior-entry tables, the code range, and the module tables.
 * With all of them empty, libsuperslam links and loads and its shell runs, but there is
 * no guest code to start: this is a compile-and-link check for android/ (and a way to
 * see the activity's own start-up in logcat), not a game. tools/build_android.py uses it
 * only for its `check` target.
 */
#include "recomp.h"

const RecompFunc g_recomp_funcs[] = {{0, 0, 0}};
const uint32_t g_recomp_func_count = 0;

const RecompInterior* const g_recomp_interiors[] = {0};

const uint32_t g_recomp_code_base = 0;
const uint32_t g_recomp_code_end = 0;

const RecompModule g_recomp_modules[] = {{0, 0, 0, 0, 0, 0}};
const uint32_t g_recomp_module_count = 0;

const RecompRel g_recomp_rels[] = {{0, 0, 0, {{0, 0, 0, 0}}}};
const uint32_t g_recomp_rel_count = 0;

/* The SDK's own OSSaveContext, which hle_OSSaveContext calls to write the context out.
   In a real build this is a recompiled guest function. */
void orig_OSSaveContext(CPU* c) { (void)c; }
