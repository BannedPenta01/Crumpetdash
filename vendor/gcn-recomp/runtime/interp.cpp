// A PowerPC interpreter for guest code that has no recompiled function: the
// loadable stage modules this game copies into RAM (0x810xxxxx) and calls through
// pointers. They are position-independent -- internal branches are PC-relative and
// everything else is reached through pointers -- so interpreting the bytes where
// they lie is sound, and a branch or indirect call into the recompiled game goes
// back through call_indirect like any other call.
//
// The semantics mirror vendor/gcn-recomp/recomp/ppc.py instruction for
// instruction (same CR/XER/FPRF bookkeeping, same load/store forms through the
// recomp.h macros, same hle_* helpers for the machine instructions), because the
// module code must observe the same machine the recompiled game does. Calls are
// tracked on a local return stack rather than by LR alone: an external call
// through call_indirect lets recompiled code overwrite LR, while PPC semantics
// for the module's own keyed returns survive in the stack. A tail branch to
// recompiled code consumes the current frame, as it does on hardware.
//
// cost: far slower than recompiled code, which is fine -- these modules are
// stage setup and per-frame script glue, not the inner loop. A generous
// instruction budget turns a wild pointer into a named fatal instead of a hang.
#include "runtime.h"
#include "modules.h"
#include <cmath>
#include <cstring>

namespace {

int32_t sx16(uint32_t i) { return (int32_t)(int16_t)(i & 0xFFFF); }
int32_t sx12(uint32_t i) { return (int32_t)(int32_t)((i & 0xFFF) << 20) >> 20; }

uint32_t mask32(int mb, int me) {
    if (mb <= me) return (0xFFFFFFFFu >> mb) & ((0xFFFFFFFFu << (31 - me)) & 0xFFFFFFFFu);
    return ((0xFFFFFFFFu >> mb) | ((0xFFFFFFFFu << (31 - me)) & 0xFFFFFFFFu)) & 0xFFFFFFFFu;
}

bool is_recompiled(uint32_t a) {
    // The same bucket lookup as call_fn (cpu.cpp's fn_lookup is file-local).
    auto lookup = [](uint32_t x) -> bool {
        RecompFn* b = g_fn_buckets[x >> 20];
        return b && b[(x & 0xFFFFFu) >> 2] != nullptr;
    };
    if (lookup(a)) return true;
    const uint32_t canon = modules_canon(a);
    return canon != a && lookup(canon);
}

[[noreturn]] void bad_insn(uint32_t pc, uint32_t insn, uint32_t entry) {
    fatal("interp: unimplemented instruction %08X at %08X (entered at %08X)", insn, pc, entry);
}

}  // namespace

void interp_call(CPU* c, uint32_t entry) {
    uint32_t stack[256];
    int sp = 0;
    uint32_t pc = entry;
    uint64_t budget = 100000000ull;

    auto frame_return = [&]() -> bool {
        // True when the interpreter is done (the outermost frame returned).
        if (sp == 0) return true;
        pc = stack[--sp];
        return false;
    };

    for (;;) {
        if (--budget == 0)
            fatal("interp: no return after 100M instructions (entry %08X, pc %08X)", entry, pc);
        const uint32_t i = LD32(pc);
        const uint32_t npc = pc + 4;
        const int op = (int)(i >> 26);
        const int d = (int)((i >> 21) & 31);
        const int a = (int)((i >> 16) & 31);
        const int b = (int)((i >> 11) & 31);
        const int cc = (int)((i >> 6) & 31);
        const int rc = (int)(i & 1);
        auto ea_d = [&](int ra, int32_t disp) -> uint32_t {
            return ra ? c->r[ra] + (uint32_t)disp : (uint32_t)disp;
        };
        auto ea_x = [&](int ra, int rb) -> uint32_t {
            return ra ? c->r[ra] + c->r[rb] : c->r[rb];
        };
        auto set_cr0 = [&](uint32_t v) { c->cr[0] = CMPS((int32_t)v, 0); };
        auto set_cr1 = [&] {
            if (rc) c->cr[1] = (uint8_t)(FPSCR_READ(c) >> 28);
        };
        auto bo_cond = [&](int bo, int bi) -> bool {
            bool cond = true;
            if (!(bo & 0x04)) {
                c->ctr--;
                cond = (bo & 0x02) ? (c->ctr == 0) : (c->ctr != 0);
            }
            if (!(bo & 0x10)) {
                const bool bit = CRB(bi) != 0;
                cond = cond && ((bo & 0x08) ? bit : !bit);
            }
            return cond;
        };
        // A taken branch to `target` (link already applied by the caller when the
        // instruction has LK): recompiled target -> call it; tail (no link) frame
        // returns after it; linked external falls through to npc; internal jumps.
        auto branch_to = [&](uint32_t target, bool link) -> bool {
            if (is_recompiled(target)) {
                call_indirect(c, target);
                if (!link) return frame_return();
                pc = npc;
                return false;
            }
            if (link) {
                if (sp < 256) stack[sp++] = npc;
                else fatal("interp: call stack overflow at %08X (entry %08X)", pc, entry);
            }
            if (target <= pc) IRQ_CHECK();
            pc = target;
            return false;
        };

        switch (op) {
        case 14:  // addi
            c->r[d] = a ? c->r[a] + (uint32_t)sx16(i) : (uint32_t)sx16(i);
            pc = npc;
            break;
        case 15:  // addis
            c->r[d] = (a ? c->r[a] : 0) + ((i & 0xFFFFu) << 16);
            pc = npc;
            break;
        case 12:
        case 13: {  // addic / addic.
            const uint64_t t = (uint64_t)c->r[a] + (uint32_t)sx16(i);
            c->r[d] = (uint32_t)t;
            c->xer_ca = (uint8_t)(t >> 32);
            if (op == 13) set_cr0(c->r[d]);
            pc = npc;
            break;
        }
        case 8: {  // subfic
            const uint64_t t = (uint64_t)(uint32_t)~c->r[a] + (uint32_t)sx16(i) + 1;
            c->r[d] = (uint32_t)t;
            c->xer_ca = (uint8_t)(t >> 32);
            pc = npc;
            break;
        }
        case 7:  // mulli
            c->r[d] = (uint32_t)((int32_t)c->r[a] * sx16(i));
            pc = npc;
            break;
        case 11:  // cmpi
            c->cr[d >> 2] = CMPS((int32_t)c->r[a], sx16(i));
            pc = npc;
            break;
        case 10:  // cmpli
            c->cr[d >> 2] = CMPU(c->r[a], i & 0xFFFFu);
            pc = npc;
            break;
        case 24:  // ori (nop when all fields zero)
            if (!(d == 0 && a == 0 && (i & 0xFFFFu) == 0)) c->r[a] = c->r[d] | (i & 0xFFFFu);
            pc = npc;
            break;
        case 25:  // oris
            c->r[a] = c->r[d] | ((i & 0xFFFFu) << 16);
            pc = npc;
            break;
        case 26:  // xori
            c->r[a] = c->r[d] ^ (i & 0xFFFFu);
            pc = npc;
            break;
        case 27:  // xoris
            c->r[a] = c->r[d] ^ ((i & 0xFFFFu) << 16);
            pc = npc;
            break;
        case 28:  // andi.
            c->r[a] = c->r[d] & (i & 0xFFFFu);
            set_cr0(c->r[a]);
            pc = npc;
            break;
        case 29:  // andis.
            c->r[a] = c->r[d] & ((i & 0xFFFFu) << 16);
            set_cr0(c->r[a]);
            pc = npc;
            break;
        case 21: {  // rlwinm
            const int sh = b, mb = cc, me = (int)((i >> 1) & 31);
            const uint32_t m = mask32(mb, me);
            c->r[a] = ((sh ? ROTL(c->r[d], sh) : c->r[d]) & m);
            if (rc) set_cr0(c->r[a]);
            pc = npc;
            break;
        }
        case 23: {  // rlwnm
            const uint32_t m = mask32(cc, (int)((i >> 1) & 31));
            c->r[a] = ROTL(c->r[d], c->r[b] & 31) & m;
            if (rc) set_cr0(c->r[a]);
            pc = npc;
            break;
        }
        case 20: {  // rlwimi
            const uint32_t m = mask32(cc, (int)((i >> 1) & 31));
            c->r[a] = (ROTL(c->r[d], b) & m) | (c->r[a] & ~m);
            if (rc) set_cr0(c->r[a]);
            pc = npc;
            break;
        }
        case 32: case 33: case 34: case 35: case 40: case 41: case 42: case 43:  // int loads D
        case 36: case 37: case 38: case 39: case 44: case 45: {                  // int stores D
            const uint32_t ea = ea_d(a, sx16(i));
            const bool upd = (op & 1) != 0;
            switch (op & ~1) {
            case 32: c->r[d] = LD32(ea); break;
            case 34: c->r[d] = LD8(ea); break;
            case 40: c->r[d] = LD16(ea); break;
            case 42: c->r[d] = (uint32_t)(int32_t)(int16_t)LD16(ea); break;
            case 36: ST32(ea, c->r[d]); break;
            case 38: ST8(ea, c->r[d]); break;
            case 44: ST16(ea, c->r[d]); break;
            default: bad_insn(pc, i, entry);
            }
            if (upd) c->r[a] = ea;
            pc = npc;
            break;
        }
        case 46: {  // lmw
            const uint32_t ea = ea_d(a, sx16(i));
            for (int n = d; n < 32; n++) c->r[n] = LD32(ea + (n - d) * 4);
            pc = npc;
            break;
        }
        case 47: {  // stmw
            const uint32_t ea = ea_d(a, sx16(i));
            for (int n = d; n < 32; n++) ST32(ea + (n - d) * 4, c->r[n]);
            pc = npc;
            break;
        }
        case 48: case 49: {  // lfs / lfsu
            const uint32_t ea = ea_d(a, sx16(i));
            const double v = LDF32(ea);
            c->f[d].d = v;
            c->ps1[d] = v;
            if (op == 49) c->r[a] = ea;
            pc = npc;
            break;
        }
        case 50: case 51: {  // lfd / lfdu
            const uint32_t ea = ea_d(a, sx16(i));
            c->f[d].u = LD64(ea);
            if (op == 51) c->r[a] = ea;
            pc = npc;
            break;
        }
        case 52: case 53: {  // stfs / stfsu
            const uint32_t ea = ea_d(a, sx16(i));
            STF32(ea, c->f[d].d);
            if (op == 53) c->r[a] = ea;
            pc = npc;
            break;
        }
        case 54: case 55: {  // stfd / stfdu
            const uint32_t ea = ea_d(a, sx16(i));
            ST64(ea, c->f[d].u);
            if (op == 55) c->r[a] = ea;
            pc = npc;
            break;
        }
        case 56: case 57: case 60: case 61: {  // psq_l/lu/st/stu
            const uint32_t ea = ea_d(a, sx12(i));
            const int w = (int)((i >> 15) & 1);
            const int gq = (int)((i >> 12) & 7);
            if (op == 56 || op == 57) psq_load(c, ea, d, w, gq);
            else psq_store(c, ea, d, w, gq);
            if (op == 57 || op == 61) c->r[a] = ea;
            pc = npc;
            break;
        }
        case 16: {  // bc
            const int bo = (int)((i >> 21) & 31), bi = (int)((i >> 16) & 31);
            int32_t bd = sx16(i & 0xFFFCu);
            const uint32_t target = (i & 2) ? (uint32_t)bd : pc + (uint32_t)bd;
            if (bo_cond(bo, bi)) {
                if (i & 1) c->lr = npc;
                if (branch_to(target, (i & 1) != 0)) return;
            } else {
                pc = npc;
            }
            break;
        }
        case 18: {  // b / bl
            uint32_t li = i & 0x03FFFFFCu;
            if (li & 0x02000000u) li -= 0x04000000u;
            const uint32_t target = (i & 2) ? li : pc + li;
            if (i & 1) c->lr = npc;
            if (branch_to(target, (i & 1) != 0)) return;
            break;
        }
        case 17:  // sc
            hle_sc(c, pc);
            pc = npc;
            break;
        case 3:  // twi
            hle_trap(c, pc, i);
            pc = npc;
            break;
        case 19: {  // branch-common and CR/XER moves
            const int xo = (int)((i >> 1) & 0x3FF);
            const int bo = (int)((i >> 21) & 31), bi = (int)((i >> 16) & 31);
            if (xo == 16 || xo == 528) {  // blr/bclrl, bctr/bcctr
                if (!bo_cond(bo, bi)) {
                    pc = npc;
                    break;
                }
                const uint32_t target = (xo == 16) ? c->lr : c->ctr;
                const bool link = (i & 1) != 0;
                if (xo == 16) {
                    if (link) c->lr = npc;
                    if (frame_return()) return;
                    break;
                }
                if (link) c->lr = npc;
                if (branch_to(target, link)) return;
                break;
            }
            switch (xo) {
            case 0:  // mcrf
                c->cr[d >> 2] = c->cr[a >> 2];
                break;
            case 150:  // isync
                break;
            case 50:  // rfi: hand to the runtime's context machinery, then stop
                hle_rfi(c, pc);
                bad_insn(pc, i, entry);
            case 257: SET_CRB(d, CRB(a) & CRB(b)); break;
            case 449: SET_CRB(d, CRB(a) | CRB(b)); break;
            case 193: SET_CRB(d, CRB(a) ^ CRB(b)); break;
            case 225: SET_CRB(d, !(CRB(a) & CRB(b))); break;
            case 33:  SET_CRB(d, !(CRB(a) | CRB(b))); break;
            case 289: SET_CRB(d, !(CRB(a) ^ CRB(b))); break;
            case 129: SET_CRB(d, CRB(a) & !CRB(b)); break;
            case 417: SET_CRB(d, CRB(a) | !CRB(b)); break;
            default: bad_insn(pc, i, entry);
            }
            pc = npc;
            break;
        }
        case 59: {  // single-precision A-form
            const int xo5 = (int)((i >> 1) & 0x1F);
            const double fa = c->f[a].d, fb = c->f[b].d, fc = c->f[cc].d;
            double v;
            switch (xo5) {
            case 18: v = fa / fb; break;
            case 20: v = fa - fb; break;
            case 21: v = fa + fb; break;
            case 25: v = fa * fc; break;
            case 24: v = 1.0 / fb; break;
            case 28: v = std::fma(fa, fc, -fb); break;
            case 29: v = std::fma(fa, fc, fb); break;
            case 30: v = -std::fma(fa, fc, -fb); break;
            case 31: v = -std::fma(fa, fc, fb); break;
            default: bad_insn(pc, i, entry);
            }
            v = (double)(float)v;
            c->f[d].d = v;
            c->ps1[d] = v;
            c->fprf_v = v;
            c->fprf_pending = 2;
            set_cr1();
            pc = npc;
            break;
        }
        case 63: {  // double-precision and FPSCR moves
            const int xo5 = (int)((i >> 1) & 0x1F);
            const int xo = (int)((i >> 1) & 0x3FF);
            const double fa = c->f[a].d, fb = c->f[b].d, fc = c->f[cc].d;
            double v;
            switch (xo5) {
            case 18: case 20: case 21: case 25: case 26: case 28: case 29: case 30: case 31: {
                switch (xo5) {
                case 18: v = fa / fb; break;
                case 20: v = fa - fb; break;
                case 21: v = fa + fb; break;
                case 25: v = fa * fc; break;
                case 26: v = 1.0 / std::sqrt(fb); break;
                case 28: v = std::fma(fa, fc, -fb); break;
                case 29: v = std::fma(fa, fc, fb); break;
                case 30: v = -std::fma(fa, fc, -fb); break;
                default: v = -std::fma(fa, fc, fb); break;
                }
                c->f[d].d = v;
                c->fprf_v = v;
                c->fprf_pending = 1;
                set_cr1();
                break;
            }
            case 23:  // fsel
                c->f[d].d = (fa >= 0.0) ? fc : fb;
                set_cr1();
                break;
            case 22:  // fsqrt (not on Gekko)
                v = std::sqrt(fb);
                c->f[d].d = v;
                c->fprf_v = v;
                c->fprf_pending = 1;
                set_cr1();
                break;
            default:
                switch (xo) {
                case 0: case 32:  // fcmpu / fcmpo
                    c->cr[d >> 2] = FCMP(fa, fb);
                    break;
                case 12:  // frsp
                    v = (double)(float)fb;
                    c->f[d].d = v;
                    c->ps1[d] = v;
                    c->fprf_v = v;
                    c->fprf_pending = 2;
                    set_cr1();
                    break;
                case 14:  // fctiw
                    c->f[d].u = 0xFFF8000000000000ull | (uint32_t)FCTIW(c, fb);
                    set_cr1();
                    break;
                case 15:  // fctiwz
                    c->f[d].u = 0xFFF8000000000000ull | (uint32_t)FCTIWZ(fb);
                    set_cr1();
                    break;
                case 72:  // fmr
                    c->f[d].u = c->f[b].u;
                    set_cr1();
                    break;
                case 40:  // fneg
                    c->f[d].u = c->f[b].u ^ 0x8000000000000000ull;
                    set_cr1();
                    break;
                case 264:  // fabs
                    c->f[d].u = c->f[b].u & 0x7FFFFFFFFFFFFFFFull;
                    set_cr1();
                    break;
                case 136:  // fnabs
                    c->f[d].u = c->f[b].u | 0x8000000000000000ull;
                    set_cr1();
                    break;
                case 583:  // mffs
                    c->f[d].u = 0xFFF8000000000000ull | FPSCR_READ(c);
                    set_cr1();
                    break;
                case 711: {  // mtfsf
                    const int fm = (int)((i >> 17) & 0xFF);
                    uint32_t m = 0;
                    for (int k = 0; k < 8; k++)
                        if (fm & (0x80 >> k)) m |= 0xF0000000u >> (4 * k);
                    hle_set_fpscr(c, (FPSCR_READ(c) & ~m) | ((uint32_t)c->f[b].u & m));
                    set_cr1();
                    break;
                }
                case 134: {  // mtfsfi
                    const int crf = d >> 2;
                    const uint32_t imm = (i >> 12) & 0xF;
                    const int sh = 28 - 4 * crf;
                    hle_set_fpscr(c, (FPSCR_READ(c) & ~(0xFu << sh)) | (imm << sh));
                    set_cr1();
                    break;
                }
                case 38:  // mtfsb1
                    hle_set_fpscr(c, FPSCR_READ(c) | (0x80000000u >> d));
                    set_cr1();
                    break;
                case 70:  // mtfsb0
                    hle_set_fpscr(c, FPSCR_READ(c) & ~(0x80000000u >> d));
                    set_cr1();
                    break;
                case 64:  // mcrfs
                    c->cr[d >> 2] = (uint8_t)((FPSCR_READ(c) >> (28 - 4 * (a >> 2))) & 0xF);
                    break;
                default:
                    bad_insn(pc, i, entry);
                }
                break;
            }
            pc = npc;
            break;
        }
        case 4: {  // paired singles
            const int xo5 = (int)((i >> 1) & 0x1F);
            const int xo6 = (int)((i >> 1) & 0x3F);
            const int xo = (int)((i >> 1) & 0x3FF);
            if (xo6 == 6 || xo6 == 7 || xo6 == 38 || xo6 == 39) {  // psq_lx/stx/lux/stux
                const uint32_t ea = ea_x(a, b);
                const int w = (int)((i >> 10) & 1);
                const int gq = (int)((i >> 7) & 7);
                if (xo6 == 6 || xo6 == 38) psq_load(c, ea, d, w, gq);
                else psq_store(c, ea, d, w, gq);
                if (xo6 == 38 || xo6 == 39) c->r[a] = ea;
                pc = npc;
                break;
            }
            const double A0 = c->f[a].d, A1 = c->ps1[a];
            const double B0 = c->f[b].d, B1 = c->ps1[b];
            const double C0 = c->f[cc].d, C1 = c->ps1[cc];
            double v0 = 0, v1 = 0;
            bool rnd = true, have = true;
            switch (xo5) {
            case 18: v0 = A0 / B0; v1 = A1 / B1; break;
            case 20: v0 = A0 - B0; v1 = A1 - B1; break;
            case 21: v0 = A0 + B0; v1 = A1 + B1; break;
            case 25: v0 = A0 * C0; v1 = A1 * C1; break;
            case 24: v0 = 1.0 / B0; v1 = 1.0 / B1; break;
            case 26: v0 = 1.0 / std::sqrt(B0); v1 = 1.0 / std::sqrt(B1); break;
            case 23: v0 = (A0 >= 0.0) ? C0 : B0; v1 = (A1 >= 0.0) ? C1 : B1; rnd = false; break;
            case 28: v0 = std::fma(A0, C0, -B0); v1 = std::fma(A1, C1, -B1); break;
            case 29: v0 = std::fma(A0, C0, B0); v1 = std::fma(A1, C1, B1); break;
            case 30: v0 = -std::fma(A0, C0, -B0); v1 = -std::fma(A1, C1, -B1); break;
            case 31: v0 = -std::fma(A0, C0, B0); v1 = -std::fma(A1, C1, B1); break;
            case 10: v0 = A0 + B1; v1 = C1; break;   // ps_sum0
            case 11: v0 = C0; v1 = A0 + B1; break;   // ps_sum1
            case 12: v0 = A0 * C0; v1 = A1 * C0; break;  // ps_muls0
            case 13: v0 = A0 * C1; v1 = A1 * C1; break;  // ps_muls1
            case 14: v0 = std::fma(A0, C0, B0); v1 = std::fma(A1, C0, B1); break;  // ps_madds0
            case 15: v0 = std::fma(A0, C1, B0); v1 = std::fma(A1, C1, B1); break;  // ps_madds1
            default: have = false; break;
            }
            if (have) {
                if (rnd) {
                    v0 = (double)(float)v0;
                    v1 = (double)(float)v1;
                    c->fprf_v = v0;
                    c->fprf_pending = 2;
                }
                c->f[d].d = v0;
                c->ps1[d] = v1;
                set_cr1();
                pc = npc;
                break;
            }
            switch (xo) {
            case 0: case 32: c->cr[d >> 2] = FCMP(A0, B0); break;
            case 64: case 96: c->cr[d >> 2] = FCMP(A1, B1); break;
            case 40: c->f[d].d = -B0; c->ps1[d] = -B1; set_cr1(); break;
            case 72: c->f[d].d = B0; c->ps1[d] = B1; set_cr1(); break;
            case 136: c->f[d].d = -std::fabs(B0); c->ps1[d] = -std::fabs(B1); set_cr1(); break;
            case 264: c->f[d].d = std::fabs(B0); c->ps1[d] = std::fabs(B1); set_cr1(); break;
            case 528: c->f[d].d = A0; c->ps1[d] = B0; set_cr1(); break;
            case 560: c->f[d].d = A0; c->ps1[d] = B1; set_cr1(); break;
            case 592: c->f[d].d = A1; c->ps1[d] = B0; set_cr1(); break;
            case 624: c->f[d].d = A1; c->ps1[d] = B1; set_cr1(); break;
            case 1014: hle_dcbz_l(c, ea_x(a, b)); break;
            default: bad_insn(pc, i, entry);
            }
            pc = npc;
            break;
        }
        case 31: {  // X-form
            const int xo = (int)((i >> 1) & 0x3FF);
            const int xo9 = (int)((i >> 1) & 0x1FF);
            const int oe = (int)((i >> 10) & 1);
            const uint32_t S = c->r[d], A = c->r[a], B = c->r[b];
            auto logic = [&](uint32_t v) {
                c->r[a] = v;
                if (rc) set_cr0(v);
            };
            bool done = true;
            switch (xo9) {
            case 266: {  // add
                const uint32_t r = A + B;
                c->r[d] = r;
                if (oe) SET_OV(((A ^ r) & (B ^ r)) >> 31);
                break;
            }
            case 40: {  // subf: rD = rB - rA
                const uint32_t x = ~A, y = B, r = y - A;
                c->r[d] = r;
                if (oe) SET_OV(((x ^ r) & (y ^ r)) >> 31);
                break;
            }
            case 10: case 138: case 202: case 234: case 8: case 136: case 200: case 232: {
                // carry forms: (x, y, carry-in) exactly as the translator spells them
                uint32_t x, y, ci;
                switch (xo9) {
                case 10: x = A; y = B; ci = 0; break;
                case 138: x = A; y = B; ci = c->xer_ca; break;
                case 202: x = A; y = 0; ci = c->xer_ca; break;
                case 234: x = A; y = 0xFFFFFFFFu; ci = c->xer_ca; break;
                case 8: x = ~A; y = B; ci = 1; break;
                case 136: x = ~A; y = B; ci = c->xer_ca; break;
                case 200: x = ~A; y = 0; ci = c->xer_ca; break;
                default: x = ~A; y = 0xFFFFFFFFu; ci = c->xer_ca; break;
                }
                const uint64_t t = (uint64_t)x + y + ci;
                const uint32_t r = (uint32_t)t;
                c->r[d] = r;
                c->xer_ca = (uint8_t)(t >> 32);
                if (oe) SET_OV(((x ^ r) & (y ^ r)) >> 31);
                break;
            }
            case 104:  // neg
                c->r[d] = (uint32_t)(-(int64_t)(int32_t)A);
                if (oe) SET_OV(A == 0x80000000u);
                break;
            case 235: {  // mullw
                const int64_t p = (int64_t)(int32_t)A * (int32_t)B;
                c->r[d] = (uint32_t)p;
                if (oe) SET_OV(p != (int32_t)p);
                break;
            }
            case 75:  // mulhw
                c->r[d] = (uint32_t)(((int64_t)(int32_t)A * (int32_t)B) >> 32);
                break;
            case 11:  // mulhwu
                c->r[d] = (uint32_t)(((uint64_t)A * B) >> 32);
                break;
            case 491: {  // divw
                const int32_t x = (int32_t)A, y = (int32_t)B;
                const int bad = (y == 0) || (x == INT32_MIN && y == -1);
                c->r[d] = bad ? (x < 0 ? 0xFFFFFFFFu : 0) : (uint32_t)(x / y);
                if (oe) SET_OV(bad);
                break;
            }
            case 459:  // divwu
                c->r[d] = B ? A / B : 0;
                if (oe) SET_OV(B == 0);
                break;
            default:
                done = false;
                break;
            }
            if (done) {
                if (rc) set_cr0(c->r[d]);
                pc = npc;
                break;
            }
            switch (xo) {
            case 0: c->cr[d >> 2] = CMPS((int32_t)A, (int32_t)B); break;
            case 32: c->cr[d >> 2] = CMPU(A, B); break;
            case 28: logic(S & B); break;
            case 60: logic(S & ~B); break;
            case 444: logic(d == b && rc ? S : (S | B)); break;
            case 412: logic(S | ~B); break;
            case 316: logic(S ^ B); break;
            case 124: logic(~(S | B)); break;
            case 476: logic(~(S & B)); break;
            case 284: logic(~(S ^ B)); break;
            case 24: logic((B & 0x20) ? 0 : (S << (B & 31))); break;
            case 536: logic((B & 0x20) ? 0 : (S >> (B & 31))); break;
            case 792: {  // sraw
                const int32_t x = (int32_t)S;
                const uint32_t n = B & 0x3F;
                if (n >= 32) {
                    c->r[a] = (uint32_t)(x >> 31);
                    c->xer_ca = x < 0;
                } else {
                    c->r[a] = (uint32_t)(x >> n);
                    c->xer_ca = (x < 0) && n && ((uint32_t)x << (32 - n)) != 0;
                }
                if (rc) set_cr0(c->r[a]);
                break;
            }
            case 824: {  // srawi
                const int32_t x = (int32_t)S;
                if (b == 0) {
                    c->r[a] = S;
                    c->xer_ca = 0;
                } else {
                    c->r[a] = (uint32_t)(x >> b);
                    c->xer_ca = (x < 0) && ((uint32_t)x & ((1u << b) - 1)) != 0;
                }
                if (rc) set_cr0(c->r[a]);
                break;
            }
            case 26: logic(S ? (uint32_t)__builtin_clz(S) : 32); break;
            case 954: logic((uint32_t)(int32_t)(int8_t)S); break;
            case 922: logic((uint32_t)(int32_t)(int16_t)S); break;
            case 23: case 55: c->r[d] = LD32(ea_x(a, b)); if (xo == 55) c->r[a] = ea_x(a, b); break;
            case 20: c->r[d] = LD32(ea_x(a, b)); break;  // lwarx
            case 87: case 119: c->r[d] = LD8(ea_x(a, b)); if (xo == 119) c->r[a] = ea_x(a, b); break;
            case 279: case 311: c->r[d] = LD16(ea_x(a, b)); if (xo == 311) c->r[a] = ea_x(a, b); break;
            case 343: case 375: c->r[d] = (uint32_t)(int32_t)(int16_t)LD16(ea_x(a, b)); if (xo == 375) c->r[a] = ea_x(a, b); break;
            case 534: c->r[d] = LD32BR(ea_x(a, b)); break;
            case 790: c->r[d] = LD16BR(ea_x(a, b)); break;
            case 151: case 183: ST32(ea_x(a, b), S); if (xo == 183) c->r[a] = ea_x(a, b); break;
            case 215: case 247: ST8(ea_x(a, b), S); if (xo == 247) c->r[a] = ea_x(a, b); break;
            case 407: case 439: ST16(ea_x(a, b), S); if (xo == 439) c->r[a] = ea_x(a, b); break;
            case 662: ST32BR(ea_x(a, b), S); break;
            case 918: ST16BR(ea_x(a, b), S); break;
            case 150:  // stwcx.
                ST32(ea_x(a, b), S);
                c->cr[0] = 2 | c->xer_so;
                break;
            case 535: case 567: {  // lfsx/lfsux
                const uint32_t ea = ea_x(a, b);
                const double v = LDF32(ea);
                c->f[d].d = v;
                c->ps1[d] = v;
                if (xo == 567) c->r[a] = ea;
                break;
            }
            case 599: case 631: {  // lfdx/lfdux
                const uint32_t ea = ea_x(a, b);
                c->f[d].u = LD64(ea);
                if (xo == 631) c->r[a] = ea;
                break;
            }
            case 663: case 695: {  // stfsx/stfsux
                const uint32_t ea = ea_x(a, b);
                STF32(ea, c->f[d].d);
                if (xo == 695) c->r[a] = ea;
                break;
            }
            case 727: case 759: {  // stfdx/stfdux
                const uint32_t ea = ea_x(a, b);
                ST64(ea, c->f[d].u);
                if (xo == 759) c->r[a] = ea;
                break;
            }
            case 983: ST32(ea_x(a, b), (uint32_t)c->f[d].u); break;  // stfiwx
            case 597: hle_lswi(c, a ? c->r[a] : 0, d, b ? b : 32); break;
            case 725: hle_stswi(c, a ? c->r[a] : 0, d, b ? b : 32); break;
            case 19: c->r[d] = GET_CR(); break;
            case 144: {  // mtcrf
                const int crm = (int)((i >> 12) & 0xFF);
                if (crm == 0xFF) SET_CR(S);
                else
                    for (int f = 0; f < 8; f++)
                        if (crm & (0x80 >> f)) c->cr[f] = (uint8_t)((S >> (28 - 4 * f)) & 0xF);
                break;
            }
            case 512:  // mcrxr
                c->cr[d >> 2] = (uint8_t)((c->xer_so << 3) | (c->xer_ov << 2) | (c->xer_ca << 1));
                c->xer_so = c->xer_ov = c->xer_ca = 0;
                break;
            case 83: c->r[d] = c->msr; break;  // mfmsr
            case 146: hle_mtmsr(c, S); IRQ_CHECK(); break;
            case 339: case 371: {  // mfspr / mftb
                const int spr = a | (b << 5);
                if (spr == 8) c->r[d] = c->lr;
                else if (spr == 9) c->r[d] = c->ctr;
                else if (spr == 1) c->r[d] = GET_XER();
                else if (spr >= 912 && spr <= 919) c->r[d] = c->gqr[spr - 912];
                else c->r[d] = hle_mfspr(c, spr);
                break;
            }
            case 467: {  // mtspr
                const int spr = a | (b << 5);
                if (spr == 8) c->lr = S;
                else if (spr == 9) c->ctr = S;
                else if (spr == 1) SET_XER(S);
                else if (spr >= 912 && spr <= 919) c->gqr[spr - 912] = S;
                else hle_mtspr(c, spr, S);
                break;
            }
            case 595: c->r[d] = hle_mfsr(c, (int)((i >> 16) & 15)); break;
            case 659: c->r[d] = hle_mfsr(c, c->r[b] >> 28); break;
            case 210: hle_mtsr(c, (int)((i >> 16) & 15), c->r[d]); break;
            case 242: hle_mtsr(c, c->r[b] >> 28, c->r[d]); break;
            case 306: hle_tlbie(c, c->r[b]); break;
            case 1014: hle_dcbz(c, ea_x(a, b)); break;
            case 470: hle_dcbi(c, ea_x(a, b)); break;
            case 54: case 86: case 246: case 278: case 982: case 598: case 854: case 566:
                break;  // dcbst/dcbf/dcbtst/dcbt/icbi/sync/eieio/tlbsync: no-ops here
            case 4: hle_trap(c, pc, i); break;
            default: bad_insn(pc, i, entry);
            }
            pc = npc;
            break;
        }
        default:
            bad_insn(pc, i, entry);
        }
    }
}
