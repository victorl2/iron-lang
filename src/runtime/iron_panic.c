/* iron_panic.c — Phase 19 stale-pointer panic implementation.
 *
 * Mirrors iron_oom.c structure: stderr write → fflush → abort. Differences:
 *   1. multi-line text block instead of one line
 *   2. JSON alternative gated by IRON_PANIC_FORMAT env (cached at
 *      iron_runtime_init time per Pitfall 6)
 *   3. richer diagnostic payload (deref site + alloc site in debug)
 *
 * Panic-during-panic defense (Pitfall 1):
 *   - This file uses ONLY fputs/fprintf with compile-time format strings
 *     and stack-only buffers. No malloc, no Iron_String, no iron_heap_*.
 *   - The __FILE__ strings stored in IronAllocHdr are string literals
 *     (static-storage); pointer dereference yields stable memory.
 *   - fputs/fprintf are NOT async-signal-safe in the strict sense, but
 *     iron_oom_abort uses the same pattern; the precedent is locked.
 *
 * Layout / API lock: docs/dev/POINTER-LAYOUT.md (Plan 19-03 closeout).
 * Single-TU implementation discipline: only this TU defines the panic
 * function and only this TU defines iron_panic_init_from_env.
 */

#include "runtime/iron_runtime.h"   /* IronAllocHdr full definition; needed for hdr->fields access */
#include "runtime/iron_payload_alloc.h"
#include "runtime/iron_arena_rt.h"  /* IronArenaAllocHdr full def — iron_panic_arena_stale reads hdr->size */
#include "runtime/iron_panic.h"
#include "diagnostics/diagnostics.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
  #include <io.h>
#else
  #include <unistd.h>
#endif

/* Panic diagnostics must be writable without allocating, including when the
 * original failure was an allocation failure. Preserve UTF-8 bytes verbatim. */
static void write_json_string(const char *text) {
    fputc('"', stderr);
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', stderr);
            fputc(*p, stderr);
        } else if (*p < 0x20) {
            fprintf(stderr, "\\u%04x", (unsigned)*p);
        } else {
            fputc(*p, stderr);
        }
    }
    fputc('"', stderr);
}

static void write_json_site(const char *file, long long line) {
    fputs("{\"file\":", stderr);
    write_json_string(file);
    fprintf(stderr, ",\"line\":%lld}", line);
}

/* Cached at iron_runtime_init time. 0 = text (default), 1 = json.
 * File-scope static; never re-read on the panic path. */
static int s_iron_panic_format = 0;

/* Phase 24 DROP-04/05 (Plan 24-03): TLS state for panic-trap + partial-init cleanup.
 * iron_in_destructor: set true by codegen before each <T>_drop call; checked
 *   at top of every iron_panic_* function to divert to iron_panic_destructor_aborted.
 * iron_current_dropping_type: set by codegen alongside iron_in_destructor so
 *   iron_panic_destructor_aborted can name the type being dropped.
 * iron_init_cleanup_top: LIFO linked-list head for partial-init cleanup entries;
 *   the first store of a self.field in an init body pushes the entry the
 *   frame of the init has for it, and the init puts the head back on return;
 *   on panic, iron_init_cleanup_run_and_clear pops each and calls drop_fn. */
#ifdef IRON_TASKS_VIRTUAL
typedef struct {
    const char *cause, *file, *rule;
    int line;
} PanicTl;
_Static_assert(sizeof(PanicTl) <= sizeof(IronTlPanic), "fits");
#define PANIC_TL ((PanicTl *)(void *)&iron_tl()->panic)
#define s_dtor_cause (PANIC_TL->cause)
#define s_dtor_file  (PANIC_TL->file)
#define s_dtor_rule  (PANIC_TL->rule)
#define s_dtor_line  (PANIC_TL->line)
#else
_Thread_local IronInitCleanupEntry *iron_init_cleanup_top = NULL;
_Thread_local bool iron_in_destructor = false;
#endif

/* A panic raised while a destructor runs is reported as "destructor
 * panicked" with the type being destroyed; the panic that caused it and
 * where it was raised go on the lines after it. */
#ifndef IRON_TASKS_VIRTUAL
static _Thread_local const char *s_dtor_cause;
#endif
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
static void iron_destructor_panic(const char *cause, const char *file, int line);
/* The same for a check the borrow audit names a rule for (audit_note). */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
static void iron_destructor_panic_rule(const char *cause, const char *file, int line,
                                       const char *rule);
#ifndef IRON_TASKS_VIRTUAL
static _Thread_local const char *s_dtor_file;
static _Thread_local int s_dtor_line;
static _Thread_local const char *s_dtor_rule;
_Thread_local const char *iron_current_dropping_type = NULL;
#endif

/* ── Borrow audit (iron_runtime.h) ─────────────────────────────────────── */
static const IronBorrowAudit *s_audit;
int iron_test_current = -1;

void iron_borrow_audit_install(const IronBorrowAudit *audit) {
    s_audit = audit;
}

/* The innermost function whose lines hold the site: a lambda's lines are
 * its enclosing function's, as the checker counts them. */
static const IronBorrowAuditFn *audit_find(const IronBorrowAudit *a, const char *file,
                                           int line) {
    const IronBorrowAuditFn *best = NULL;
    if (!file || line <= 0) return NULL;
    for (uint32_t i = 0; i < a->count; i++) {
        const IronBorrowAuditFn *f = &a->fns[i];
        if ((uint32_t)line < f->first || (uint32_t)line > f->last || !f->file ||
            strcmp(f->file, file) != 0)
            continue;
        if (!best || f->last - f->first < best->last - best->first) best = f;
    }
    return best;
}

static const char *const k_audit_stamps[] = { "verified", "vouched", "unverified", "foreign" };

void iron_borrow_audit_note(const char *site_file, int site_line, const char *rule) {
    const IronBorrowAudit *a = s_audit;
    if (!a || !rule) return;
    const IronBorrowAuditFn *fn = audit_find(a, site_file, site_line);
    int t = iron_test_current;
    bool entry_full = t >= 0 ? (a->test_full && (uint32_t)t < a->test_count && a->test_full[t])
                             : a->main_full != 0;
    /* Verified all the way down: the run reaches no unverified Iron code,
     * and the check is not in vouched code (a site in no function of the
     * table is taken as verified code: a check without a source line). */
    bool bug = entry_full && (!fn || fn->stamp == 0);
    const char *stamp = fn && fn->stamp < 4 ? k_audit_stamps[fn->stamp] : NULL;
    if (s_iron_panic_format == 1) {
        fputs("{\"borrow_audit\":{\"function\":", stderr);
        if (fn) write_json_string(fn->name);
        else fputs("null", stderr);
        fputs(",\"stamp\":", stderr);
        if (stamp) write_json_string(stamp);
        else fputs("null", stderr);
        fprintf(stderr, ",\"fully_verified\":%s,\"rule\":", fn && fn->full ? "true" : "false");
        write_json_string(rule);
        fprintf(stderr, ",\"checker_bug\":%s}}\n", bug ? "true" : "false");
    } else {
        if (fn)
            fprintf(stderr, "  function: %s [%s%s]\n", fn->name, stamp ? stamp : "?",
                    fn->stamp == 0 ? (fn->full ? ", fully verified" : ", not fully verified") : "");
        else
            fputs("  function: unknown (the check has no source line)\n", stderr);
        if (bug)
            fprintf(stderr,
                    "  borrow audit: rule %s broken in verified code: every function this run\n"
                    "  can reach is verified, so this is a borrow checker bug unless manual\n"
                    "  6.9.12 lists the case; please report it with this program\n",
                    rule);
    }
}

void iron_panic_init_from_env(void) {
    /* Single getenv per process (idempotent across repeated init calls in
     * test harnesses). NEVER called from the panic path itself. Pitfall 6
     * mitigation: per-panic getenv would not be async-signal-safe and may
     * itself allocate or take a lock. */
    const char *env = getenv("IRON_PANIC_FORMAT");
    if (env && strcmp(env, "json") == 0) {
        s_iron_panic_format = 1;
    } else {
        /* Explicit reset so a repeated iron_runtime_init in a test harness
         * does NOT latch a stale json value from a previous test run. */
        s_iron_panic_format = 0;
    }
}

/* Phase 20 PTR-10: stack-pointer panic helper (OQ-B Option C lock).
 *
 * Mirrors iron_panic_stale_pointer text + JSON channels but with a
 * distinct header substring ("dangling stack pointer to frame") and a
 * distinct JSON "panic":"stack_pointer" tag. Stack pointers carry no
 * IronAllocHdr; the captured_frame_gen parameter is the value stored in
 * Iron_FatPtr.gen at &-site, compared against current iron_stack_gen by
 * the caller (iron_check_stack_pointer_gen).
 *
 * Reuses the same s_iron_panic_format channel-pick state cached at
 * iron_runtime_init time per Pitfall 6 (single getenv-once-at-init);
 * panic-during-panic discipline matches iron_panic_stale_pointer (no
 * malloc, no Iron_String, only fputs/fprintf with stack buffers). */
void iron_panic_stale_stack_pointer(const char *deref_file,
                                    int deref_line,
                                    uint64_t captured_frame_gen) {
    fflush(stdout);  /* the program's earlier output comes first */
    /* Phase 24 DROP-04/05 (Plan 24-03): init-time cleanup + drop-time abort divert */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("dangling stack pointer to frame", deref_file, deref_line, "B1");
        /* noreturn — abort() inside */
    }
    const char *df = deref_file ? deref_file : "<unknown>";

    if (s_iron_panic_format == 1) {
        /* JSON line — distinct "panic":"stack_pointer" tag. */
        fputs("{\"panic\":\"stack_pointer\",\"deref_site\":", stderr);
        write_json_site(df, deref_line);
        fprintf(stderr,
                ",\"captured_frame_gen\":%llu,\"current_stack_gen\":%llu",
                (unsigned long long)captured_frame_gen,
                (unsigned long long)iron_stack_gen);
        fputc('}', stderr);
        fputc('\n', stderr);
    } else {
        /* Text format — distinct header substring asserted by
         * tests/unit/test_runtime_stack_pointer_dangling.c */
        fputs("iron: dangling stack pointer to frame\n", stderr);
        fprintf(stderr, "  deref site: %s:%d\n", df, deref_line);
        /* frame #id at depth d (iron_runtime.h, #471) */
        unsigned owner = IRON_STACK_THREAD(captured_frame_gen);
        unsigned self_no = iron_stack_thread_no();
        unsigned cur = (unsigned)atomic_load_explicit(&iron_stk.depth, memory_order_relaxed);
        fprintf(stderr,
                "  captured frame: #%llu at depth %u (current depth: %u)\n",
                (unsigned long long)(captured_frame_gen & IRON_STACK_ID_MASK),
                (unsigned)IRON_STACK_DEPTH(captured_frame_gen), cur);
        if (owner != self_no)
            fprintf(stderr, "  the frame belonged to another thread (#%u)\n", owner);
    }
    iron_borrow_audit_note(df, deref_line, "B1");
    /* Buffered stdout dies with abort(); flush it so a panicking program
     * keeps every line it printed before the panic. */
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A slot-form generation that ended (iron_runtime.h): a freed heap block,
 * an rc object whose last handle went away, an arena segment after a reset,
 * a restore or the arena's end. Same channels as iron_panic_stale_pointer;
 * the arena form keeps its "(arena)" qualifier and JSON tag. */
void iron_panic_stale_gen(const char *deref_file, int deref_line, uint64_t gen) {
    if (gen & IRON_GEN_ARENA_BIT) {
        iron_panic_arena_stale(deref_file, deref_line, NULL);
    }
    iron_panic_stale_pointer(deref_file, deref_line, NULL);
}

/* Phase 23 VEC-03: bounded vector out-of-bounds panic.
 *
 * Mirrors iron_panic_stale_stack_pointer shape: no malloc, fputs/fprintf only,
 * reuses s_iron_panic_format channel cache (getenv-once-at-init Pitfall 6).
 * JSON channel:  {"panic":"bvec_oob","deref_site":{"file":"...","line":N},"index":I,"bound":B}
 * Text channel:  iron: bounded vector access out of bounds
 *                  deref site: <file>:<line>
 *                  index: <I> >= bound: <B>
 * Finishes with abort() (noreturn). */
void iron_panic_bvec_oob(const char *deref_file,
                         int deref_line,
                         int64_t index,
                         int64_t bound) {
    fflush(stdout);  /* the program's earlier output comes first */
    /* Phase 24 DROP-04/05 (Plan 24-03): init-time cleanup + drop-time abort divert */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("bounded vector access out of bounds", deref_file, deref_line);
        /* noreturn — abort() inside */
    }
    const char *df = deref_file ? deref_file : "<unknown>";

    if (s_iron_panic_format == 1) {
        /* JSON line — distinct "panic":"bvec_oob" tag */
        fputs("{\"panic\":\"bvec_oob\",\"deref_site\":", stderr);
        write_json_site(df, deref_line);
        fprintf(stderr, ",\"index\":%lld,\"bound\":%lld",
                (long long)index, (long long)bound);
        fputc('}', stderr);
        fputc('\n', stderr);
    } else {
        /* Text format */
        fputs("iron: bounded vector access out of bounds\n", stderr);
        fprintf(stderr, "  deref site: %s:%d\n", df, deref_line);
        if (index < 0)
            fprintf(stderr, "  index: %lld is negative, bound: %lld\n",
                    (long long)index, (long long)bound);
        else
            fprintf(stderr, "  index: %lld >= bound: %lld\n",
                    (long long)index, (long long)bound);
    }
    /* Buffered stdout dies with abort(); flush it so a panicking program
     * keeps every line it printed before the panic. */
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* 2026-07 UNCHK-IDX: OOB through an author-declared unchecked indexing site
 * (get_unchecked / set_unchecked), reachable only under --debug-build where
 * the guard is kept. Mirrors iron_panic_index_oob (no malloc, fputs/fprintf
 * only, init-cleanup + in-destructor divert, flush, abort) with a distinct
 * headline + JSON kind so the catch attributes to the author's opt-out.
 * JSON channel:  {"panic":"index_oob_unchecked","site":{"file":"...","line":N},"index":I,"bound":B}
 * Text channel:  iron: index out of bounds (unchecked site)
 *                  site: <file>:<line>
 *                  index: <I> bound: <B>
 *                  note: site was declared unchecked (get_unchecked/set_unchecked);
 *                        this access is undefined behavior in a non-debug build */
void iron_panic_index_oob_unchecked(const char *site_file, int site_line,
                                    int64_t index, int64_t bound) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("index out of bounds", site_file, site_line);
        /* noreturn — abort() inside */
    }
    const char *sf = site_file ? site_file : "<unknown>";

    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"index_oob_unchecked\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"index\":%lld,\"bound\":%lld",
                (long long)index, (long long)bound);
        fputc('}', stderr);
        fputc('\n', stderr);
    } else {
        fputs("iron: index out of bounds (unchecked site)\n", stderr);
        fprintf(stderr, "  site: %s:%d\n", sf, site_line);
        fprintf(stderr, "  index: %lld bound: %lld\n",
                (long long)index, (long long)bound);
        fputs("  note: site was declared unchecked (get_unchecked/"
              "set_unchecked); this access is undefined behavior in a "
              "non-debug build\n", stderr);
    }
    /* Buffered stdout dies with abort(); flush it so a panicking program
     * keeps every line it printed before the panic. */
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* Integer division/modulo by zero (DIV-01). Without this guard the emitted
 * `a / b` is a SIGFPE on x86 (and UB everywhere) with no Iron-side message.
 * Mirrors iron_panic_bvec_oob shape: no malloc, fputs/fprintf only, reuses
 * s_iron_panic_format, init-cleanup + in-destructor divert, ends in abort().
 * JSON channel:  {"panic":"div_by_zero","site":{"file":"...","line":N}}
 * Text channel:  iron: integer division by zero
 *                  site: <file>:<line> */
/* Generic index out of bounds (LIST-01): dynamic List[T] get/set/pop and the
 * emitter's direct .items[i] fast path. Runtime call sites have no source
 * span, so they pass the runtime operation name as site_file with line 0;
 * emitter call sites pass __FILE__/__LINE__ of the generated TU (matching
 * iron_panic_bvec_oob's convention).
 * JSON channel:  {"panic":"index_oob","site":{"file":"...","line":N},"index":I,"bound":B}
 * Text channel:  iron: index out of bounds
 *                  site: <file>:<line>
 *                  index: <I> bound: <B> */
#ifndef IRON_TASKS_VIRTUAL
_Thread_local const char *iron_list_call_file = NULL;
_Thread_local int         iron_list_call_line = 0;
#endif

void iron_panic_index_oob(const char *site_file, int site_line,
                          int64_t index, int64_t bound) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("index out of bounds", site_file, site_line);
        /* noreturn — abort() inside */
    }
    /* A list method's runtime body passes its own name with line 0; the
     * emitter recorded the Iron line of the call, which is what to show.
     * An empty-list pop is not an index the program wrote. */
    bool empty_pop = site_line == 0 && site_file && strstr(site_file, "_pop") && index == -1;
    if (site_line == 0 && iron_list_call_line > 0 && iron_list_call_file) {
        site_file = iron_list_call_file;
        site_line = iron_list_call_line;
    }
    const char *sf = site_file ? site_file : "<unknown>";

    if (empty_pop) {
        if (s_iron_panic_format == 1) {
            fputs("{\"panic\":\"pop_empty\",\"site\":", stderr);
            write_json_site(sf, site_line);
            fputs("}\n", stderr);
        } else {
            fputs("iron: pop from an empty list\n", stderr);
            fprintf(stderr, "  site: %s:%d\n", sf, site_line);
        }
        fflush(stdout);
        fflush(stderr);
        abort();
    }

    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"index_oob\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"index\":%lld,\"bound\":%lld",
                (long long)index, (long long)bound);
        fputc('}', stderr);
        fputc('\n', stderr);
    } else {
        fputs("iron: index out of bounds\n", stderr);
        fprintf(stderr, "  site: %s:%d\n", sf, site_line);
        fprintf(stderr, "  index: %lld bound: %lld\n",
                (long long)index, (long long)bound);
    }
    /* Buffered stdout dies with abort(); flush it so a panicking program
     * keeps every line it printed before the panic. */
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A view slice, spare or commit outside its range (manual 2.15). */
#undef iron_panic_view_range
void iron_panic_view_range(const char *site_file, int site_line,
                           int64_t start, int64_t end, int64_t len) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_panic_destructor_aborted(iron_current_dropping_type, __FILE__, __LINE__);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"view_range\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"start\":%lld,\"end\":%lld,\"length\":%lld}\n",
                (long long)start, (long long)end, (long long)len);
    } else {
        fputs("iron: range out of bounds\n", stderr);
        fprintf(stderr, "  site: %s:%d\n", sf, site_line);
        fprintf(stderr, "  start: %lld end: %lld length: %lld\n",
                (long long)start, (long long)end, (long long)len);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

void iron_panic_key_missing(const char *site_file, int site_line) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("key not found", site_file, site_line);
        /* noreturn: abort() inside */
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"key_missing\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fputs("}\n", stderr);
    } else {
        fputs("iron: key not found in map\n", stderr);
        fprintf(stderr, "  site: %s:%d\n", sf, site_line);
        fputs("  hint: check with has(key) first, or use find(key) or get_or(key, default)\n", stderr);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

void iron_panic_iface_rebound(const char *site_file, int site_line,
                              const char *iface_name, const char *expected_impl) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("interface variable rebound during a method call", site_file, site_line);
        /* noreturn — abort() inside */
    }
    const char *sf = site_file ? site_file : "<unknown>";
    const char *in = iface_name ? iface_name : "<interface>";
    const char *ei = expected_impl ? expected_impl : "<type>";

    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"iface_rebound\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fputs(",\"interface\":", stderr);
        write_json_string(in);
        fputs(",\"expected\":", stderr);
        write_json_string(ei);
        fputc('}', stderr);
        fputc('\n', stderr);
    } else {
        fputs("iron: interface parameter rebound to a different implementor\n", stderr);
        fprintf(stderr, "  site: %s:%d\n", sf, site_line);
        fprintf(stderr, "  a `var %s` parameter was passed a `var %s` binding, but the\n"
                        "  callee attempted to store another implementor. The assignment\n"
                        "  cannot store that value into the %s binding\n", in, ei, ei);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

void iron_panic_div_by_zero(const char *site_file, int site_line) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("division by zero", site_file, site_line);
        /* noreturn — abort() inside */
    }
    const char *sf = site_file ? site_file : "<unknown>";

    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"div_by_zero\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fputc('}', stderr);
        fputc('\n', stderr);
    } else {
        fputs("iron: integer division by zero\n", stderr);
        fprintf(stderr, "  site: %s:%d\n", sf, site_line);
    }
    /* Buffered stdout dies with abort(); flush it so a panicking program
     * keeps every line it printed before the panic. */
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A raylib resource used after the call that freed it (#3118): an unload, or
 * one that gave it back changed.
 * JSON channel:  {"panic":"unloaded_resource","call":"Wave.copy","type":"Wave"}
 * Text channel:  iron: Wave.copy uses a Wave that was freed
 *                  hint: ... */
void iron_panic_unloaded_resource(const char *type, const char *call) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("a use of a raylib resource that was freed", call, 0);
        /* noreturn: abort() inside */
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"unloaded_resource\",\"call\":", stderr);
        write_json_string(call);
        fputs(",\"type\":", stderr);
        write_json_string(type);
        fputs("}\n", stderr);
    } else {
        fprintf(stderr, "iron: %s uses %s %s that was freed\n", call,
                strchr("AEIOU", type[0]) ? "an" : "a", type);
        fputs("  hint: unload() frees the value it is called on, and so does a method that "
              "gives back a changed one: go on with the value it returned, and unload "
              "once, after the last use\n", stderr);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A raylib call that needs the window, made when no window is open: before
 * Window.init(), after Window.close(), or after a Window.init() that could
 * not open one (no display). raylib keeps its OpenGL state, its window
 * handle and its default font only while a window is open; without this
 * check the call reads through null or freed pointers (#1786).
 * JSON channel:  {"panic":"no_window","call":"Draw.rectangle"}
 * Text channel:  iron: Draw.rectangle needs a window, and none is open
 *                  hint: ... */
void iron_panic_no_window(const char *call) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    const char *name = call ? call : "<unknown>";
    if (iron_in_destructor) {
        iron_destructor_panic("a raylib call that needs a window, with none open", name, 0);
        /* noreturn: abort() inside */
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"no_window\",\"call\":", stderr);
        write_json_string(name);
        fputs("}\n", stderr);
    } else {
        fprintf(stderr, "iron: %s needs a window, and none is open\n", name);
        fputs("  hint: call it after Window.init() and before Window.close(); "
              "Window.is_ready() is false when the window could not be opened\n", stderr);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A format of Text.format_* that does not take the value (#1888): the
 * program wrote it, and printf would read an argument that is not there.
 * JSON channel:  {"panic":"text_format","call":"Text.format_i","format":"%s"}
 * Text channel:  iron: Text.format_i with a format that does not take an Int32
 *                  format: %s */
void iron_panic_text_format(const char *call, const char *takes, const char *format) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    const char *name = call ? call : "<unknown>";
    if (iron_in_destructor) {
        iron_destructor_panic("a format that does not take the value", name, 0);
        /* noreturn: abort() inside */
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"text_format\",\"call\":", stderr);
        write_json_string(name);
        fputs(",\"format\":", stderr);
        write_json_string(format);
        fputs("}\n", stderr);
    } else {
        fprintf(stderr, "iron: %s with a format that does not take %s\n", name, takes);
        fprintf(stderr, "  format: %s\n", format);
        fputs("  hint: a format has at most one conversion, of the value's type; "
              "%% is the percent sign\n", stderr);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A FileHandle operation with a negative count, offset or size (#2209):
 * the caller could have ruled the number out, and nothing sensible stands
 * in for it (a read of -1 bytes as "" would read as the end of the file).
 * JSON channel:  {"panic":"filehandle_negative","operation":"read_at","argument":"offset","value":N}
 * Text channel:  iron: FileHandle.read_at with a negative offset
 *                  offset: <N> */
/* One text of a signal handler, by write() alone. */
static void put_raw(const char *text) {
    size_t left = strlen(text);
    while (left > 0) {
#ifdef _WIN32
        int put = _write(2, text, (unsigned)left);
#else
        ssize_t put = write(2, text, left);
        if (put < 0 && errno == EINTR) continue;
#endif
        if (put <= 0) return;
        text += put;
        left -= (size_t)put;
    }
}

static void put_raw_json(const char *text) {
    put_raw("\"");
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        static const char hex[] = "0123456789abcdef";
        char one[7] = { (char)*p, 0 };
        if (*p == '"' || *p == '\\') {
            one[0] = '\\';
            one[1] = (char)*p;
        } else if (*p < 0x20) {
            memcpy(one, "\\u00", 4);
            one[4] = hex[*p >> 4];
            one[5] = hex[*p & 15];
        }
        put_raw(one);
    }
    put_raw("\"");
}

/* (No flush of stdout: the read may have happened inside a call of the C
 * library that holds its lock.) */
void iron_panic_mapped_file_read(const char *path, int64_t at, bool shorter) {
    char digits[24];
    char *number = digits + sizeof digits - 1;
    *number = '\0';
    uint64_t left = (uint64_t)at;
    do { *--number = (char)('0' + left % 10); } while ((left /= 10) != 0);
    if (s_iron_panic_format == 1) {
        put_raw("{\"panic\":\"mapped_file_read\",\"path\":");
        put_raw_json(path);
        put_raw(",\"at\":");
        put_raw(number);
        put_raw(shorter ? ",\"shorter\":true}\n" : ",\"shorter\":false}\n");
    } else {
        put_raw(shorter ? "iron: a mapped file became shorter while it was read: "
                        : "iron: a mapped file could not be read: ");
        put_raw(path);
        put_raw("\n  byte ");
        put_raw(number);
        put_raw(shorter ? " is past its end now: another program cut the file (MappedFile.snapshot\n"
                          "  maps a copy of its own where the file system can clone, and FileHandle\n"
                          "  reads give an error instead)\n"
                        : ": the system reports an error of the device\n");
    }
    abort();
}

void iron_panic_mapped_file_closed(const char *path) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) iron_destructor_panic("MappedFile.bytes() after close()", path, 0);
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"mapped_file_closed\",\"path\":", stderr);
        write_json_string(path);
        fputs("}\n", stderr);
    } else {
        fprintf(stderr, "iron: MappedFile.bytes() after close(): %s\n", path);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

void iron_panic_filehandle_argument(const char *operation, const char *what, int64_t value) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    const char *op = operation ? operation : "operation";
    const char *name = what ? what : "argument";
    if (iron_in_destructor) {
        iron_destructor_panic("a FileHandle operation with a negative argument", name, 0);
        /* noreturn: abort() inside */
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"filehandle_negative\",\"operation\":", stderr);
        write_json_string(op);
        fputs(",\"argument\":", stderr);
        write_json_string(name);
        fprintf(stderr, ",\"value\":%lld}\n", (long long)value);
    } else {
        fprintf(stderr, "iron: FileHandle.%s with a negative %s\n", op, name);
        fprintf(stderr, "  %s: %lld\n", name, (long long)value);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

void iron_panic_compress_argument(const char *type, const char *operation, const char *what,
                                  int64_t value, int64_t low, int64_t high) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    const char *owner = type ? type : "Compress";
    const char *op = operation ? operation : "operation";
    const char *name = what ? what : "argument";
    if (iron_in_destructor) {
        iron_destructor_panic("a compress operation with an argument out of range", name, 0);
        /* noreturn: abort() inside */
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"compress_argument\",\"type\":", stderr);
        write_json_string(owner);
        fputs(",\"operation\":", stderr);
        write_json_string(op);
        fputs(",\"argument\":", stderr);
        write_json_string(name);
        fprintf(stderr, ",\"value\":%lld", (long long)value);
        if (high >= low) fprintf(stderr, ",\"low\":%lld,\"high\":%lld", (long long)low, (long long)high);
        fputs("}\n", stderr);
    } else {
        if (high >= low)
            fprintf(stderr, "iron: %s.%s with a %s outside %lld to %lld\n", owner, op, name,
                    (long long)low, (long long)high);
        else
            fprintf(stderr, "iron: %s.%s with a negative %s\n", owner, op, name);
        fprintf(stderr, "  %s: %lld\n", name, (long long)value);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* Generated input of a test (iron_runtime.h). */
void iron_panic_test_input(const char *what) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic(what, NULL, 0);
        /* noreturn: abort() inside */
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"test_input\",\"message\":", stderr);
        write_json_string(what);
        fputs("}\n", stderr);
    } else {
        fprintf(stderr, "iron: %s\n", what);
    }
    fflush(stderr);
    abort();
}

/* write_at on a handle opened with OpenMode.Append: every write of such a
 * handle goes to the end of the file, so a write at an offset is a
 * contradiction in the program's own text.
 * JSON channel:  {"panic":"filehandle_write_at_append"}
 * Text channel:  iron: FileHandle.write_at on a file opened with OpenMode.Append */
void iron_panic_filehandle_append(void) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("FileHandle.write_at on a file opened with OpenMode.Append",
                              "write_at", 0);
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"filehandle_write_at_append\"}\n", stderr);
    } else {
        fputs("iron: FileHandle.write_at on a file opened with OpenMode.Append\n", stderr);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* IO.read_range with a negative offset or a negative max_bytes: no piece
 * of a file starts before its first byte or holds fewer than zero bytes,
 * and the caller could have ruled the number out (#1851). An empty piece
 * in its place would read as the end of the file.
 * JSON channel:  {"panic":"read_range_negative","argument":"offset","value":N}
 * Text channel:  iron: IO.read_range with a negative offset
 *                  offset: <N> */
void iron_panic_read_range(const char *what, int64_t value) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    const char *name = what ? what : "argument";
    if (iron_in_destructor) {
        iron_destructor_panic("IO.read_range with a negative offset or max_bytes", name, 0);
        /* noreturn: abort() inside */
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"read_range_negative\",\"argument\":", stderr);
        write_json_string(name);
        fprintf(stderr, ",\"value\":%lld}\n", (long long)value);
    } else {
        fprintf(stderr, "iron: IO.read_range with a negative %s\n", name);
        fprintf(stderr, "  %s: %lld\n", name, (long long)value);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A raylib call that is given a list of bytes shorter than what raylib
 * reads from it (#1942): raylib takes a pointer and computes the size from
 * the texture, so the shim compares the two before the call. `pixels` is
 * false for the bytes of a uniform (#1888; "panic":"short_list").
 * JSON channel:  {"panic":"short_pixels","call":"Texture.update","need":N,"have":M}
 * Text channel:  iron: Texture.update needs N bytes of pixels, and the list has M
 *                  hint: ... */
void iron_panic_short_pixels(const char *call, bool pixels, int64_t need, int64_t have) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    const char *name = call ? call : "<unknown>";
    if (iron_in_destructor) {
        iron_destructor_panic("a list shorter than what is read from it", name, 0);
        /* noreturn: abort() inside */
    }
    if (s_iron_panic_format == 1) {
        fprintf(stderr, "{\"panic\":\"%s\",\"call\":", pixels ? "short_pixels" : "short_list");
        write_json_string(name);
        fprintf(stderr, ",\"need\":%lld,\"have\":%lld}\n", (long long)need, (long long)have);
    } else {
        fprintf(stderr, "iron: %s needs %lld bytes%s, and the list has %lld\n",
                name, (long long)need, pixels ? " of pixels" : "", (long long)have);
        if (pixels)
            fputs("  hint: the list holds width x height pixels in the texture's format; "
              "Color.pixel_data_size(width, height, format) is that number of bytes\n", stderr);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* Texture.update_rec with a rectangle that is not inside the texture
 * (#1942). x, y, width and height are the rectangle as raylib would use
 * it (whole pixels). `whole` is false for a rectangle with a coordinate
 * that is not a number or is beyond any pixel count; the four numbers are
 * then not printed.
 * JSON channel:  {"panic":"rectangle_outside","call":"Texture.update_rec",
 *                 "rectangle":[x,y,w,h],"size":[W,H]}   ("rectangle":null)
 * Text channel:  iron: Texture.update_rec: the rectangle 3,0 2x1 is not inside the texture (4x4)
 *                iron: Texture.update_rec: the rectangle has a coordinate that is not a number
 *                      or is out of range (the texture is 4x4)
 *                  hint: ... */
void iron_panic_rectangle_outside(const char *call, bool whole, int64_t x, int64_t y, int64_t width,
                                  int64_t height, int64_t in_width, int64_t in_height) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    const char *name = call ? call : "<unknown>";
    if (iron_in_destructor) {
        iron_destructor_panic("a rectangle that is not inside the texture", name, 0);
        /* noreturn: abort() inside */
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"rectangle_outside\",\"call\":", stderr);
        write_json_string(name);
        if (whole) {
            fprintf(stderr, ",\"rectangle\":[%lld,%lld,%lld,%lld]",
                    (long long)x, (long long)y, (long long)width, (long long)height);
        } else {
            fputs(",\"rectangle\":null", stderr);
        }
        fprintf(stderr, ",\"size\":[%lld,%lld]}\n", (long long)in_width, (long long)in_height);
    } else {
        if (whole) {
            fprintf(stderr, "iron: %s: the rectangle %lld,%lld %lldx%lld is not inside the texture (%lldx%lld)\n",
                    name, (long long)x, (long long)y, (long long)width, (long long)height,
                    (long long)in_width, (long long)in_height);
        } else {
            fprintf(stderr, "iron: %s: the rectangle has a coordinate that is not a number "
                    "or is out of range (the texture is %lldx%lld)\n",
                    name, (long long)in_width, (long long)in_height);
        }
        fputs("  hint: x and y are from 0, and x + width and y + height are at most "
              "the texture's width and height\n", stderr);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* An index, an offset or a count given to a raylib call, outside the range
 * it must lie in (#1888). `high` below `low` is a range with nothing in it.
 * JSON channel:  {"panic":"argument_range","call":"Touch.get_position","argument":"index","value":N,"low":0,"high":7}
 * Text channel:  iron: Touch.get_position with index outside 0 to 7
 *                  index: <N> */
void iron_panic_argument_range(const char *call, const char *what, int64_t value, int64_t low, int64_t high) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    const char *name = call ? call : "<unknown>";
    const char *argument = what ? what : "argument";
    if (iron_in_destructor) {
        iron_destructor_panic("a call with an argument out of range", name, 0);
        /* noreturn: abort() inside */
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"argument_range\",\"call\":", stderr);
        write_json_string(name);
        fputs(",\"argument\":", stderr);
        write_json_string(argument);
        fprintf(stderr, ",\"value\":%lld,\"low\":%lld,\"high\":%lld}\n",
                (long long)value, (long long)low, (long long)high);
    } else {
        if (high >= low)
            fprintf(stderr, "iron: %s with %s outside %lld to %lld\n", name, argument,
                    (long long)low, (long long)high);
        else
            fprintf(stderr, "iron: %s with %s, where there is nothing to choose from\n", name, argument);
        fprintf(stderr, "  %s: %lld\n", argument, (long long)value);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A rectangle that has no pixel on the image it is taken from (#1888).
 * JSON channel:  {"panic":"rectangle_beside","call":"Image.crop","rectangle":"9,9 4x4","size":[8,8]}
 * Text channel:  iron: Image.crop: the rectangle 9,9 4x4 has no pixel on the image (8x8) */
void iron_panic_rectangle_beside(const char *call, double x, double y, double width, double height,
                                 int64_t in_width, int64_t in_height) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    const char *name = call ? call : "<unknown>";
    char rectangle[128];
    snprintf(rectangle, sizeof rectangle, "%g,%g %gx%g", x, y, width, height);
    if (iron_in_destructor) {
        iron_destructor_panic("a rectangle that has no pixel on the image", name, 0);
        /* noreturn: abort() inside */
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"rectangle_beside\",\"call\":", stderr);
        write_json_string(name);
        fprintf(stderr, ",\"rectangle\":\"%s\",\"size\":[%lld,%lld]}\n", rectangle,
                (long long)in_width, (long long)in_height);
    } else {
        fprintf(stderr, "iron: %s: the rectangle %s has no pixel on the image (%lldx%lld)\n",
                name, rectangle, (long long)in_width, (long long)in_height);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A shift by a negative count. Counts of the operand's width or more are
 * defined (<< gives 0, >> the sign fill); a negative count is a bug.
 * JSON channel:  {"panic":"negative_shift","site":{...},"count":N}
 * Text channel:  iron: shift by a negative count
 *                  site: <file>:<line>
 *                  count: <N> */
void iron_panic_negative_shift(const char *site_file, int site_line, int64_t count) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("negative shift count", site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"negative_shift\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"count\":%lld}\n", (long long)count);
    } else {
        fputs("iron: shift by a negative count\n", stderr);
        fprintf(stderr, "  site: %s:%d\n  count: %lld\n", sf, site_line, (long long)count);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* `v` as a value of the integer type named `type`: "Int8" keeps 8 bits,
 * "Int" and "UInt" all 64. */
static uint64_t overflow_operand(const char *type, uint64_t v) {
    const char *digits = type + strcspn(type, "0123456789");
    int width = *digits ? atoi(digits) : 64;
    if (width >= 64) return v;
    v &= (UINT64_C(1) << width) - 1;
    if (type[0] != 'U' && (v >> (width - 1))) v |= ~((UINT64_C(1) << width) - 1);
    return v;
}

const char *iron_int_overflow_text(char *buf, size_t size, char op, const char *type,
                                   uint64_t left, uint64_t right) {
    if (op == '+') left -= right;
    else if (op == '-') left += right;
    left = overflow_operand(type, left);
    right = overflow_operand(type, right);
    char l[32], r[32];
    if (type[0] == 'U') {
        snprintf(l, sizeof(l), "%llu", (unsigned long long)left);
        snprintf(r, sizeof(r), "%llu", (unsigned long long)right);
    } else {
        snprintf(l, sizeof(l), "%lld", (long long)left);
        snprintf(r, sizeof(r), "%lld", (long long)right);
    }
    if (op == 'n') snprintf(buf, size, l[0] == '-' ? "-(%s) does not fit in %s"
                                                   : "-%s does not fit in %s", l, type);
    else snprintf(buf, size, "%s %c %s does not fit in %s", l, op, r, type);
    return buf;
}

/* An integer result that does not fit in its type (--check-overflow, #3613).
 * JSON channel:  {"panic":"integer_overflow","site":{...},"operation":"..."}
 * Text channel:  iron: integer overflow
 *                  site: <file>:<line>
 *                  operation: 250 + 10 does not fit in UInt8 */
void iron_panic_int_overflow(const char *site_file, int site_line, char op, const char *type,
                             uint64_t left, uint64_t right) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("integer overflow", site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    char text[128];
    iron_int_overflow_text(text, sizeof(text), op, type, left, right);
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"integer_overflow\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"operation\":\"%s\"}\n", text);
    } else {
        fputs("iron: integer overflow\n", stderr);
        fprintf(stderr, "  site: %s:%d\n  operation: %s\n", sf, site_line, text);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* fill(n, v) with a negative count: a list cannot have fewer than zero
 * elements, and the caller could have ruled the count out before the call.
 * JSON channel:  {"panic":"fill_negative_count","site":{...},"count":N}
 * Text channel:  iron: fill with a negative count
 *                  site: <file>:<line>
 *                  count: <N> */
void iron_panic_fill_count(const char *site_file, int site_line, int64_t count) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("fill with a negative count", site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"fill_negative_count\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"count\":%lld}\n", (long long)count);
    } else {
        fputs("iron: fill with a negative count\n", stderr);
        fprintf(stderr, "  site: %s:%d\n  count: %lld\n", sf, site_line, (long long)count);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* xs.view() or xs.view_mut() of a list made with `layout: soa`, reached
 * through a place whose type is `[T]` (#2368).
 * JSON channel:  {"panic":"view_of_columns","site":{...}}
 * Text channel:  iron: view of a list kept in columns
 *                  site: <file>:<line>
 *                  <what to do instead> */
void iron_panic_view_of_columns(const char *site_file, int site_line) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("view of a list kept in columns", site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"view_of_columns\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fputs("}\n", stderr);
    } else {
        fputs("iron: view of a list kept in columns\n", stderr);
        fprintf(stderr, "  site: %s:%d\n", sf, site_line);
        fputs("  the list was made with `layout: soa`, so its elements do not lie one after\n"
              "  the other; loop over the list itself or index it, or make it without the\n"
              "  attribute\n", stderr);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* f.to_fixed(decimals) with a negative number of decimals: a number
 * cannot have fewer than zero digits after the point (#1820).
 * JSON channel:  {"panic":"to_fixed_negative_decimals","site":{...},"decimals":N}
 * Text channel:  iron: to_fixed with a negative number of decimals
 *                  site: <file>:<line>
 *                  decimals: <N> */
void iron_panic_to_fixed_decimals(const char *site_file, int site_line, int64_t decimals) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("to_fixed with a negative number of decimals", site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"to_fixed_negative_decimals\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"decimals\":%lld}\n", (long long)decimals);
    } else {
        fputs("iron: to_fixed with a negative number of decimals\n", stderr);
        fprintf(stderr, "  site: %s:%d\n  decimals: %lld\n", sf, site_line, (long long)decimals);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* s.repeat(n) with a negative count: a text cannot be repeated fewer than
 * zero times, and the caller could have ruled the count out (#1874).
 * JSON channel:  {"panic":"repeat_negative_count","site":{...},"count":N}
 * Text channel:  iron: repeat with a negative count
 *                  site: <file>:<line>
 *                  count: <N> */
void iron_panic_repeat_count(const char *site_file, int site_line, int64_t count) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("repeat with a negative count", site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"repeat_negative_count\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"count\":%lld}\n", (long long)count);
    } else {
        fputs("iron: repeat with a negative count\n", stderr);
        fprintf(stderr, "  site: %s:%d\n  count: %lld\n", sf, site_line, (long long)count);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* String.from_byte(b) with a value outside 0..255: no byte has that value,
 * and the caller could have ruled it out (#1874).
 * JSON channel:  {"panic":"from_byte_range","site":{...},"value":N}
 * Text channel:  iron: from_byte of a value that is not a byte (0 to 255)
 *                  site: <file>:<line>
 *                  value: <N> */
void iron_panic_byte_value(const char *site_file, int site_line, int64_t value) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("from_byte of a value that is not a byte", site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"from_byte_range\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"value\":%lld}\n", (long long)value);
    } else {
        fputs("iron: from_byte of a value that is not a byte (0 to 255)\n", stderr);
        fprintf(stderr, "  site: %s:%d\n  value: %lld\n", sf, site_line, (long long)value);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* Math.random_int(min, max) with max below min: no integer lies in the
 * range, and the caller could have ruled the bounds out (#1875).
 * JSON channel:  {"panic":"random_int_range","site":{...},"min":N,"max":M}
 * Text channel:  iron: random_int with max below min
 *                  site: <file>:<line>
 *                  min: <N> max: <M> */
void iron_panic_random_int_range(const char *site_file, int site_line, int64_t min, int64_t max) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("random_int with max below min", site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"random_int_range\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"min\":%lld,\"max\":%lld}\n", (long long)min, (long long)max);
    } else {
        fputs("iron: random_int with max below min\n", stderr);
        fprintf(stderr, "  site: %s:%d\n  min: %lld max: %lld\n", sf, site_line,
                (long long)min, (long long)max);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* Channel[T](capacity) with a capacity below 1, or above what a channel
 * can count (INT_MAX): the caller could have ruled it out (#1878). A C
 * caller of Iron_channel_create has no Iron line and gets no site line.
 * JSON channel:  {"panic":"channel_capacity","site":{...},"capacity":N}
 * Text channel:  iron: Channel with a capacity below 1
 *                or    iron: Channel with a capacity above 2147483647
 *                  site: <file>:<line>
 *                  capacity: <N> */
void iron_panic_channel_capacity(const char *site_file, int site_line, int64_t capacity) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    const char *what = capacity < 1 ? "Channel with a capacity below 1"
                                    : "Channel with a capacity above 2147483647";
    if (iron_in_destructor) {
        iron_destructor_panic(what, site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"channel_capacity\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"capacity\":%lld}\n", (long long)capacity);
    } else {
        fprintf(stderr, "iron: %s\n", what);
        fprintf(stderr, "  site: %s:%d\n  capacity: %lld\n", sf, site_line,
                (long long)capacity);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

void iron_panic_channel_closed(const char *site_file, int site_line, bool send) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    const char *what = send ? "send on a closed channel" : "recv on a closed channel that is empty";
    if (iron_in_destructor) {
        iron_destructor_panic(what, site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fprintf(stderr, "{\"panic\":\"channel_closed\",\"call\":\"%s\",\"site\":", send ? "send" : "recv");
        write_json_site(sf, site_line);
        fputs("}\n", stderr);
    } else {
        fprintf(stderr, "iron: %s\n  site: %s:%d\n", what, sf, site_line);
        fputs(send ? "  close a channel when nobody sends on it any more\n"
                   : "  next() gives null when no more items come\n", stderr);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A ranked lock taken while the thread holds one whose rank is not higher
 * (#3344): the order in which the program takes its locks is not the one
 * the ranks say, and with another thread in the other order both could wait
 * for ever. `kind` is "Mutex", "RWLock read" or "RWLock write".
 * JSON channel:  {"panic":"lock_order","site":{...},"lock":"Mutex","rank":N,
 *                 "held_site":{...},"held_lock":"Mutex","held_rank":N}
 * Text channel:  iron: Mutex lock of rank 2 taken while this thread holds a lock of rank 1
 *                  site: <file>:<line>
 *                  held: Mutex lock of rank 1, taken at <file>:<line>
 *                  help: ... */
void iron_panic_lock_order(const char *kind, int64_t rank, const char *site_file, int site_line,
                           const char *held_kind, int64_t held_rank, const char *held_file,
                           int held_line) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("locks taken out of the order of their ranks", site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    const char *hf = held_file ? held_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"lock_order\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"lock\":\"%s\",\"rank\":%lld,\"held_site\":", kind, (long long)rank);
        write_json_site(hf, held_line);
        fprintf(stderr, ",\"held_lock\":\"%s\",\"held_rank\":%lld}\n", held_kind,
                (long long)held_rank);
    } else {
        fprintf(stderr, "iron: %s lock of rank %lld taken while this thread holds a lock of rank %lld\n",
                kind, (long long)rank, (long long)held_rank);
        fprintf(stderr, "  site: %s:%d\n  held: %s lock of rank %lld, taken at %s:%d\n", sf, site_line,
                held_kind, (long long)held_rank, hf, held_line);
        fputs("  help: a thread that holds a ranked lock may take only locks of a lower rank\n", stderr);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A bound of random_float as text: the shortest decimal that reads back as
 * the same double, or nan, inf, -inf. */
static void format_float_bound(char *buf, size_t cap, double v) {
    if (v != v) { snprintf(buf, cap, "nan"); return; }
    if (v - v != 0.0) { snprintf(buf, cap, v > 0.0 ? "inf" : "-inf"); return; }
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(buf, cap, "%.*g", prec, v);
        if (strtod(buf, NULL) == v) return;
    }
}

/* Math.random_float(min, max) with max below min, or with a bound that is
 * NaN or infinite: no number can be drawn between such bounds, and the
 * caller could have ruled them out (#1875).
 * JSON channel:  {"panic":"random_float_range","site":{...},"min":A,"max":B}
 *                (a bound that is not finite is the string "nan", "inf" or
 *                "-inf", since JSON has no such number)
 * Text channel:  iron: random_float with max below min
 *                or    iron: random_float with a bound that is not a finite number
 *                  site: <file>:<line>
 *                  min: <A> max: <B> */
void iron_panic_random_float_range(const char *site_file, int site_line, double min, double max) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    int finite = (min - min == 0.0) && (max - max == 0.0);
    const char *what = finite ? "random_float with max below min"
                              : "random_float with a bound that is not a finite number";
    if (iron_in_destructor) {
        iron_destructor_panic(what, site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    char a[40], b[40];
    format_float_bound(a, sizeof a, min);
    format_float_bound(b, sizeof b, max);
    if (s_iron_panic_format == 1) {
        const char *qa = (min - min == 0.0) ? "" : "\"";
        const char *qb = (max - max == 0.0) ? "" : "\"";
        fputs("{\"panic\":\"random_float_range\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"min\":%s%s%s,\"max\":%s%s%s}\n", qa, a, qa, qb, b, qb);
    } else {
        fprintf(stderr, "iron: %s\n", what);
        fprintf(stderr, "  site: %s:%d\n  min: %s max: %s\n", sf, site_line, a, b);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* OS.exit(code) with a status outside 0..255: the system would keep the
 * low 8 bits and the program would end with another status, 0 for 256
 * (#1876).
 * JSON channel:  {"panic":"exit_code_range","site":{...},"code":N}
 * Text channel:  iron: exit with a status that is not 0 to 255
 *                  site: <file>:<line>
 *                  code: <N> */
void iron_panic_exit_code(const char *site_file, int site_line, int64_t code) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("exit with a status that is not 0 to 255", site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"exit_code_range\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"code\":%lld}\n", (long long)code);
    } else {
        fputs("iron: exit with a status that is not 0 to 255\n", stderr);
        fprintf(stderr, "  site: %s:%d\n  code: %lld\n", sf, site_line, (long long)code);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A `String` argument of an `extern func` that holds a zero byte. The C
 * function takes a `const char *` and reads up to the first zero, so it
 * would be given a shorter, different text without any sign of it: an
 * order field or a symbol built from data with a zero byte in it would
 * reach a library cut short (#2448, #2489).
 * JSON channel:  {"panic":"extern_string_zero_byte","site":{...},"offset":N,"length":M}
 * Text channel:  iron: a String that holds a zero byte was passed to an extern func
 *                  site: <file>:<line>
 *                  zero byte at: <N> length: <M> */
void iron_panic_extern_string_zero(const char *site_file, int site_line,
                                   int64_t offset, int64_t length) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("a String that holds a zero byte was passed to an extern func",
                              site_file, site_line);
    }
    const char *sf = site_file ? site_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"extern_string_zero_byte\",\"site\":", stderr);
        write_json_site(sf, site_line);
        fprintf(stderr, ",\"offset\":%lld,\"length\":%lld}\n", (long long)offset, (long long)length);
    } else {
        fputs("iron: a String that holds a zero byte was passed to an extern func\n", stderr);
        fprintf(stderr, "  site: %s:%d\n  zero byte at: %lld length: %lld\n", sf, site_line,
                (long long)offset, (long long)length);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* OS.trap_shutdown_signals() when the system refuses the handler: the
 * program would otherwise run on believing that it handles the signal
 * (#1876). The text of the system's error is ASCII from strerror or
 * FormatMessage; anything else in it is written as '?' on the JSON channel.
 * JSON channel:  {"panic":"trap_signal_failed","signal":"SIGTERM","error":N,"message":"..."}
 * Text channel:  iron: cannot trap SIGTERM
 *                  error: <N> (<text>) */
void iron_panic_trap_signal(const char *signal_name, long error_code, const char *error_text) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    const char *name = signal_name ? signal_name : "a signal";
    const char *text = error_text ? error_text : "unknown error";
    if (s_iron_panic_format == 1) {
        fprintf(stderr, "{\"panic\":\"trap_signal_failed\",\"signal\":\"%s\",\"error\":%ld,\"message\":\"",
                name, error_code);
        for (const char *p = text; *p; p++) {
            unsigned char c = (unsigned char)*p;
            fputc(c < 0x20 || c >= 0x7f || c == '"' || c == '\\' ? '?' : c, stderr);
        }
        fputs("\"}\n", stderr);
    } else {
        fprintf(stderr, "iron: cannot trap %s\n  error: %ld (%s)\n", name, error_code, text);
    }
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* The fields an `init` has stored, dropped when the rest of it panics.
 *
 * iron_init_cleanup_register: link an entry of the init's frame into the
 *   thread's list. The entry is zero until then; one that is linked already
 *   (the field is stored again) stays where it is.
 * iron_init_cleanup_run_and_clear: drop the field of every entry, the last
 *   one first. Each entry leaves the list before its drop runs, so that a
 *   drop block that panics itself goes on with the rest and does not run
 *   again; that one is still reported as the panic of a destructor. The
 *   init puts the list back itself when it returns. */
void iron_init_cleanup_register(IronInitCleanupEntry *entry,
                                 void (*drop_fn)(void *),
                                 void *field_ptr) {
    if (!entry || entry->field_ptr) return;
    entry->drop_fn   = drop_fn;
    entry->field_ptr = field_ptr;
    entry->prev      = iron_init_cleanup_top;
    iron_init_cleanup_top = entry;
}

void iron_init_cleanup_run_and_clear(void) {
    bool in_destructor = iron_in_destructor;
    const char *dropping = iron_current_dropping_type;
    while (iron_init_cleanup_top) {
        IronInitCleanupEntry *e = iron_init_cleanup_top;
        iron_init_cleanup_top = e->prev;
        if (e->drop_fn && e->field_ptr) e->drop_fn(e->field_ptr);
    }
    iron_in_destructor = in_destructor;
    iron_current_dropping_type = dropping;
}

/* Phase 24 DROP-04 (Plan 24-03): panicking destructor abort.
 *
 * Called when any iron_panic_* fires while iron_in_destructor == true.
 * Mirrors iron_panic_bvec_oob (no malloc, fputs/fprintf only, reuses
 * s_iron_panic_format channel cache).
 * JSON channel: {"panic":"destructor_aborted","type":"<T>","drop_site":{"file":"<f>","line":<l>}}
 * Text channel: iron: destructor panicked\n  type: <T>\n  drop site: <f>:<l>\n */
void iron_panic_destructor_aborted(const char *type_name,
                                    const char *drop_site_file,
                                    int drop_site_line) {
    fflush(stdout);  /* the program's earlier output comes first */
    const char *tn = type_name      ? type_name      : "<unknown>";
    const char *df = drop_site_file ? drop_site_file : "<unknown>";

    if (s_iron_panic_format == 1) {
        /* JSON line — distinct "panic":"destructor_aborted" tag */
        fputs("{\"panic\":\"destructor_aborted\",\"type\":", stderr);
        write_json_string(tn);
        if (s_dtor_cause) {
            fputs(",\"cause\":", stderr);
            write_json_string(s_dtor_cause);
        }
        fputc(',', stderr);
        fputs("\"drop_site\":", stderr);
        write_json_site(df, drop_site_line);
        fputc('}', stderr);
        fputc('\n', stderr);
    } else {
        /* Text format */
        fputs("iron: destructor panicked\n", stderr);
        fprintf(stderr, "  type: %s\n", tn);
        if (s_dtor_cause) fprintf(stderr, "  cause: %s\n", s_dtor_cause);
        fprintf(stderr, "  %s: %s:%d\n", s_dtor_cause ? "site" : "drop site", df, drop_site_line);
    }
    if (s_dtor_rule) iron_borrow_audit_note(s_dtor_file, s_dtor_line, s_dtor_rule);
    /* Buffered stdout dies with abort(); flush it so a panicking program
     * keeps every line it printed before the panic. */
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* Phase 28 GA1 (Plan 28-02): arena-stale-pointer panic helper.
 *
 * Fired by iron_check_arena_pointer_gen when a fat pointer's generation
 * snapshot no longer matches the arena's live generation — i.e. the arena was
 * reset()/restore()'d since the pointer was taken. Mirrors
 * iron_panic_stale_pointer's dual text/JSON channel, in-destructor divert, and
 * init-cleanup pump. 2026-07 remediation: the text headline keeps the
 * generic "stale pointer dereference" substring (the corpus-wide
 * @expect-panic contract — 3.7-arena/panic_after_reset pins it now that the
 * ARENA checker is actually selected for arena-rooted pointers) with an
 * "(arena)" qualifier for disambiguation; the JSON channel keeps its fully
 * distinct "panic":"arena_pointer" tag. hdr->size is reported when
 * available. noreturn (abort). */
void iron_panic_arena_stale(const char *deref_file,
                            int deref_line,
                            const struct IronArenaAllocHdr *hdr) {
    fflush(stdout);  /* the program's earlier output comes first */
    /* Phase 24 DROP-04/05: init-time cleanup + drop-time abort divert */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("stale pointer dereference (arena)", deref_file, deref_line, "B1");
        /* noreturn — abort() inside */
    }
    const char *df = deref_file ? deref_file : "<unknown>";

    if (s_iron_panic_format == 1) {
        /* JSON line — distinct "panic":"arena_pointer" tag. */
        fputs("{\"panic\":\"arena_pointer\",\"deref_site\":", stderr);
        write_json_site(df, deref_line);
        if (hdr) {
            fprintf(stderr, ",\"allocation\":{\"size\":%llu}",
                    (unsigned long long)hdr->size);
        } else {
            fputs(",\"allocation\":null", stderr);
        }
        fputc('}', stderr);
        fputc('\n', stderr);
    } else {
        /* Text format — generic substring + arena qualifier (see header). */
        fputs("iron: stale pointer dereference (arena)\n", stderr);
        fprintf(stderr, "  deref site: %s:%d\n", df, deref_line);
        if (hdr) {
            fprintf(stderr, "  allocation: size=%llu\n",
                    (unsigned long long)hdr->size);
        }
    }
    iron_borrow_audit_note(df, deref_line, "B1");
    /* Buffered stdout dies with abort(); flush it so a panicking program
     * keeps every line it printed before the panic. */
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* `free` of a value that lives in an arena (#2980): the arena gives back
 * its cells together, one alone cannot be given back. */
void iron_panic_free_in_arena(const char *free_file, int free_line) {
    fflush(stdout);  /* the program's earlier output comes first */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor)
        iron_destructor_panic_rule("free of a value allocated in an arena", free_file, free_line, "B2");
    const char *ff = free_file ? free_file : "<unknown>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"free_in_arena\",\"free_site\":", stderr);
        write_json_site(ff, free_line);
        fputs("}\n", stderr);
    } else {
        fputs("iron: free of a value allocated in an arena\n", stderr);
        fprintf(stderr, "  free site: %s:%d\n", ff, free_line);
        fputs("  an arena releases its values together: `reset()`, `restore(point)`, or the end of the arena\n", stderr);
    }
    iron_borrow_audit_note(ff, free_line, "B2");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A value a method is running on was freed, or its arena reset or restored
 * past it, or its last rc handle released, before the method returned. */
void iron_panic_receiver_pinned(uint64_t gen) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("a value was freed or reset while one of its methods is running", NULL, 0, "B1");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"receiver_freed\"}\n", stderr);
    } else {
        fprintf(stderr, "iron: %s while one of its methods is running\n",
                (gen & IRON_GEN_ARENA_BIT) ? "an arena value was reset"
                                           : "a value was freed");
        fputs("  the method's receiver must outlive the call\n", stderr);
    }
    iron_borrow_audit_note(NULL, 0, "B1");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* An interface value was replaced or dropped while a method dispatched on it
 * was running (#650). */
void iron_recv_pinned_panic(void) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    /* The value was in use as one of its implementors, where an `is` test
     * narrowed the place, by a call given an address in it (#2849). */
    if (iron_recv_pinned_was_narrowed()) {
        if (iron_in_destructor) {
            iron_destructor_panic_rule("an interface value was replaced while a call that uses its implementor is running", NULL, 0, "B3");
        }
        if (s_iron_panic_format == 1) {
            fputs("{\"panic\":\"implementor_replaced\"}\n", stderr);
        } else {
            fputs("iron: an interface value was replaced while a call that uses its implementor is running\n", stderr);
            fputs("  a method called on the implementor an `is` test found, or on a part of it,\n"
                  "  or a call given it as a `var` or a pointer argument, is still running; the\n"
                  "  place must keep its value until the call returns (replace it afterwards,\n"
                  "  or work on a copy: `val v = place.part`)\n", stderr);
        }
        iron_borrow_audit_note(NULL, 0, "B3");
        fflush(stdout);
        fflush(stderr);
        abort();
    }
    if (iron_in_destructor) {
        iron_destructor_panic_rule("an interface value was replaced while one of its methods is running", NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"receiver_replaced\"}\n", stderr);
    } else {
        fputs("iron: an interface value was replaced while one of its methods is running\n", stderr);
        fputs("  the method's receiver must outlive the call\n", stderr);
    }
    iron_borrow_audit_note(NULL, 0, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A call reads a value it was given by value, where the caller keeps it,
 * and the place was set to null since the call tested it (#3068,
 * IRON_LENT_VALUE_CHECK). */
void iron_lent_value_null_panic(void) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("a value was set to null while a call that reads it is running", NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"value_set_null\"}\n", stderr);
    } else {
        fputs("iron: a value was set to null while a call that reads it is running\n", stderr);
        fputs("  a value that is never copied (an object declared nocopy, a lock, a channel,\n"
              "  a file) is read where the caller keeps it; the place must hold a value\n"
              "  until the call has read it (read what is needed first, or set the place\n"
              "  to null afterwards)\n", stderr);
    }
    iron_borrow_audit_note(NULL, 0, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* reverse() or sort() of an array of fixed size while a call has one of its
 * elements where it is (#3153): the call would go on with another one. */
void iron_elem_moved_panic(void) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("array reversed or sorted while a call that uses one of its elements is running", NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"array_element_moved\"}\n", stderr);
    } else {
        fputs("iron: array reversed or sorted while a call that uses one of its elements is running\n", stderr);
        fputs("  a method called on the element, or a call given it as a `var` or a pointer\n"
              "  argument, is still running and would go on with another element; reverse\n"
              "  or sort the array after the call returns, or give the call a copy\n"
              "  (`var v = array[i].copy()`)\n", stderr);
    }
    iron_borrow_audit_note(NULL, 0, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* An optional place was left null while a call given the address of the
 * value in it was running (#2336): a method that changes its receiver, or
 * a `var` parameter. */
void iron_opt_pinned_panic(void) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    /* An element left its bounded vector while a call given its address
     * was running (#2483): `pop()`, `remove(i)`, `clear()`, or a shorter
     * vector written over the vector or over what it lies in. */
    if (iron_opt_pinned_was_moved()) {
        /* The element is still there, in another slot (#3000):
         * `remove(j)` or `insert(j, v)` before it, `reverse()` or `sort()`
         * (#3160). */
        if (iron_in_destructor) {
            iron_destructor_panic_rule("an element moved in its bounded vector while a call that uses it is running", NULL, 0, "B3");
        }
        if (s_iron_panic_format == 1) {
            fputs("{\"panic\":\"element_moved_in_vector\"}\n", stderr);
        } else {
            fputs("iron: an element moved in its bounded vector while a call that uses it is running\n", stderr);
            fputs("  a method called on the element, or a call given it as a `var` or a pointer\n"
                  "  argument, is still running; an element before it cannot be removed or\n"
                  "  inserted, nor the vector reversed or sorted, until the call returns (bind\n"
                  "  the value first: `val v = vector[i]`, or change the vector afterwards)\n", stderr);
        }
        iron_borrow_audit_note(NULL, 0, "B3");
        fflush(stdout);
        fflush(stderr);
        abort();
    }
    if (iron_opt_pinned_was_element()) {
        if (iron_in_destructor) {
            iron_destructor_panic_rule("an element left its bounded vector while a call that uses it is running", NULL, 0, "B3");
        }
        if (s_iron_panic_format == 1) {
            fputs("{\"panic\":\"element_left_vector\"}\n", stderr);
        } else {
            fputs("iron: an element left its bounded vector while a call that uses it is running\n", stderr);
            fputs("  a method called on the element, or a call given it as a `var` or a pointer\n"
                  "  argument, is still running; the vector must keep the element until the\n"
                  "  call returns (bind the value first: `val v = vector[i]`, or shorten the\n"
                  "  vector afterwards)\n", stderr);
        }
        iron_borrow_audit_note(NULL, 0, "B3");
        fflush(stdout);
        fflush(stderr);
        abort();
    }
    if (iron_in_destructor) {
        iron_destructor_panic_rule("a value was set to null while a call that changes it is running", NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"value_set_null\"}\n", stderr);
    } else {
        fputs("iron: a value was set to null while a call that changes it is running\n", stderr);
        fputs("  a method called on the value of an optional place, or a call given it as a\n"
              "  `var` argument, is still running; the place must hold a value until the\n"
              "  call returns (bind the value first: `val v = place`, or set the place to\n"
              "  null afterwards)\n", stderr);
    }
    iron_borrow_audit_note(NULL, 0, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* ── Values that end where the program can still name them (#2805) ────── */

typedef struct {
    uintptr_t   at;
    size_t      size;
    const char *type;     /* C name of the type; NULL for a global that has ended */
    bool        done;     /* released: nothing in it may be assigned */
} EndingValue;

#ifndef IRON_TASKS_VIRTUAL
_Thread_local bool iron_ending_on = false;
#endif
/* The values being ended, outermost first, and among them the parts that
 * have ended of the ones still open. One thread uses it. */
static EndingValue *s_ending = NULL;
static size_t       s_ending_len = 0, s_ending_cap = 0;

static void ending_push(const void *place, size_t size, const char *type, bool done) {
    if (s_ending_len == s_ending_cap) {
        size_t cap = s_ending_cap ? s_ending_cap * 2 : 32;
        EndingValue *grown = (EndingValue *)realloc(s_ending, cap * sizeof(*grown));
        if (!grown) iron_oom_abort("iron_panic.c:ending_push");
        s_ending = grown;
        s_ending_cap = cap;
    }
    s_ending[s_ending_len++] = (EndingValue){ (uintptr_t)place, size, type, done };
}

void iron_ending_begin(void) { iron_ending_on = true; }

size_t iron_ending_enter(const void *place, size_t size, const char *type) {
    ending_push(place, size, type, false);
    return s_ending_len;
}

/* The value noted at `at` (1 + its index) has ended, and its parts with
 * it. It stays noted while the value it is a part of is open; what lies
 * elsewhere (the object behind a handle, a value on the stack) is gone. */
void iron_ending_leave(size_t at) {
    if (at == 0 || at > s_ending_len) return;
    s_ending_len = at;
    EndingValue *v = &s_ending[at - 1];
    for (size_t i = at - 1; i-- > 0;) {
        if (s_ending[i].done) continue;
        if (v->at >= s_ending[i].at && v->at - s_ending[i].at < s_ending[i].size) {
            v->done = true;
            /* (the elements of an array end one after the other: one note) */
            if (at >= 2 && s_ending[at - 2].done && s_ending[at - 2].at + s_ending[at - 2].size == v->at) {
                s_ending[at - 2].size += v->size;
                s_ending_len = at - 1;
            }
            return;
        }
        break;
    }
    s_ending_len = at - 1;
}

/* A part of the innermost open value has ended (IRON_ENDING_PART). A part
 * whose own glue noted it is there already; the elements of an array make
 * one note, as in iron_ending_leave. */
void iron_ending_part(const void *place, size_t size) {
    uintptr_t at = (uintptr_t)place;
    EndingValue *last = s_ending_len ? &s_ending[s_ending_len - 1] : NULL;
    if (last && last->done) {
        if (at >= last->at && at + size <= last->at + last->size) return;
        if (last->at + last->size == at) {
            last->size += size;
            return;
        }
    }
    ending_push(place, size, NULL, true);
}

/* A global was released, and what it left was written (emit_value_left). */
void iron_ended_global(const void *place, size_t size) {
    ending_push(place, size, NULL, true);
}

static void ending_panic(const char *what, const char *json, const char *more) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) iron_destructor_panic_rule(what, NULL, 0, "B3");
    if (s_iron_panic_format == 1) {
        fprintf(stderr, "{\"panic\":\"%s\"}\n", json);
    } else {
        fprintf(stderr, "iron: %s\n%s", what, more);
    }
    iron_borrow_audit_note(NULL, 0, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A place of type `type` is about to be assigned (or taken out of). */
void iron_ending_check(const void *place, size_t size, const char *type) {
    uintptr_t at = (uintptr_t)place;
    bool gone = iron_rc_in_ended(place, size);   /* (its object ended before) */
    for (size_t i = 0; i < s_ending_len; i++) {
        const EndingValue *v = &s_ending[i];
        bool hit = v->done ? at < v->at + v->size && v->at < at + size
                           : at == v->at && strcmp(v->type, type) == 0;
        gone = gone || hit;
    }
    if (gone)
        ending_panic("value assigned while it was ending", "assigned_while_ending",
            "  at the end of the program a `drop` block assigned a global, or a part of\n"
            "  one, whose value is being released or was released before\n");
}

/* The glue of an object behind a handle ended with a count it did not
 * begin with: code it ran kept a handle to the object, or let go of the
 * one that is being released. */
void iron_ending_kept_panic(void) {
    ending_panic("shared object kept or replaced while it was ending", "kept_while_ending",
        "  the last handle to the object was released, and a `drop` block that ran\n"
        "  then stored another handle to it, or assigned the handle being released\n");
}

/* What a place holds whose function value has ended (iron_closure_end). */
void iron_closure_ended(void *env) {
    (void)env;
    ending_panic("function value called while it was ending", "called_while_ending",
        "  at the end of the program a `drop` block called a function value while\n"
        "  what it captured was being released, or after that\n");
}

/* A list, a map or a set was given elements by the glue of its own
 * elements while an operation was ending them (#2009, IRON_LIST_WALK_END). */
void iron_glue_changed_panic(void) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("collection changed while its elements were ending", NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"collection_changed_by_element\"}\n", stderr);
    } else {
        fputs("iron: collection changed while its elements were ending\n", stderr);
        fputs("  a list, a map or a set was cleared, replaced or freed, and the `drop` block\n"
              "  of one of its elements (or of a value an element holds) put elements into\n"
              "  the same collection; a `drop` block must leave the collection its value\n"
              "  is leaving alone\n", stderr);
    }
    iron_borrow_audit_note(iron_list_call_line > 0 ? iron_list_call_file : NULL,
                           iron_list_call_line, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A StringBuilder in the element of a `for` loop moved or gave away its
 * buffer while the round that reads the element was running (#2539). */
void iron_sb_pinned_panic(void) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("StringBuilder changed while a for loop is reading the element it is in", NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"builder_held\"}\n", stderr);
    } else {
        fputs("iron: StringBuilder changed while a for loop is reading the element it is in\n", stderr);
        fputs("  the variable of the loop reads the builder as it was when its round started;\n"
              "  the builder cannot grow, be finished, be replaced or be dropped until the\n"
              "  round is done with the variable (loop over the indices and name the\n"
              "  element, `xs[i]`, to change the builder under the loop)\n", stderr);
    }
    iron_borrow_audit_note(NULL, 0, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* What a view reads was moved or freed, or the list it was taken of lost
 * elements, by a call that ran a function value or through a parameter that
 * is the same place as another (#3001), and the view is read after it
 * (#2963). Or a task made the change, beside the function that holds the view
 * and may read it later (#3004). */
void iron_view_pinned_panic(void) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("value changed while a view of it is in use", NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"view_source_changed\"}\n", stderr);
    } else {
        fputs("iron: value changed while a view of it is in use\n", stderr);
        fputs("  a view (`xs.view()`, `s.bytes()`) is read after what it reads was changed, by\n"
              "  a function value that a call ran or through another parameter that is the\n"
              "  same value, or by a task: a list grew past its capacity, lost elements or was\n"
              "  freed, or a String or a StringBuilder was replaced (read what is needed before\n"
              "  the change, take the view again after it, or take it of a `copy()`)\n", stderr);
    }
    iron_borrow_audit_note(iron_list_call_line > 0 ? iron_list_call_file : NULL,
                           iron_list_call_line, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* The list is pinned only because one of its elements, or an interface
 * value in one, was lent by value (#2310): no pointer into it exists,
 * and the list may grow, so the text says what it may not do. */
void iron_list_lent_panic(void) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("list changed while one of its elements is lent by value", NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"list_element_lent\"}\n", stderr);
    } else {
        fputs("iron: list changed while one of its elements is lent by value\n", stderr);
        fputs("  a call that was given an element of the list by value, or a value kept in\n"
              "  one of its elements, or a `match` on the type of one, is still running;\n"
              "  the list can grow, and other elements can be inserted and removed, but\n"
              "  it cannot be cleared, replaced or freed until that is done (give the call\n"
              "  a copy, `f(xs[i].copy())`, to change the list freely under it)\n", stderr);
    }
    iron_borrow_audit_note(iron_list_call_line > 0 ? iron_list_call_file : NULL,
                           iron_list_call_line, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A list whose element is borrowed by a call in progress was grown past its
 * capacity, shrunk or freed (#543). */
void iron_list_pinned_panic(const void *buf) {
    if (buf && iron_view_is_pinned(buf) && !iron_builder_is_pinned(buf)) iron_view_pinned_panic();
    if (buf && iron_list_is_grow_pinned(buf) && !iron_list_is_pinned_hard(buf)) iron_list_lent_panic();
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("list changed while a pointer to one of its elements is in use", NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"list_borrowed\"}\n", stderr);
    } else {
        fputs("iron: list changed while a pointer to one of its elements is in use\n", stderr);
        fputs("  a call that received a pointer into the list, a method called on one of\n"
              "  its elements, a for loop over the list or a match arm that reads the payload\n"
              "  of one of its elements is still running; the list cannot grow past its\n"
              "  capacity, lose elements or be freed until it is done, nor be reversed or\n"
              "  sorted while a call has one of its elements\n"
              "  (a list, a map or a set given to a call, and every one owned by a value\n"
              "  given to a call, is held the same way while the other arguments of the\n"
              "  call are evaluated and while the call runs)\n", stderr);
    }
    iron_borrow_audit_note(iron_list_call_line > 0 ? iron_list_call_file : NULL,
                           iron_list_call_line, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* The `Box` whose contents an operation was given the address of
 * (`g.unwrap().add(f())`, `f(p, g())` with a pointer into it) was about to be
 * freed by a later operand (#4363): the operation would read and write freed
 * memory. */
static IRON_NORETURN void cell_freed_panic(int owner, const char *text) {
    static const char *const said[] = {
        [IRON_OWNER_BOX] = "a Box was freed while a pointer into it is in use",
        [IRON_OWNER_LIST] = "list changed while a pointer to one of its elements is in use",
        [IRON_OWNER_SHARED] = "a shared object was released while a pointer into it is in use",
        [IRON_OWNER_BLOCK] = "memory was freed while a pointer into it is in use",
        [IRON_OWNER_VECTOR] = "an element left its bounded vector while a pointer to it is in use",
    };
    static const char *const keys[] = {
        [IRON_OWNER_BOX] = "box_in_use", [IRON_OWNER_LIST] = "list_borrowed",
        [IRON_OWNER_SHARED] = "object_in_use", [IRON_OWNER_BLOCK] = "memory_in_use",
        [IRON_OWNER_VECTOR] = "element_in_use",
    };
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) iron_destructor_panic_rule(said[owner], NULL, 0, "B3");
    if (s_iron_panic_format == 1) {
        fprintf(stderr, "{\"panic\":\"%s\"}\n", keys[owner]);
    } else {
        fprintf(stderr, "iron: %s\n", said[owner]);
        fputs(text, stderr);
    }
    iron_borrow_audit_note(NULL, 0, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}
void iron_cell_in_use_panic(int owner) {
    if (owner == IRON_OWNER_BOX)
        cell_freed_panic(owner, "  a call or an assignment was given what unwrap() of the Box leads to, or a\n"
                                "  pointer into it, and one of its later arguments, its index or its value\n"
                                "  replaces or frees the Box (evaluate that first and bind it to a name)\n");
    cell_freed_panic(owner, "  a call or an assignment was given an address Ptr.of made there, and one of its\n"
                            "  later arguments, its index or its value moves, removes or frees what is at\n"
                            "  that address (evaluate that first and bind it to a name)\n");
}

/* The same for a function whose receiver, or `var` or `nocopy` parameter, lay in the memory,
 * and which uses it after it, or what it called, freed it (#4368, #4372). */
void iron_cell_gone_panic(int owner) {
    if (owner == IRON_OWNER_BOX)
        cell_freed_panic(owner, "  a method, or a function given it by address, was called on what unwrap()\n"
                                "  of the Box leads to, and replaced or freed the Box before it was done with\n"
                                "  it (do that last, or read what is still needed into a variable first)\n");
    cell_freed_panic(owner, "  a method, or a function given it by address, was called through a pointer\n"
                            "  Ptr.of made, and moved, removed or freed what is at that address before it\n"
                            "  was done with it (do that last, or read what is still needed into a variable\n"
                            "  first)\n");
}

/* take() of an optional place (#1473) while an operation in progress reads
 * the value in it: the value would go to a new owner, which may release it
 * before the operation is done. A value that is assigned over is parked for
 * the reader instead (iron_match_park); a value that moves cannot be. */
void iron_take_held_panic(void) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("take() of a value that is in use", NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"take_in_use\"}\n", stderr);
    } else {
        fputs("iron: take() of a value that is in use\n", stderr);
        fputs("  a call that was given the value, a method called on it, a match arm that\n"
              "  reads it or the round of a `for` loop whose variable holds it is still\n"
              "  running; the value cannot move out of its place until it is done (assign\n"
              "  the place instead, or take the value afterwards)\n", stderr);
    }
    iron_borrow_audit_note(NULL, 0, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A part of a value that an operation in progress was given a copy of was
 * about to be released where the value is kept (#2320): an object with a
 * `drop` block, a lock or a channel inside the value, replaced or dropped
 * by something the operation ran. The operation would go on reading the
 * bytes of a part whose `drop` block has run. A list or a `Box` in such a
 * value stops the program in the same way when it would be freed.
 *
 * The same for the element the variable of a `for` loop is the bytes of
 * (#2382): an object with a `drop` block that is the element, or lies in
 * it, was about to be released by something the round ran, and the round
 * would go on reading it. */
void iron_lent_guarded_panic(void) {
    bool round = iron_lent_guard_hit_round();
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule(round ? "an element that a for loop is reading was released"
                                         : "a part of a value that is in use was released",
                                   NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs(round ? "{\"panic\":\"element_in_use\"}\n" : "{\"panic\":\"part_in_use\"}\n", stderr);
    } else if (round) {
        fputs("iron: an element that a for loop is reading was released\n", stderr);
        fputs("  the loop variable is the element as it sits in the list, and the round\n"
              "  that reads it is still running; the element, or a part of it, has a drop\n"
              "  block and cannot be replaced, dropped or moved out until the round is\n"
              "  done (change it after the loop, or loop over indices and read the\n"
              "  element where it is; a forEach, map, filter or reduce over an array of\n"
              "  fixed size or a bounded vector is such a loop)\n", stderr);
    } else {
        fputs("iron: a part of a value that is in use was released\n", stderr);
        fputs("  a call that was given the value, or a for loop that reads it, is still\n"
              "  running; a part of it with a drop block, a lock or a channel cannot be\n"
              "  replaced or dropped until it is done (change it afterwards; a value of\n"
              "  an interface type may be assigned as a whole)\n", stderr);
    }
    iron_borrow_audit_note(NULL, 0, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A method changes, where its owner keeps it, an object declared nocopy
 * that an operation still running was given a copy of the bytes of
 * (#2391): the operation would go on reading the object as it was. */
void iron_lent_changed_panic(void) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("an object that is in use was changed", NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"changed_in_use\"}\n", stderr);
    } else {
        fputs("iron: an object that is in use was changed\n", stderr);
        fputs("  a call that was given the value this object is in is still running and\n"
              "  reads a copy of it as it was; an object declared nocopy, of which there\n"
              "  is one, cannot be changed where it is until the call is done (change it\n"
              "  before the call or afterwards)\n", stderr);
    }
    iron_borrow_audit_note(NULL, 0, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* A method is about to write inside a list, a map, a set or a Box of a
 * value, where its owner keeps it, that an operation still running was
 * given a copy of the bytes of (#2384): the operation would read the
 * plain fields as they were and the list as the method left it. */
void iron_lent_list_changed_panic(void) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("a value that is in use was changed", NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"changed_in_use\"}\n", stderr);
    } else {
        fputs("iron: a value that is in use was changed\n", stderr);
        fputs("  a call that was given this value is still running and reads its plain\n"
              "  fields as they were; a list, a map, a set or a Box it owns is not\n"
              "  copied, so nothing can be written inside one where the value is kept\n"
              "  until the call is done (change it before the call or afterwards)\n", stderr);
        if (iron_lent_written_by) fprintf(stderr, "  (%s)\n", iron_lent_written_by);
    }
    iron_borrow_audit_note(NULL, 0, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* remove(i) or pop() on a bounded vector, or on a list one of whose
 * elements is lent by value (#2310), hands out an element that an
 * operation in progress reads where it was (#2045): as for take(), the
 * new owner may release it before the operation is done, and the release
 * would not be at the address the reader holds. */
void iron_element_held_panic(const char *op) {
    char what[96];
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    snprintf(what, sizeof(what), "%s() of an element that is in use", op ? op : "remove");
    if (iron_in_destructor) {
        iron_destructor_panic_rule(what, NULL, 0, "B3");
    }
    if (s_iron_panic_format == 1) {
        fprintf(stderr, "{\"panic\":\"element_in_use\",\"op\":\"%s\"}\n", op ? op : "remove");
    } else {
        fprintf(stderr, "iron: %s\n", what);
        fputs("  a call that was given the element or a part of it, or a match arm that\n"
              "  reads it, is still running; the element cannot leave its list or bounded\n"
              "  vector until it is done (assign the element instead, or remove it\n"
              "  afterwards)\n", stderr);
    }
    iron_borrow_audit_note(NULL, 0, "B3");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* restore() with a save point that is no longer valid: the arena was reset,
 * or restored to an earlier save point, after it was taken. */
void iron_panic_arena_stale_save(const char *arena_name) {
    fflush(stdout);
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("arena restored to a stale save point", NULL, 0, "B1");
    }
    const char *an = arena_name ? arena_name : "<unnamed>";
    if (s_iron_panic_format == 1) {
        fputs("{\"panic\":\"arena_stale_save\",\"arena\":", stderr);
        write_json_string(an);
        fputs("}\n", stderr);
    } else {
        fputs("iron: arena restored to a stale save point\n", stderr);
        fprintf(stderr, "  arena: %s (reset, or restored to an earlier save point, after the save,"
                        " or the save point is another arena's)\n", an);
    }
    iron_borrow_audit_note(NULL, 0, "B1");
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* Phase 28 ARENA-10 (Plan 28-02): arena out-of-memory panic helper.
 *
 * Fired by iron_arena_rt_alloc / iron_arena_rt_new when an allocation would exceed
 * the arena's fixed capacity. The bump-pointer contract never returns null —
 * this is the deterministic abort path. Message carries the arena name, the
 * requested size, and the arena capacity (ARENA-10). Mirrors
 * iron_panic_stale_pointer's channels + divert. noreturn (abort). */
void iron_panic_arena_oom(const char *arena_name,
                          uint64_t requested_size,
                          uint64_t capacity) {
    fflush(stdout);  /* the program's earlier output comes first */
    /* Phase 24 DROP-04/05: init-time cleanup + drop-time abort divert */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic("arena out of memory", NULL, 0);
        /* noreturn — abort() inside */
    }
    const char *an = arena_name ? arena_name : "<unnamed>";

    if (s_iron_panic_format == 1) {
        /* JSON line — distinct "panic":"arena_oom" tag. */
        fputs("{\"panic\":\"arena_oom\",\"arena\":", stderr);
        write_json_string(an);
        fprintf(stderr, ",\"requested\":%llu,\"capacity\":%llu",
                (unsigned long long)requested_size,
                (unsigned long long)capacity);
        fputc('}', stderr);
        fputc('\n', stderr);
    } else {
        /* Text format. ARENA-10 contract (v4-fail/3.7-arena/arena_oom):
         * the headline carries the arena's surface binding name inline —
         * `iron: arena "<name>" out of memory`. The JSON channel above
         * already carries the same name in its "arena" field. */
        fprintf(stderr, "iron: arena \"%s\" out of memory\n", an);
        fprintf(stderr, "  requested: %llu bytes (capacity: %llu bytes)\n",
                (unsigned long long)requested_size,
                (unsigned long long)capacity);
    }
    /* Buffered stdout dies with abort(); flush it so a panicking program
     * keeps every line it printed before the panic. */
    fflush(stdout);
    fflush(stderr);
    abort();
}

/* Phase 31 DBG-04 (Plan 31-01): double-free panic — reports BOTH free-sites.
 *
 * Fired by iron_heap_free_dbg when the gen-mismatch branch detects a second
 * free of an already-freed allocation. The header still holds the FIRST
 * free-site (recorded on the first free before the gen bump); the SECOND
 * free-site is the caller's current __FILE__:__LINE__. Both — plus the
 * alloc-site (debug header) — are reported so the diagnostic is actionable.
 *
 * Mirrors iron_panic_stale_pointer's dual text/JSON channels, in-destructor
 * divert, init-cleanup pump, and panic-during-panic discipline (no malloc,
 * fputs/fprintf with stack buffers only; __FILE__ strings are static-storage
 * literals). The text channel emits two distinct "<file>:<line>" site
 * substrings so a double-free test can grep both. noreturn (abort). */
void iron_panic_double_free(const char *first_free_file,
                            int first_free_line,
                            const char *second_free_file,
                            int second_free_line,
                            const struct IronAllocHdr *hdr) {
    fflush(stdout);  /* the program's earlier output comes first */
    /* Phase 24 DROP-04/05: init-time cleanup + drop-time abort divert */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("double free", second_free_file, second_free_line, "B2");
        /* noreturn — abort() inside */
    }
    const char *ff = first_free_file  ? first_free_file  : "<unknown>";
    const char *sf = second_free_file ? second_free_file : "<unknown>";

    if (s_iron_panic_format == 1) {
        /* JSON line — distinct "panic":"double_free" tag with both sites. */
        fputs("{\"panic\":\"double_free\",\"first_free\":", stderr);
        write_json_site(ff, first_free_line);
        fputs(",\"second_free\":", stderr);
        write_json_site(sf, second_free_line);
#ifdef IRON_DEBUG_ALLOCATOR
        if (hdr) {
            const char *af = hdr->alloc_site_file ? hdr->alloc_site_file
                                                  : "<unknown>";
            fputs(",\"alloc_site\":", stderr);
            write_json_site(af, hdr->alloc_site_line);
        } else {
            fputs(",\"alloc_site\":null", stderr);
        }
#else
        (void)hdr;
        fputs(",\"alloc_site\":null", stderr);
#endif
        fputc('}', stderr);
        fputc('\n', stderr);
    } else {
        /* Text format — two distinct site lines (grep-able by tests). */
        fputs("iron: double free detected\n", stderr);
        fprintf(stderr, "  first free site: %s:%d\n", ff, first_free_line);
        fprintf(stderr, "  second free site: %s:%d\n", sf, second_free_line);
#ifdef IRON_DEBUG_ALLOCATOR
        if (hdr) {
            const char *af = hdr->alloc_site_file ? hdr->alloc_site_file
                                                  : "<unknown>";
            fprintf(stderr, "  allocation site: %s:%u\n",
                    af, (unsigned)hdr->alloc_site_line);
        }
#else
        (void)hdr;
#endif
    }
    iron_borrow_audit_note(sf, second_free_line, "B2");
    /* Buffered stdout dies with abort(); flush it so a panicking program
     * keeps every line it printed before the panic. */
    fflush(stdout);
    fflush(stderr);
    abort();
}

void iron_panic_stale_pointer(const char *deref_file,
                              int deref_line,
                              const struct IronAllocHdr *hdr) {
    fflush(stdout);  /* the program's earlier output comes first */
    /* Phase 24 DROP-04/05 (Plan 24-03): init-time cleanup + drop-time abort divert */
    if (iron_init_cleanup_top) iron_init_cleanup_run_and_clear();
    if (iron_in_destructor) {
        iron_destructor_panic_rule("stale pointer dereference", deref_file, deref_line, "B1/B2");
        /* noreturn — abort() inside */
    }
    const char *df = deref_file ? deref_file : "<unknown>";

    if (s_iron_panic_format == 1) {
        /* JSON line — alloc_site/allocation are null in release builds. */
        fputs("{\"kind\":\"stale_pointer\",\"deref_site\":", stderr);
        write_json_site(df, deref_line);
#ifdef IRON_DEBUG_ALLOCATOR
        if (hdr) {
            const char *af = hdr->alloc_site_file ? hdr->alloc_site_file
                                                  : "<unknown>";
            fputs(",\"alloc_site\":", stderr);
            write_json_site(af, hdr->alloc_site_line);
            fprintf(stderr, ",\"allocation\":{\"id\":%u,\"size\":%llu}",
                    (unsigned)hdr->alloc_id,
                    (unsigned long long)(hdr->size & ~IRON_ALLOC_PADDED));
        } else {
            fputs(",\"alloc_site\":null,\"allocation\":null", stderr);
        }
#else
        (void)hdr;
        fputs(",\"alloc_site\":null,\"allocation\":null", stderr);
#endif
        fputc('}', stderr);
        fputc('\n', stderr);
    } else {
        /* Text format — multi-line block, matches iron_oom_abort prefix style. */
        fputs("iron: stale pointer dereference\n", stderr);
        fprintf(stderr, "  deref site: %s:%d\n", df, deref_line);
#ifdef IRON_DEBUG_ALLOCATOR
        if (hdr) {
            const char *af = hdr->alloc_site_file ? hdr->alloc_site_file
                                                  : "<unknown>";
            fprintf(stderr, "  allocation site: %s:%u\n",
                    af, (unsigned)hdr->alloc_site_line);
            fprintf(stderr, "  allocation: id=%u size=%llu\n",
                    (unsigned)hdr->alloc_id,
                    (unsigned long long)(hdr->size & ~IRON_ALLOC_PADDED));
        }
#else
        (void)hdr;
#endif
    }
    iron_borrow_audit_note(df, deref_line, "B1/B2");
    /* Buffered stdout dies with abort(); flush it so a panicking program
     * keeps every line it printed before the panic. */
    fflush(stdout);
    fflush(stderr);
    abort();
}

static void iron_destructor_panic_rule(const char *cause, const char *file, int line,
                                       const char *rule) {
    s_dtor_file = file;
    s_dtor_line = line;
    s_dtor_rule = rule;
    iron_destructor_panic(cause, file, line);
}

static void iron_destructor_panic(const char *cause, const char *file, int line) {
    s_dtor_cause = cause;
    iron_panic_destructor_aborted(iron_current_dropping_type, file ? file : "<unknown>", line);
}
