/*! \file dbt_compile.h
 * \brief Shared declarations for the JIT compiler pipeline.
 *
 * Provides types and function declarations shared across:
 *   hir_lower.cpp    — AST → HIR lowering
 *   hir_codegen.cpp  — HIR → RV64 code generation
 *   jit_compiler.cpp — top-level JIT pipeline
 */

#ifndef DBT_COMPILE_H
#define DBT_COMPILE_H

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <memory>

#include "hir.h"
#include "dbt_reloc.h"

// ---------------------------------------------------------------
// No-init allocator for std::vector<uint8_t>.
//
// Skips value-initialization (zero-fill) on resize/construct.
// Used for guest memory buffers where we control exactly which
// regions are written before use.
// ---------------------------------------------------------------

template<typename Elem>
struct noinit_alloc : std::allocator<Elem> {
    using std::allocator<Elem>::allocator;

    template<typename U>
    struct rebind { using other = noinit_alloc<U>; };

    // construct() with no value: skip zero-initialization.
    void construct(Elem *p) noexcept {}

    // construct() with a value: placement-new as usual.
    template<typename... Args>
    void construct(Elem *p, Args&&... args) {
        ::new (static_cast<void *>(p)) Elem(std::forward<Args>(args)...);
    }
};

using guest_memory_t = std::vector<uint8_t, noinit_alloc<uint8_t>>;

// ---------------------------------------------------------------
// JIT statistics
// ---------------------------------------------------------------

struct jit_stats_t {
    uint64_t eval_attempts;       // jit_eval() called
    uint64_t eval_handled;        // JIT produced a result
    uint64_t eval_bailout;        // JIT returned false -> AST fallback

    uint64_t cache_hit_mem;       // memory LRU cache hit
    uint64_t cache_hit_sqlite;    // SQLite persistent cache hit
    uint64_t cache_miss;          // full compilation needed

    uint64_t compile_ok;          // compile_expression succeeded
    uint64_t compile_fail;        // compile_expression failed

    uint64_t bail_noeval;         // NOEVAL function forced bailout
    uint64_t bail_slots;          // output slot exhaustion
    uint64_t bail_longreg;        // legacy: was entry-decline for long %q
                                  // values (#996 step 1). After the longbit
                                  // diamond (step 2) runs no longer decline;
                                  // counter stays for dashboard compatibility
                                  // and remains zero.
    uint64_t bail_depth;          // static nest depth would trip
                                  // function_recursion_limit (#1002)
    uint64_t bail_invk;           // static call count would trip
                                  // function_invocation_limit
    uint64_t bail_alarm;          // wall-clock alarm fired mid-JIT; run
                                  // aborted (#JIT-alarm).  Counted per
                                  // aborted DBT run, so JIT-in-JIT nesting
                                  // (an ECALL into another compiled program)
                                  // can bump it more than once for a single
                                  // command as each run on the stack unwinds.
    uint64_t bail_shared_busy;    // shared-heap eval declined because an
                                  // outer shared-heap run is suspended in a
                                  // host ECALL (#1994).  The heap has one
                                  // DBT context; re-entering it would reset
                                  // the outer run's registers, stack pointer
                                  // and heap arena underneath it.

    // Per-ceiling bail attribution (#2070, #2074).
    //
    // bail_slots predates these and is imprecise in two directions: it is
    // incremented for a CODE region overflow as well as for output slot
    // exhaustion, and the flag it keys off (pool_exhausted) is set by both
    // the string pool and the fargs pool.  So four distinct budgets were
    // reported through two counters, and production data could not say
    // which one a decline came from.  Kept and still incremented exactly as
    // before for dashboard compatibility; these are the ones to read.
    //
    uint64_t bail_noop;           // compiled program does no work: a single
                                  // ECALL with no native ops, folds or tier 2
                                  // calls, so running it performs the same
                                  // host call the AST evaluator would make,
                                  // plus guest entry, marshalling and exit
                                  // (#2086).  Declined rather than run.
    uint64_t bail_code;           // code region overflow (CODE_LIMIT)
    uint64_t bail_strpool;        // string pool exhausted (STR_LIMIT)
    uint64_t bail_fargs;          // fargs pool exhausted (FARGS_LIMIT)
    uint64_t bail_outslots;       // output slots exhausted (OUT_STACK_LIMIT)

    // High-water marks over ATTEMPTED compiles, including those that bailed.
    //
    // code_bytes_max below cannot answer "how much bigger would it have to
    // be": it is recorded only after the ceiling checks pass, so it is
    // censored at CODE_LIMIT by construction.  A server whose attributes
    // routinely need twice the region reports a comfortable maximum just
    // under it, because every over-budget compile is excluded from the
    // statistic that would have revealed it.
    //
    // These record what each compile WANTED, so the distance over a ceiling
    // is visible.  That distance is what any resize decision rests on.
    //
    uint64_t want_code_max;       // largest code generated, bytes
    uint64_t want_strpool_max;    // most string pool requested, bytes
    uint64_t want_fargs_max;      // most fargs pool requested, bytes
    uint64_t want_outslots_max;   // most output slots requested

    // Guest code slots (#2129): translated-block retention across program
    // switches.  A slot_hit is a program switch that would have been a full
    // dbt_reset + re-translation before slots existed; slot_evict counts
    // the LRU displacing a resident program (working set exceeded the slot
    // count); slot_pinned counts programs the relocation scan refused to
    // move (they contend for the canonical slot only — expected to be zero
    // with the current codegen, so a nonzero value means a new lowering
    // emitted JALR/AUIPC or an unexpected JAL and quietly lost slotting).
    //
    uint64_t slot_hit;            // program switch, translations retained
    uint64_t slot_miss;           // program entered a slot fresh
    uint64_t slot_evict;          // miss that displaced a PROTECTED resident
                                  // — the raise-the-slot-count signal
    uint64_t slot_churn0;         // miss served by the probation lane,
                                  // displacing whatever transient was there
                                  // — expected under large cold sets, NOT a
                                  // capacity signal
    uint64_t slot_pinned;         // programs classified RV_RELOC_PINNED

    // Decline memo (#2130).
    uint64_t noop_memo;           // bail_noop refused from the memo, before
                                  // any cache fetch — also counted in
                                  // bail_noop for dashboard continuity

    uint64_t folded_total;        // constant-folded results (no JIT needed)
    uint64_t ecall_total;         // ECALL invocations at runtime
    uint64_t tier2_total;         // Tier 2 blob calls at runtime
    uint64_t qreg_resyncs;        // SUBST_QREG slots re-marshalled from
                                  // global_regs after a scope restore or
                                  // reg-mutating ECALL (plan-jit-evalbracket)

    // Code size tracking.
    uint64_t code_bytes_total;    // total RV64 bytes emitted across all compiles
    uint64_t code_bytes_max;      // largest single program (bytes)
    uint64_t hir_insns_total;     // total HIR instructions across all compiles
    uint64_t hir_insns_max;       // most HIR instructions in one program
    uint64_t spills_total;        // register allocator spills

    // Top NOEVAL bailout functions.
    static constexpr int NOEVAL_TRACK_MAX = 16;
    struct { char name[32]; uint64_t count; } noeval_top[NOEVAL_TRACK_MAX];
    int noeval_top_used;

    void record_noeval_bail(const char *fname) {
        bail_noeval++;
        for (int i = 0; i < noeval_top_used; i++) {
            if (strcmp(noeval_top[i].name, fname) == 0) {
                noeval_top[i].count++;
                return;
            }
        }
        if (noeval_top_used < NOEVAL_TRACK_MAX) {
            snprintf(noeval_top[noeval_top_used].name, 32, "%s", fname);
            noeval_top[noeval_top_used].count = 1;
            noeval_top_used++;
        } else {
            int min_i = 0;
            for (int i = 1; i < NOEVAL_TRACK_MAX; i++) {
                if (noeval_top[i].count < noeval_top[min_i].count)
                    min_i = i;
            }
            snprintf(noeval_top[min_i].name, 32, "%s", fname);
            noeval_top[min_i].count = 1;
        }
    }
};

extern jit_stats_t s_jit_stats;

// ---------------------------------------------------------------
// Ragel co_* functions (in libmux.so) used by constant folding
// ---------------------------------------------------------------

extern "C" {
    size_t co_first(unsigned char *, const unsigned char *, size_t, unsigned char);
    size_t co_rest(unsigned char *, const unsigned char *, size_t, unsigned char);
    size_t co_last(unsigned char *, const unsigned char *, size_t, unsigned char);
    size_t co_words_count(const unsigned char *, size_t, unsigned char);
    size_t co_repeat(unsigned char *, const unsigned char *, size_t, size_t);
    size_t co_mid(unsigned char *, const unsigned char *, size_t, size_t, size_t);
    size_t co_pos(const unsigned char *, size_t, const unsigned char *, size_t);
    size_t co_member(const unsigned char *, size_t, const unsigned char *, size_t, unsigned char);
    size_t co_trim(unsigned char *, const unsigned char *, size_t, unsigned char, int);
    size_t co_delete(unsigned char *, const unsigned char *, size_t, size_t, unsigned char, unsigned char);
    size_t co_sort_words(unsigned char *, const unsigned char *, size_t, unsigned char, unsigned char, char);
    size_t co_extract(unsigned char *, const unsigned char *, size_t, size_t, size_t, unsigned char, unsigned char);
    size_t co_setunion(unsigned char *, const unsigned char *, size_t, const unsigned char *, size_t, unsigned char, unsigned char, char);
    size_t co_setdiff(unsigned char *, const unsigned char *, size_t, const unsigned char *, size_t, unsigned char, unsigned char, char);
    size_t co_setinter(unsigned char *, const unsigned char *, size_t, const unsigned char *, size_t, unsigned char, unsigned char, char);
    size_t co_cluster_count(const unsigned char *, size_t);
    size_t co_tolower(unsigned char *, const unsigned char *, size_t);
    size_t co_toupper(unsigned char *, const unsigned char *, size_t);
    size_t co_reverse(unsigned char *, const unsigned char *, size_t);
    size_t co_escape(unsigned char *, const unsigned char *, size_t);
    size_t co_left(unsigned char *, const unsigned char *, size_t, size_t);
    size_t co_right(unsigned char *, const unsigned char *, size_t, size_t);
    size_t co_compress(unsigned char *, const unsigned char *, size_t, unsigned char);
    size_t co_lpos(unsigned char *, const unsigned char *, size_t, unsigned char);
    size_t co_totitle(unsigned char *, const unsigned char *, size_t);
    size_t co_strip_color(unsigned char *, const unsigned char *, size_t);
    size_t co_visible_length(const unsigned char *, size_t);
    size_t co_mid_cluster(unsigned char *, const unsigned char *, size_t, size_t, size_t);
    size_t co_delete_cluster(unsigned char *, const unsigned char *, size_t, size_t, size_t);
    size_t co_edit(unsigned char *, const unsigned char *, size_t,
                   const unsigned char *, size_t, const unsigned char *, size_t);
}

// ---------------------------------------------------------------
// Tier 2: pre-compiled RV64 library blob
// ---------------------------------------------------------------

struct tier2_entry {
    uint32_t code_off;    // offset within blob code section
    uint32_t guest_addr;  // absolute guest address after loading
};

struct tier2_state {
    bool loaded;
    std::vector<uint8_t> image;          // flat image (code + rodata + data + zeroed BSS)
    uint32_t code_size;                  // initialized portion (code + rodata + data), excludes BSS
    uint32_t bss_size;                   // zero-fill size after data
    uint32_t data_image_offset;          // offset of writable data within image
    uint32_t data_image_size;            // size of writable data section
    std::map<std::string, tier2_entry> funcs;  // name → entry
    uint64_t guest_base;                 // where code is loaded in guest memory
};

extern tier2_state s_tier2;
extern std::string s_blob_version;

// Tier 2 functions used across translation units.
uint64_t tier2_lookup(const std::string &mux_name);
uint64_t tier2_sym_addr(const char *blob_name);

// Load softlib.rv64 on first use.  Softcode compile entry points already
// call this; the Lua path must too, or every blob symbol lookup (e.g. pow
// for Lua `^`) declines in the only configuration where the Lua JIT runs
// (jit_eval_brackets 0, so softcode never hits jit_eval) (#1561).
//
void tier2_ensure(void);
// Accepts both guest_memory_t and std::vector<uint8_t>.
template<typename Vec>
void tier2_install(Vec &memory, uint64_t guest_base);

// Explicit instantiation declarations (defined in jit_compiler.cpp).
extern template void tier2_install(guest_memory_t &, uint64_t);
extern template void tier2_install(std::vector<uint8_t> &, uint64_t);
void pretranslate_tier2(struct dbt_state_t *dbt);

// ---------------------------------------------------------------
// Compiler state
// ---------------------------------------------------------------

struct rv_compiler {
    guest_memory_t memory;
    std::vector<uint32_t> code;

    // Code base address in guest memory.  Defaults to CODE_BASE (0)
    // for backward compatibility.  In persistent VM mode, each compiled
    // function gets a different code_base from the code heap allocator.
    uint64_t code_base;

    // Pool allocators (bump pointers into guest memory).
    uint64_t str_pool;      // next free byte in string pool
    uint64_t str_pool_limit; // upper bound for string pool
    uint64_t fargs_pool;    // next free byte in fargs area
    uint64_t fargs_pool_limit; // upper bound for fargs pool
    uint64_t out_pool;      // next free byte in output area
    uint64_t final_out;     // guest addr or tagged frame-relative output ref
    // Common slot every HIR_RET writes into, for programs with more than one
    // reachable return.  0 when unused (single-block programs keep the
    // compile-time result and its constant folding).  See #1486.
    uint64_t ret_out;

    // Statistics.
    int folds;              // number of constant-folded calls
    int ecalls;             // number of runtime ECALL calls
    int native_ops;         // number of native arithmetic ops
    int spills;             // register allocator spill slots used
    bool needs_jit;         // true if any runtime code was emitted

    static constexpr size_t MEM_SIZE     = 0x540000;  // 4 MB map + 1 MB heap + 256 KB doubles scratch
    static constexpr uint64_t CODE_BASE  = 0x0000;
    static constexpr uint64_t CODE_LIMIT = 0x4000;
    // Guest one-shot layout (#2066, #2074):
    //
    //   CODE   0x0000 .. 0x4000   (16 KB)
    //   FARGS  0x4000 .. 0x8000   (16 KB) — unmoved since before #2066
    //   STR    0x8000 .. 0x10000  (32 KB = LBUF_SIZE)
    //   BLOB   0x10000 ..
    //
    // #2066 grew STR to one LBUF.  It first did so by sliding FARGS up
    // (STR 0x1000-0x9000, FARGS 0x9000-0xD000); that was reverted and
    // re-landed in the arrangement above, which keeps FARGS at its
    // historical window and puts the enlarged string pool in the space
    // that used to sit under the legacy OUT_BASE and before the blob.
    //
    // #2074 then took the 12 KB that vacated at 0x1000-0x4000 for the
    // code region, which had been 4 KB (1024 instructions) since the JIT
    // compiled single expressions.  It no longer does: do_ufun() calls
    // mux_exec() on a WHOLE attribute body, so u()/ulocal() and every
    // @function global hand the compiler an entire attribute rather than
    // one bracketed group.  Measured against real attribute bodies in
    // testcases/ (median 217 B, p90 474 B, p99 1734 B) at the measured
    // ~5x expansion ratio, a 4 KB region bound at roughly 800 source
    // bytes and declined 2.85% of them; 16 KB declines 0.38%.
    //
    // Note the history here is easy to misread: an earlier revision of
    // this comment attributed a nested Lua-in-softcode SIGSEGV to the
    // #2066 layout.  That was a partially-rebuilt tree, not a layout
    // fault (#2107, closed invalid; the mechanism is #2118).  No layout
    // in this file has been shown to cause it.
    //
    // Cached programs from any prior layout fail the range checks on
    // load, and blob_version includes these constants.
    static constexpr uint64_t FARGS_BASE = 0x4000;
    static constexpr uint64_t FARGS_LIMIT= 0x8000;
    static constexpr uint64_t STR_BASE   = 0x8000;
    static constexpr uint64_t STR_LIMIT  = 0x10000;  // STR_BASE + 0x8000 (= LBUF_SIZE)

    static constexpr uint64_t BLOB_BASE  = 0x10000;
    static constexpr uint64_t BLOB_LIMIT = 0x40000;

    static_assert(CODE_LIMIT <= FARGS_BASE,
                  "code region must not overlap the fargs pool");
    static_assert(FARGS_LIMIT == STR_BASE,
                  "fargs pool must abut the string pool");
    static_assert(STR_LIMIT == BLOB_BASE,
                  "string pool must abut the blob region");
    static_assert(STR_LIMIT - STR_BASE >= 32768,
                  "string pool must hold one LBUF of constants (#2066)");

    // Output slots — sized to match LBUF_SIZE (32768).
    // Stack-allocated: output buffers grow downward from STACK_TOP.
    // The compiled code prologue decrements SP by the total output
    // frame size.  Each slot is STACK_TOP - 8 - (N+1)*OUT_SLOT.
    // Addresses are compile-time constants (STACK_TOP is fixed).
    //
    // OUT_BASE was a legacy fixed output base at 0x8000; the stack
    // allocator superseded it and nothing reads the constant (#2107).
    //
    static constexpr int      OUT_SLOT       = 32768;    // = LBUF_SIZE
    static constexpr uint64_t OUT_STACK_LIMIT = 0x81000; // lowest valid output addr
    // Bit 30, not bit 31: RV64 LUI sign-extends bit 31 to 64 bits,
    // which corrupts tagged values loaded via load_val.
    static constexpr uint64_t OUT_FRAME_TAG   = 0x40000000ULL;

    // Pinned Lua array region: 0x50000-0x60000 (64KB = 8192 int64 elements)
    // Shares address space with output range 2 — never used simultaneously.
    static constexpr uint64_t LUA_ARRAY_BASE  = 0x50000;
    static constexpr uint64_t LUA_ARRAY_LIMIT = 0x60000;
    static constexpr int      LUA_ARRAY_MAX   = 8192;

    static constexpr uint64_t CARGS_BASE = 0x68000;
    static constexpr int      CARGS_SLOT = 256;
    static constexpr int      MAX_CARGS  = 10;

    static constexpr uint64_t SUBST_BASE = 0x68A00;
    static constexpr int      SUBST_SLOT = 256;
    static constexpr int      SUBST_ENACTOR  = 0;
    static constexpr int      SUBST_EXECUTOR = 1;
    static constexpr int      SUBST_NAME     = 2;
    static constexpr int      SUBST_LOCATION = 3;
    static constexpr int      SUBST_QREG0    = 4;
    static constexpr int      SUBST_LASTCMD  = SUBST_QREG0 + MAX_GLOBAL_REGS;
    static constexpr int      SUBST_MONIKER  = SUBST_LASTCMD + 1;
    static constexpr int      SUBST_POUT     = SUBST_MONIKER + 1;
    static constexpr int      SUBST_NCARGS   = SUBST_POUT + 1;
    static constexpr int      SUBST_OBJID    = SUBST_NCARGS + 1;
    static constexpr int      SUBST_COUNT    = SUBST_OBJID + 1;

    // Long q-register bitmap (#996 step 2): one u64 in the gap between
    // the SUBST region and the DMA windows.  Bit i set = register i's
    // authoritative (mudstate.global_regs) value exceeds SUBST_SLOT-1
    // bytes, so its %q slot holds a TRUNCATED copy and reads must take
    // the fun_r ECALL path.  Maintained by the entry marshal (whole-
    // word write every run — the runtime buffer is reused across
    // programs, so partial updates would leak stale bits), by
    // ECALL_SETQ/ECALL_SETQ_PACK, and by the post-ECALL resync.
    static constexpr uint64_t QREG_LONGBITS =
        SUBST_BASE + static_cast<uint64_t>(SUBST_COUNT) * SUBST_SLOT;

    // Loop-context table (#2171): the compiled program's live iter levels,
    // readable by the host at ECALL time so callees that evaluate softcode
    // (fun_u's mux_exec, fun_itext, ...) see a composed
    // mudstate.itext[]/inum[]/in_loop stack instead of an empty one.
    //
    //   [0]           u64 depth — number of live compiled iter levels
    //   [1 + 2k]      u64 guest address of level k's element string
    //   [2 + 2k]      u64 level k's 1-based iteration number
    //
    // Level 0 is the outermost compiled level.  Each level's element
    // address and iteration number are stored once per iteration; the
    // element address can be an output-frame slot, resolved at store
    // time.  The entry marshal zeroes depth every run: the VM buffer
    // is shared across programs, so a loop-free program would otherwise
    // inherit whatever depth the previous program left.
    static constexpr uint64_t LOOPCTX_BASE = QREG_LONGBITS + 8;
    static constexpr int      LOOPCTX_MAX_LEVELS = 10;   // %i0-%i9
    static constexpr uint64_t LOOPCTX_END =
        LOOPCTX_BASE + (1 + 2 * LOOPCTX_MAX_LEVELS) * 8;

    // DMA windows (Tier C): zero-copy host interaction.
    // 4 windows of 16KB each at 0x70000-0x7FFFF.
    static constexpr uint64_t DMA_BASE         = 0x70000;
    static_assert(QREG_LONGBITS + sizeof(uint64_t) <= DMA_BASE,
                  "long-register bitmap must stay below the DMA windows");
    static_assert(LOOPCTX_END <= DMA_BASE,
                  "loop-context table must stay below the DMA windows");
    static constexpr int      DMA_WINDOW_SIZE  = 16 * 1024;
    static constexpr int      DMA_WINDOW_COUNT = 4;
    static constexpr uint64_t DMA_DESC_BASE    = 0x80000; // descriptor rings (4KB)

    static constexpr uint64_t STACK_TOP  = 0x3FFFF0;    // top of 4MB space

    // Guest heap — bump-allocated arena placed ABOVE STACK_TOP, so it can
    // never collide with the downward-growing guest stack/output region.
    // The host rv64_alloc intrinsic hands out [HEAP_BASE, HEAP_LIMIT) and
    // the cursor is reset to HEAP_BASE before every evaluation (same
    // per-eval lifecycle as blob .data/.bss).  Addresses stay far below the
    // OUT_FRAME_TAG bit-30 boundary, so RV64 LUI sign-extension is unaffected.
    static constexpr uint64_t HEAP_BASE  = 0x400000;
    static constexpr uint64_t HEAP_LIMIT = 0x500000;    // 1 MB heap

    // Tier 2 doubles scratch — a fixed, per-call-reusable buffer mirroring
    // the host's static g_aDoubles[MAX_WORDS] (funmath.cpp).  rv64_ladd
    // fills it with parsed doubles, then rv64_add_doubles sums it via the
    // host AddDoubles.  Fixed (not heap-allocated) so it has no cumulative
    // per-eval limit — fun_ladd reuses one static array every call, so
    // exact parity requires the same reuse semantics, not a bump arena.
    // 256 KB == MAX_WORDS (== LBUF_SIZE 32768) * sizeof(double).
    // MUST match RV64_DSCRATCH_ADDR in mux/rv64/src/softlib.c.
    static constexpr uint64_t DSCRATCH_BASE  = 0x500000;
    static constexpr uint64_t DSCRATCH_LIMIT = 0x540000;

    // Number of output slots allocated (for prologue frame size).
    int n_output_slots;

    rv_compiler() : code_base(CODE_BASE),
                    memory(MEM_SIZE),
                    str_pool(STR_BASE),
                    str_pool_limit(STR_LIMIT),
                    fargs_pool(FARGS_BASE),
                    fargs_pool_limit(FARGS_LIMIT),
                    out_pool(STACK_TOP - 8),
                    final_out(0),
                    ret_out(0),
                    folds(0),
                    ecalls(0),
                    native_ops(0),
                    spills(0),
                    needs_jit(false),
                    n_output_slots(0) {}

    // Persistent VM constructor: caller specifies code base, pool
    // starting positions, and pool limits.
    rv_compiler(uint64_t cb,
                uint64_t sp, uint64_t sp_lim,
                uint64_t fp, uint64_t fp_lim,
                uint64_t op)
        : code_base(cb),
          memory(MEM_SIZE),
          str_pool(sp),
          str_pool_limit(sp_lim),
          fargs_pool(fp),
          fargs_pool_limit(fp_lim),
          out_pool(op ? op : STACK_TOP - 8),
          final_out(0),
          ret_out(0),
          folds(0),
          ecalls(0),
          native_ops(0),
          spills(0),
          needs_jit(false),
          n_output_slots(0) {}

    // Current guest PC of the next instruction to be emitted.
    uint64_t current_pc() const {
        return code_base + code.size() * 4;
    }

    uint64_t pool_str(const char *s, size_t len) {
        uint64_t addr = str_pool;
        // Count what was ASKED for, not what fit.  A request that does not
        // fit leaves str_pool where it was, so a high-water mark taken from
        // str_pool alone reports the pool as comfortably under its limit in
        // exactly the runs that overran it (#2070).
        str_want += (len + 1 + 7) & ~7ULL;
        if (addr + len + 1 > str_pool_limit) {
            pool_exhausted = true;
            str_exhausted = true;
            return 0;
        }
        memcpy(memory.data() + addr, s, len);
        memory[addr + len] = '\0';
        str_pool = (addr + len + 1 + 7) & ~7ULL;
        return addr;
    }

    uint64_t pool_str(const std::string &s) {
        return pool_str(s.c_str(), s.size());
    }

    uint64_t alloc_fargs(const std::vector<uint64_t> &ptrs) {
        uint64_t addr = fargs_pool;
        size_t sz = ptrs.size() * 8;
        fargs_want += (sz + 7) & ~7ULL;   // asked for, not what fit
        if (addr + sz > fargs_pool_limit) {
            pool_exhausted = true;
            fargs_exhausted = true;
            return 0;
        }
        for (size_t i = 0; i < ptrs.size(); i++) {
            memcpy(memory.data() + addr + i * 8, &ptrs[i], 8);
        }
        fargs_pool = (addr + sz + 7) & ~7ULL;
        return addr;
    }

    bool out_exhausted = false;
    bool pool_exhausted = false;

    // Which ceiling actually ran out.  pool_exhausted is set by BOTH the
    // string pool and the fargs pool, so on its own it cannot attribute a
    // bail; these split it (#2070, #2074).  The *_want counters accumulate
    // what was requested including requests that did not fit, so the amount
    // by which a compile overran is recoverable rather than clipped.
    bool str_exhausted   = false;
    bool fargs_exhausted = false;
    uint64_t str_want    = 0;   // bytes requested from the string pool
    uint64_t fargs_want  = 0;   // bytes requested from the fargs pool
    uint64_t out_want    = 0;   // output slots requested
    bool bail_was_noeval = false;

    static bool is_output_frame_ref(uint64_t addr) {
        return (addr & OUT_FRAME_TAG) != 0;
    }

    static uint64_t output_frame_delta(uint64_t addr) {
        return addr & ~OUT_FRAME_TAG;
    }

    static uint64_t make_output_frame_ref(uint64_t abs_addr) {
        return OUT_FRAME_TAG | (STACK_TOP - abs_addr);
    }

    static uint64_t resolve_output_addr(uint64_t addr, uint64_t entry_sp) {
        if (!is_output_frame_ref(addr)) {
            return addr;
        }
        return entry_sp - output_frame_delta(addr);
    }

    uint64_t alloc_output() {
        // Stack-allocated: grow downward from STACK_TOP.
        uint64_t addr = out_pool - OUT_SLOT;
        out_want++;                       // asked for, not what fit
        if (addr < OUT_STACK_LIMIT) {
            out_exhausted = true;
            return 0;
        }
        out_pool = addr;
        n_output_slots++;
        return make_output_frame_ref(addr);
    }
};

// ---------------------------------------------------------------
// Compiled program — output of compile_expression()
// ---------------------------------------------------------------

struct compiled_program {
    guest_memory_t memory;          // full 4MB — used by compile_expression(),
                                    // persistent_vm, run_compiled(); cleared
                                    // after compaction into cache.
    size_t memory_size;
    uint64_t out_addr;      // guest addr or tagged frame-relative output ref
    uint64_t out_used;      // bytes of output region actually allocated
    uint64_t entry_pc;      // guest PC of compiled code entry point
    uint64_t code_size;     // bytes of code emitted
    bool ok;
    int folds;
    int ecalls;
    int tier2_calls;
    int native_ops;
    bool needs_jit;         // true if JIT execution required

    // Which guest CARGS/SUBST slots this program actually reads, so
    // run_cached_program populates only those (not all ~45 every call).
    // Conservative defaults (populate everything) so any program that
    // skips classification — e.g. one reconstructed from the SQLite cache
    // — remains correct, just without the per-call savings.
    uint64_t subst_mask = ~0ULL;            // bit i set => SUBST slot i is read
    int      cargs_used = rv_compiler::MAX_CARGS;  // highest %N index + 1

    // Maximum static function-call nesting depth in the source AST
    // (#1002).  The AST evaluator errors a call at nesting level L when
    // func_nest_lim <= func_nest_lev(L); compiled code flattens the
    // nest and maintains no counter, so jit_eval declines the run when
    // live func_nest_lev + max_func_depth >= func_nest_lim — the AST
    // then reproduces the limit error exactly.  Persisted in the
    // SQLite code cache (schema v12); 0 for pre-v12 rows, which the
    // blob-version stamp invalidates anyway.
    int      max_func_depth = 0;

    // Total AST_FUNCCALL nodes in the source AST (not nesting depth).
    // Compiled code does not maintain func_invk_ctr for flattened
    // sequential calls, so jit_eval declines when
    // live func_invk_ctr + n_func_calls would trip function_invocation_limit
    // — same static-watermark idea as max_func_depth.  Persisted in the
    // SQLite code cache (schema v13) so @restart does not drop the
    // defense until expressions recompile.  0 for pre-v13 rows (watermark
    // skipped until recompile, same progressive path as max_func_depth).
    int      n_func_calls = 0;

    // Pool high-water marks after compilation.
    // Persistent VM uses these to advance shared pool cursors so the
    // next compilation starts where this one left off.
    uint64_t str_pool_end;
    uint64_t fargs_pool_end;
    uint64_t out_pool_end;

    // Compact storage — only the occupied regions of guest memory.
    // Populated by compact_program(); used by materialize_program().
    std::vector<uint8_t> code_blob;     // CODE: entry_pc .. entry_pc+code_size
    std::vector<uint8_t> str_blob;      // STR:  STR_BASE .. str_pool_end
    std::vector<uint8_t> fargs_blob;    // FARGS: FARGS_BASE .. fargs_pool_end
    std::string folded_result;          // pre-extracted result for !needs_jit
    uint64_t program_id;                // unique ID for DBT cache invalidation

    // Relocation classification (#2129).  Derived lazily from code_blob on
    // first slotted materialization — deliberately NOT persisted to SQLite,
    // since it is a pure function of the code bytes and re-deriving costs
    // one linear scan of at most CODE_LIMIT bytes.
    int8_t reloc_class = RV_RELOC_UNSCANNED;
    std::vector<uint32_t> extern_jals;  // byte offsets of blob-call JALs

    // Tier 3 u()-inlining dependency tracking.
    // Each entry records an attr whose body was inlined at compile
    // time, along with its mod_count at that moment.  At runtime,
    // if any dep's current mod_count differs, the program is stale.
    //
    struct inline_dep {
        int32_t  obj;
        int32_t  attr_num;
        uint32_t mod_count;
    };
    std::vector<inline_dep> deps;
};

// ---------------------------------------------------------------
// ECALL handler context
// ---------------------------------------------------------------

struct eval_ctx {
    uint8_t *memory;
    size_t   memory_size;
    dbref    executor;
    dbref    caller;
    dbref    enactor;
    int      eval;
    const UTF8 **cargs;
    int        ncargs;

    // %q SUBST slots this program reads (bit SUBST_QREG0+i), from
    // compiled_program::subst_mask — gates the conservative post-ECALL
    // q-register resync so %q-free programs skip it entirely.
    // ~0 when unknown (direct/uncached runs).
    uint64_t qreg_mask;

    // Lua JIT: where the last multi-result bridge call left its results,
    // and how many (#1519).
    //
    // __LUA_GET_RESULT used to try to infer this from lua_gettop(), which
    // cannot work -- its own comment circled the point for fifty lines and
    // gave up ("Without total, I can't compute this").  The count was never
    // unknowable: __LUA_CALL asks lua_pcall for exactly one result, and
    // __LUA_TFOR_CALL receives nresults as an argument.  Nothing wrote it
    // down between the call and the read.
    //
    // Lives here rather than in a static because runs nest (#1326): an inner
    // chunk would clobber a single slot.  lua_result_count == 0 means no
    // result block is live, and a read in that state fails closed.
    int      lua_result_base;   // absolute stack index of result 1
    int      lua_result_count;  // 0 = none live

    // Lua JIT: opaque pointer to lua_State.
    // Non-null when running a JIT-compiled Lua program — allows ECALL
    // handlers to call back into the Lua VM for unsupported operations.
    // nullptr for softcode JIT.
    void    *lua_state;

    // Softcode: how many host ECALLs may already have had user-visible
    // effects (CALL_FUNC, setq, …).  Once >0, mid-run dbt_run failure
    // must not fall through to a full AST re-run (#1791) — that is the
    // softcode twin of Lua Phase 4's "no post-entry re-run".
    //
    unsigned host_ecalls;

    // DBT state pointer — enables ECALL_CALL_COMPILED to re-enter
    // the dispatch loop via dbt_resume for nested function calls.
    // nullptr disables re-entrant calls (falls back to ECALL fun_u).
    struct dbt_state_t *dbt;

    // Persistent VM pointer — enables ECALL_COMPILE_ATTR to compile
    // attribute bodies into the persistent code heap.
    // nullptr disables attribute compilation.
    void *pvm;
};

// ---------------------------------------------------------------
// Cross-file function declarations
// ---------------------------------------------------------------

// HIR lowering (hir_lower.cpp).
struct ASTNode;
int hir_lower_node(hir_program &h, rv_compiler &rc, const ASTNode *node);
int hir_lower_text(hir_program &h, rv_compiler &rc, const ASTNode *node);
void hir_lower_init();
bool returns_int(const std::string &upper);

// Compile-time eval flag tracking (defined in hir_lower.cpp).
extern int  s_compile_eval;
extern bool s_fcheck_available;

// Tier 3 compile-time state (defined in hir_lower.cpp).
extern std::vector<compiled_program::inline_dep> *s_compile_deps;
extern int s_inline_depth;

// HIR codegen (hir_codegen.cpp).
void hir_codegen(hir_program &h, rv_compiler &rc);
void hir_dump(const hir_program &h);

// JIT compiler (jit_compiler.cpp).
void dbt_compile_cleanup(void);
bool run_cached_program(compiled_program *prog,
                        dbref executor, dbref caller_db,
                        dbref enactor,
                        UTF8 *out, size_t out_size,
                        const UTF8 *cargs[] = nullptr,
                        int ncargs = 0,
                        int eval = EV_FCHECK | EV_EVAL,
                        void *lua_state = nullptr);

// Helper used by both hir_lower and hir_codegen.
static inline const UTF8 *u8(const std::string &s) {
    return reinterpret_cast<const UTF8 *>(s.c_str());
}

#endif // DBT_COMPILE_H
