// The Gekko's page tables.
//
// A GameCube game reaches memory through the BATs the IPL sets up -- 0x80000000 and
// 0xC0000000 onto the 24 MB of RAM -- and that is what HOST() in recomp.h does: mask the
// guest address onto one host reservation. Some games also program the MMU proper: a page
// table (SDR1), segment registers, and a window below 0x80000000, which no BAT covers,
// whose pages they map onto physical pages themselves, page in from the DVD or ARAM on a
// DSI, and evict again. An access from 0x02000000 to 0x7FFFFFFF takes the slow path here
// (below that is physical RAM, which the runtime addresses directly):
//
//   * A software TLB, one entry per guest page of the window, direct-mapped and tagged by
//     page number. A hit is a few instructions. A miss reads the game's page table with the
//     750's hashed lookup. The PTE's R bit is set on a hit, C on a write; a page whose PTE
//     allows writes but whose C bit is clear is entered read-only until the first write
//     misses on it, so a game that reads C to decide whether an evicted page needs writing
//     back sees what the hardware would have set.
//   * No PTE, or one whose protection the access violates: the hardware would take a DSI,
//     and so does the guest, right here on the guest thread. DAR, DSISR, SRR0 and SRR1 are
//     set as the hardware sets them and the vector at 0x300 runs. That vector is code the
//     game assembled at boot, which the recompiler never saw, so it is interpreted
//     instruction by instruction until it branches into a function the recompiler did see,
//     which runs natively; when the handler's rfi comes back, the lookup is made again.
//     SRR0 is the link register rather than a pc: the generated code has no pc to resume
//     at, and hle_rfi treats "rfi to the link register" as a return, which is exactly the
//     end of the exception.
//   * tlbie drops the TLB entry, so a page the game remaps or evicts is looked up afresh.
//
// Aliasing the host pages instead, so that the fast path served the window too, was the
// first design, and it cannot work: the host's page is 16 KB on Apple silicon and the
// guest's is 4 KB, so one guest page cannot be mapped on its own. The check on every
// access is a compare and a never-taken branch for an address in RAM.
#include "mmu.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <execinfo.h>

#include "recomp.h"
#include "runtime.h"

static uint32_t g_sdr1;
static uint32_t g_sr[16];

enum { SPR_DSISR = 18, SPR_DAR = 19, SPR_SRR0 = 26, SPR_SRR1 = 27 };

// The TLB: page number in the high word; physical page, valid (1) and writable (2) in the
// low word. One 64-bit word per entry so that a reader on another thread sees one entry
// or the other, never half of each.
//
// The entry count is a correctness parameter, not only a speed one: it is the 750's 64.
// An OS that remaps a physical page to a different guest page must invalidate the old
// translation, but not every game does -- Shrek SuperSlam never executes tlbie -- and
// instead leans on the hardware TLB being small enough to forget. A bigger TLB keeps the
// stale translation and serves the other page's data, which corrupted a 1.2 MB module
// copy into the window (a 4096-entry TLB did; 64 does not).
static const uint32_t TLB_ENTRIES = 64;
static std::atomic<uint64_t> g_tlb[TLB_ENTRIES];

static void tlb_flush() {
    for (auto& e : g_tlb) e.store(0, std::memory_order_relaxed);
}

void mmu_set_sdr1(uint32_t v) { g_sdr1 = v; tlb_flush(); }
void mmu_restart() {
    g_sdr1 = 0;
    memset(g_sr, 0, sizeof(g_sr));
    tlb_flush();
}
extern "C" void hle_mtsr(CPU*, uint32_t sr, uint32_t v) { g_sr[sr & 15] = v; tlb_flush(); }
extern "C" uint32_t hle_mfsr(CPU*, uint32_t sr) { return g_sr[sr & 15]; }
extern "C" void hle_tlbie(CPU*, uint32_t ea) {
    static const bool trace = getenv("GCN_MMU_TRACE") != nullptr;
    if (trace && (ea >> 12) >= 0x7EA00 && (ea >> 12) < 0x7ED00)
        fprintf(stderr, "[MMU] TLBIE ea=%08X\n", ea);
    g_tlb[(ea >> 12) & (TLB_ENTRIES - 1)].store(0, std::memory_order_relaxed);
}

// The hashed page table lookup, as the 750 does it: primary hash, then secondary.
struct Pte { uint32_t addr, w0, w1; };

static bool pte_find(uint32_t ea, Pte* out) {
    uint32_t sr = g_sr[ea >> 28];
    if (sr & 0x80000000u) return false;  // T: a direct-store segment, which nothing uses
    uint32_t vsid = sr & 0xFFFFFF, api = (ea >> 22) & 0x3F, pidx = (ea >> 12) & 0xFFFF;
    uint32_t hash = (vsid & 0x7FFFF) ^ pidx;
    uint32_t htaborg = g_sdr1 & 0xFFFF0000u, htabmask = g_sdr1 & 0x1FF;
    for (uint32_t h = 0; h < 2; h++) {
        uint32_t hh = h ? ~hash : hash;
        uint32_t pteg = htaborg | (((hh >> 10) & htabmask) << 16) | ((hh & 0x3FF) << 6);
        if (pteg + 64 > RAM_SIZE) return false;
        for (uint32_t i = 0; i < 8; i++) {
            uint32_t a = pteg + i * 8;
            uint32_t w0 = mem_r32(a);
            if ((w0 & 0x80000000u) && ((w0 >> 7) & 0xFFFFFF) == vsid && ((w0 >> 6) & 1) == h && (w0 & 0x3F) == api) {
                out->addr = a;
                out->w0 = w0;
                out->w1 = mem_r32(a + 4);
                return true;
            }
        }
    }
    return false;
}

// Diagnostic (GCN_MMU_TRACE=1): log the TLB and page-table traffic for the heap window
// where loaded modules live, so a page that is remapped without a tlbie shows up.
static bool mmu_traced(uint32_t pn) {
    static const bool trace = getenv("GCN_MMU_TRACE") != nullptr;
    return trace && pn >= 0x7EA00 && pn < 0x7ED00;
}

// Diagnostic: the physical page the game's own page table gives a guest address, or
// 0xFFFFFFFF when it has no PTE. Does not take a DSI, so it is safe inside the handler.
extern "C" uint32_t mmu_probe(uint32_t ea) {
    if (!g_sdr1) return 0xFFFFFFFF;
    Pte p;
    if (!pte_find(ea, &p)) return 0xFFFFFFFF;
    return p.w1 & 0xFFFFF000u;
}

// ---------------------------------------------------------------------------
// Delivering a DSI: the exception vector, interpreted
// ---------------------------------------------------------------------------
static inline int32_t sx16(uint32_t i) { return (int16_t)i; }
static inline int32_t sx26(uint32_t i) { return ((int32_t)(i << 6)) >> 6; }
static inline int32_t sx16b(uint32_t i) { return (int16_t)(i & 0xFFFC); }

static bool bc_taken(CPU* c, uint32_t i) {
    uint32_t bo = (i >> 21) & 31, bi = (i >> 16) & 31;
    bool ctr_ok = true;
    if (!(bo & 4)) { c->ctr--; ctr_ok = ((bo & 2) != 0) == (c->ctr == 0); }
    bool cond_ok = (bo & 16) || ((((c->cr[bi >> 2] >> (3 - (bi & 3))) & 1) != 0) == ((bo & 8) != 0));
    return ctr_ok && cond_ok;
}

static bool g_veclog = getenv("GCN_VECLOG") != nullptr;

extern "C" uint32_t threads_dsi_enter();
extern "C" void threads_dsi_leave(uint32_t prev);

static void vector_run(CPU* c, uint32_t pc) {
    static int seq;
    const int myseq = ++seq;
    const uint32_t start_pc = pc;
    if (g_veclog) fprintf(stderr, "[VEC] vector_run #%d enter pc=%08X lr=%08X\n", myseq, pc, c->lr);
    uint32_t return_pc = 0;  // where a bl/blrl into native code comes back to; 0 for a plain branch
    for (int steps = 0; steps < 10000; steps++) {
        if (recomp_is_function(pc | 0x80000000u)) {
            if (g_veclog) fprintf(stderr, "[VEC] native %08X (return %08X, r3=%08X r4=%08X)\n", pc | 0x80000000u, return_pc, c->r[3], c->r[4]);
            call_indirect(c, pc | 0x80000000u);
            if (!return_pc) return;
            pc = return_pc;
            return_pc = 0;
            continue;
        }
        if ((pc & 0x3FFFFFFFu) >= 0x4000) fatal("exception vector left low memory at %08X (run #%d start %08X)", pc, myseq, start_pc);
        uint32_t i = mem_r32(pc), op = i >> 26;
        if (g_veclog) fprintf(stderr, "[VEC] %08X %08X op%u r3=%08X r4=%08X\n", pc, i, op, c->r[3], c->r[4]);
        uint32_t d = (i >> 21) & 31, a = (i >> 16) & 31, b = (i >> 11) & 31;
        uint32_t next = pc + 4;
        switch (op) {
        case 10: c->cr[(i >> 23) & 7] = CMPU(c->r[a], i & 0xFFFF); break;
        case 11: c->cr[(i >> 23) & 7] = CMPS((int32_t)c->r[a], sx16(i)); break;
        case 14: c->r[d] = (a ? c->r[a] : 0) + (uint32_t)sx16(i); break;
        case 15: c->r[d] = (a ? c->r[a] : 0) + (i << 16); break;
        case 16:  // bc
            if (bc_taken(c, i)) {
                uint32_t t = (i & 2) ? (uint32_t)sx16b(i) : pc + (uint32_t)sx16b(i);
                if (i & 1) { c->lr = next; return_pc = next; }
                next = t;
            }
            break;
        case 18: {  // b
            uint32_t t = (i & 2) ? (uint32_t)(sx26(i) & ~3) : pc + (uint32_t)(sx26(i) & ~3);
            if (i & 1) { c->lr = next; return_pc = next; }
            next = t;
            break;
        }
        case 19: {
            uint32_t xo = (i >> 1) & 0x3FF;
            if (xo == 16) {  // bclr
                if (bc_taken(c, i)) { uint32_t t = c->lr & ~3u; if (i & 1) { c->lr = next; return_pc = next; } next = t; }
            } else if (xo == 528) {  // bcctr
                if (bc_taken(c, i)) { uint32_t t = c->ctr & ~3u; if (i & 1) { c->lr = next; return_pc = next; } next = t; }
            } else if (xo == 50) {  // rfi: the exception is over
                c->msr = c->spr[SPR_SRR1];
                return;
            } else if (xo == 150) {  // isync
            } else {
                fatal("exception vector at %08X: unsupported op 19 instruction %08X", pc, i);
            }
            break;
        }
        case 21: {  // rlwinm
            uint32_t sh = b, mb = (i >> 6) & 31, me = (i >> 1) & 31;
            uint32_t r = ROTL(c->r[d], sh);
            uint32_t mask = (mb <= me) ? ((0xFFFFFFFFu >> mb) & (0xFFFFFFFFu << (31 - me)))
                                       : ((0xFFFFFFFFu >> mb) | (0xFFFFFFFFu << (31 - me)));
            c->r[a] = r & mask;
            if (i & 1) c->cr[0] = CMPS((int32_t)c->r[a], 0);
            break;
        }
        case 24: c->r[a] = c->r[d] | (i & 0xFFFF); break;
        case 25: c->r[a] = c->r[d] | (i << 16); break;
        case 28: c->r[a] = c->r[d] & (i & 0xFFFF); c->cr[0] = CMPS((int32_t)c->r[a], 0); break;
        case 29: c->r[a] = c->r[d] & (i << 16); c->cr[0] = CMPS((int32_t)c->r[a], 0); break;
        case 31: {
            uint32_t xo = (i >> 1) & 0x3FF;
            uint32_t spr = ((i >> 16) & 31) | (((i >> 11) & 31) << 5);
            switch (xo) {
            case 0: c->cr[(i >> 23) & 7] = CMPS((int32_t)c->r[a], (int32_t)c->r[b]); break;
            case 32: c->cr[(i >> 23) & 7] = CMPU(c->r[a], c->r[b]); break;
            case 19: c->r[d] = GET_CR(); break;
            case 144: {  // mtcrf
                uint32_t fxm = (i >> 12) & 0xFF, v = c->r[d];
                for (int f = 0; f < 8; f++)
                    if (fxm & (0x80 >> f)) c->cr[f] = (v >> (28 - 4 * f)) & 15;
                break;
            }
            case 83: c->r[d] = c->msr; break;
            case 146: c->msr = c->r[d]; break;
            case 339: c->r[d] = hle_mfspr(c, spr); break;
            case 467: hle_mtspr(c, spr, c->r[d]); break;
            case 28: c->r[a] = c->r[d] & c->r[b]; if (i & 1) c->cr[0] = CMPS((int32_t)c->r[a], 0); break;
            case 444: c->r[a] = c->r[d] | c->r[b]; if (i & 1) c->cr[0] = CMPS((int32_t)c->r[a], 0); break;
            case 316: c->r[a] = c->r[d] ^ c->r[b]; if (i & 1) c->cr[0] = CMPS((int32_t)c->r[a], 0); break;
            case 23: c->r[d] = LD32((a ? c->r[a] : 0) + c->r[b]); break;
            case 151: ST32((a ? c->r[a] : 0) + c->r[b], c->r[d]); break;
            case 54: case 86: case 246: case 278: case 598: case 854: case 982: case 306: case 566: break;  // cache and sync
            default: fatal("exception vector at %08X: unsupported op 31 instruction %08X", pc, i);
            }
            break;
        }
        case 32: c->r[d] = LD32((a ? c->r[a] : 0) + (uint32_t)sx16(i)); break;
        case 36: ST32((a ? c->r[a] : 0) + (uint32_t)sx16(i), c->r[d]); break;
        default: fatal("exception vector at %08X: unsupported instruction %08X", pc, i);
        }
        if (g_veclog && next != pc + 4) fprintf(stderr, "[VEC]  branch %08X -> %08X\n", pc, next);
        pc = next;
    }
    fatal("exception vector did not finish");
}

// MSR bits an exception clears: EE PR FP FE0 SE BE FE1 IR DR.
static const uint32_t MSR_EXC_CLEAR = 0x8000 | 0x4000 | 0x2000 | 0x800 | 0x400 | 0x200 | 0x100 | 0x20 | 0x10;

// Diagnostic (GCN_DSI_DUMP=1): a DSI whose address repeats forever is a handler that
// cannot resolve it, retried by the faulting code. Print the faulting registers and a
// host backtrace once, so the guest function chain can be named from the probe's symbols.
static void dsi_dump(CPU* c, uint32_t ea, uint32_t dsisr) {
    static uint32_t last_ea;
    static int repeats;
    static bool dumped;
    if (ea != last_ea) {
        last_ea = ea;
        repeats = 0;
        dumped = false;
    }
    if (++repeats < 16 || dumped) return;
    dumped = true;
    fprintf(stderr, "[VEC] DSI repeating at %08X dsisr=%08X lr=%08X ctr=%08X\n",
            ea, dsisr, c->lr, c->ctr);
    for (int i = 0; i < 32; i += 8)
        fprintf(stderr, "  r%-2d %08X %08X %08X %08X %08X %08X %08X %08X\n", i,
                c->r[i], c->r[i + 1], c->r[i + 2], c->r[i + 3],
                c->r[i + 4], c->r[i + 5], c->r[i + 6], c->r[i + 7]);
    void* bt[48];
    const int n = backtrace(bt, 48);
    for (int i = 0; i < n; i++) {
        Dl_info info;
        if (dladdr(bt[i], &info) && info.dli_fbase) {
            const unsigned long off = (unsigned long)((char*)bt[i] - (char*)info.dli_fbase);
            fprintf(stderr, "  bt%-2d %s+0x%lX%s%s\n", i,
                    info.dli_fname ? info.dli_fname : "?", off,
                    info.dli_sname ? " " : "", info.dli_sname ? info.dli_sname : "");
        } else {
            fprintf(stderr, "  bt%-2d %p\n", i, bt[i]);
        }
    }
}

// Diagnostic (GCN_DUMP_RANGES=<hexaddr>:<hexlen>,...): at the first fault that is not in
// the game's paging window, write those guest ranges out as big-endian words, so an
// in-memory module can be compared with its on-disc copy and its own header parsed here.
static void dump_ranges() {
    static int seq;
    const char* spec = getenv("GCN_DUMP_RANGES");
    if (!spec) return;
    while (*spec) {
        char* end;
        const uint32_t a = (uint32_t)strtoul(spec, &end, 16);
        if (end == spec) break;
        spec = end;
        while (*spec == ':' || *spec == ' ') spec++;
        const uint32_t n = (uint32_t)strtoul(spec, &end, 16);
        if (end == spec) break;
        spec = end;
        while (*spec == ',' || *spec == ' ') spec++;
        char name[256];
        snprintf(name, sizeof name, "dump_%08X_%d.bin", a, seq);
        FILE* f = fopen(name, "wb");
        if (!f) { fprintf(stderr, "[DUMP] cannot open %s\n", name); continue; }
        uint32_t bad = 0;
        for (uint32_t off = 0; off < n; off += 4) {
            uint32_t w = 0;
            if (!vm_peek32(a + off, &w)) { w = 0xDEADBEEFu; bad++; }
            const uint8_t b[4] = {(uint8_t)(w >> 24), (uint8_t)(w >> 16),
                                  (uint8_t)(w >> 8), (uint8_t)w};
            fwrite(b, 1, 4, f);
        }
        fclose(f);
        fprintf(stderr, "[DUMP] %s %08X..%08X (%u unreadable words)\n",
                name, a, a + n, bad);
    }
    seq++;
    fflush(stderr);
}

static void deliver_dsi(uint32_t ea, uint32_t dsisr) {
    CPU* c = cpu_current();
    if (!c) fatal("MMU: no page for %08X (DSISR %08X) on a runtime thread, which cannot take the game's fault", ea, dsisr);
    if (mmu_traced(ea >> 12))
        fprintf(stderr, "[MMU] DSI ea=%08X dsisr=%08X lr=%08X\n", ea, dsisr, c->lr);
    static const bool dump = getenv("GCN_DSI_DUMP") != nullptr;
    if (dump) dsi_dump(c, ea, dsisr);
    static thread_local int depth;
    if (depth < 4)
        fprintf(stderr, "[VEC] DSI depth=%d ea=%08X dsisr=%08X lr=%08X r3=%08X r4=%08X curctx=%08X\n",
                depth, ea, dsisr, c->lr, c->r[3], c->r[4], mem_r32(0x800000D4));
    if (depth == 0 && !(ea - 0x7E000000u < 0x02000000u)) {
        // Not an ARAM-window fault: this is the abnormal one that sends the handler into
        // its context-save path. Print the registers and every stack word that looks like
        // a code pointer, which reconstructs the guest call chain by hand.
        fprintf(stderr, "[VEC] bad DSI ea=%08X dsisr=%08X lr=%08X ctr=%08X r1=%08X\n",
                ea, dsisr, c->lr, c->ctr, c->r[1]);
        for (int i = 0; i < 32; i += 4)
            fprintf(stderr, "  r%-2d %08X %08X %08X %08X\n", i, c->r[i], c->r[i + 1],
                    c->r[i + 2], c->r[i + 3]);
        for (uint32_t a = c->r[1]; a < c->r[1] + 0x400; a += 4) {
            const uint32_t v = mem_r32(a);
            if (v - 0x80003100u < 0x00600000u)
                fprintf(stderr, "  stack %08X: %08X\n", a, v);
        }
        void* bt[32];
        const int n = backtrace(bt, 32);
        for (int i = 0; i < n; i++) {
            Dl_info info;
            if (dladdr(bt[i], &info) && info.dli_fbase) {
                const unsigned long off = (unsigned long)((char*)bt[i] - (char*)info.dli_fbase);
                fprintf(stderr, "  nbt%-2d %s+0x%lX%s%s\n", i,
                        info.dli_fname ? info.dli_fname : "?", off,
                        info.dli_sname ? " " : "", info.dli_sname ? info.dli_sname : "");
            }
        }
        // The object that faulted is [ [r29+0x14] + r30 + 4 ] in fn_801C97A8; show the
        // table around it so the garbage entry can be watched on the next run.
        if (c->r[29]) {
            const uint32_t table = mem_r32(c->r[29] + 0x14);
            fprintf(stderr, "[VEC] r29=%08X table=%08X index=%08X probe(r29)=%08X probe(table)=%08X\n",
                    c->r[29], table, c->r[30], mmu_probe(c->r[29]), mmu_probe(table));
            for (int i = -4; i < 12; i++) {
                const uint32_t a = table + c->r[30] + (uint32_t)(i * 4);
                fprintf(stderr, "  table %08X: %08X\n", a, mem_r32(a));
            }
        }
        dump_ranges();
    }
    depth++;
    LOG(LOG_OS, "DSI at %08X dsisr=%08X lr=%08X", ea, dsisr, c->lr);
    if (g_veclog) fprintf(stderr, "[VEC] ---- DSI %08X dsisr=%08X lr=%08X g_sdr1=%08X sr=%08X curctx=%08X dsih=%08X\n", ea, dsisr, c->lr, g_sdr1, g_sr[ea >> 28], mem_r32(0x800000D4), mem_r32(0x8000300C));
    // The SDK handler ends in OSLoadContext(current context); while the vector runs, that
    // load is made to return (see threads.cpp), so control unwinds back here. Retry the
    // access with the registers exactly as they were at the fault.
    CPU saved = *c;
    const uint32_t prev_dsi_ctx = threads_dsi_enter();
    c->spr[SPR_DAR] = ea;
    c->spr[SPR_DSISR] = dsisr;
    c->spr[SPR_SRR0] = c->lr;
    c->spr[SPR_SRR1] = c->msr;
    c->msr &= ~MSR_EXC_CLEAR;
    vector_run(c, 0x80000300);
    threads_dsi_leave(prev_dsi_ctx);
    *c = saved;
    depth--;
}

extern "C" uint32_t vm_translate(uint32_t ea, int write) {
    uint32_t pn = ea >> 12;
    std::atomic<uint64_t>& slot = g_tlb[pn & (TLB_ENTRIES - 1)];
    for (int tries = 0; tries < 16; tries++) {
        uint64_t e = slot.load(std::memory_order_relaxed);
        if ((uint32_t)(e >> 32) == pn && (e & 1) && (!write || (e & 2))) {
            if (mmu_traced(pn)) {
                Pte p2;
                const uint32_t tlb_phys = (uint32_t)e & 0xFFFFF000u;
                if (!g_sdr1 || !pte_find(ea, &p2))
                    fprintf(stderr, "[MMU] STALE pn=%05X tlb=%08X pte=NONE wr=%d\n", pn, tlb_phys, write);
                else if ((p2.w1 & 0xFFFFF000u) != tlb_phys)
                    fprintf(stderr, "[MMU] STALE pn=%05X tlb=%08X pte=%08X wr=%d\n", pn, tlb_phys, p2.w1 & 0xFFFFF000u, write);
            }
            return ((uint32_t)e & 0xFFFFF000u) | (ea & 0xFFF);
        }
        if (!g_sdr1) fatal("MMU: access to %08X with no page table", ea);
        Pte p;
        if (!pte_find(ea, &p)) { deliver_dsi(ea, 0x40000000u | (write ? 0x02000000u : 0)); continue; }
        uint32_t pp = p.w1 & 3;
        bool key = (g_sr[ea >> 28] >> 30) & 1;  // Ks: the supervisor key, since the guest runs privileged
        bool rd_ok = key ? pp != 0 : true;
        bool wr_ok = key ? pp == 2 : pp != 3;
        if ((write && !wr_ok) || (!write && !rd_ok)) { deliver_dsi(ea, 0x08000000u | (write ? 0x02000000u : 0)); continue; }
        uint32_t phys = p.w1 & 0xFFFFF000u;
        if (phys + 0x1000 > RAM_SIZE) fatal("MMU: PTE for %08X names physical page %08X outside RAM", ea, phys);
        uint32_t w1 = p.w1 | 0x100;  // R
        if (write) w1 |= 0x80;       // C
        if (w1 != p.w1) mem_w32(p.addr + 4, w1);
        uint64_t entry = ((uint64_t)pn << 32) | phys | 1 | ((wr_ok && (w1 & 0x80)) ? 2 : 0);
        slot.store(entry, std::memory_order_relaxed);
        if (mmu_traced(pn))
            fprintf(stderr, "[MMU] MAP pn=%05X phys=%08X wr=%d pp=%u\n", pn, phys, write, pp);
        return phys | (ea & 0xFFF);
    }
    fatal("MMU: the game's handler did not map %08X", ea);
}

bool vm_peek32(uint32_t ea, uint32_t* out) {
    if (ea & 3) return false;
    if (ea >= 0x80000000u || ea < GCN_VM_LO) {
        if ((ea & 0x3FFFFFFFu) + 4 > RAM_SIZE) return false;
        *out = mem_r32(ea);
        return true;
    }
    uint32_t phys;
    const uint64_t e = g_tlb[(ea >> 12) & (TLB_ENTRIES - 1)].load(std::memory_order_relaxed);
    if ((uint32_t)(e >> 32) == (ea >> 12) && (e & 1)) {
        phys = ((uint32_t)e & 0xFFFFF000u) | (ea & 0xFFF);
    } else {
        Pte p;
        if (!g_sdr1 || !pte_find(ea, &p)) return false;
        phys = (p.w1 & 0xFFFFF000u) | (ea & 0xFFF);
    }
    if (phys + 4 > RAM_SIZE) return false;
    *out = mem_r32(0x80000000u | phys);
    return true;
}
