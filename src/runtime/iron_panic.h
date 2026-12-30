/* iron_panic.h — Phase 19 stale-pointer panic API (runtime-side).
 *
 * The user-facing declaration of iron_panic_stale_pointer lives in
 * src/diagnostics/diagnostics.h next to iron_oom_abort (single coherent
 * "how we die" surface). This header additionally exposes
 * iron_panic_init_from_env, called from iron_runtime_init in
 * src/runtime/iron_string.c to cache the IRON_PANIC_FORMAT environment
 * variable BEFORE any allocation can panic (Pitfall 6: getenv-once-at-
 * init).
 *
 * Definition: src/runtime/iron_panic.c
 * Layout / ABI lock: docs/dev/POINTER-LAYOUT.md (Plan 19-03 closeout).
 */
#ifndef IRON_PANIC_H
#define IRON_PANIC_H

#include "diagnostics/diagnostics.h"  /* iron_panic_stale_pointer + iron_panic_stale_stack_pointer */

/* Read IRON_PANIC_FORMAT env once and cache the result.
 * Idempotent across repeated iron_runtime_init calls (test-harness pattern).
 * Must be called BEFORE any allocation that could panic. */
void iron_panic_init_from_env(void);

/* Phase 20 PTR-10 (OQ-B Option C): stack-pointer panic helper.
 * Re-declared here (canonical declaration in diagnostics.h) so callers
 * inside src/runtime/ — notably the static-inline iron_check_stack_pointer_gen
 * in iron_runtime.h — can resolve the symbol with __attribute__((noreturn))
 * intact even when iron_runtime.h is included in TU's that don't pull
 * diagnostics.h into scope first. Definition in src/runtime/iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_stale_stack_pointer(const char *deref_file,
                                    int deref_line,
                                    uint64_t captured_frame_gen);

/* Phase 23 VEC-03: bounded vector out-of-bounds panic.
 * Called inline from generated C at every push and index site.
 *   deref_file / deref_line : __FILE__ / __LINE__ at the access site
 *   index                   : requesting index (or current len at push site)
 *   bound                   : limit (N at push site; bv.len at index site)
 * Reuses s_iron_panic_format channel cache (no malloc, fputs/fprintf only).
 * Definition in src/runtime/iron_panic.c.
 * Forward-declared in src/runtime/iron_runtime.h for generated user binaries. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_bvec_oob(const char *deref_file,
                         int deref_line,
                         int64_t index,
                         int64_t bound);

/* Integer division/modulo by zero (DIV-01).
 * Reuses s_iron_panic_format channel cache (no malloc, fputs/fprintf only).
 * Definition in src/runtime/iron_panic.c.
 * Forward-declared in src/runtime/iron_runtime.h for generated user binaries. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_div_by_zero(const char *site_file, int site_line);
void iron_panic_negative_shift(const char *site_file, int site_line, int64_t count);
void iron_panic_int_overflow(const char *site_file, int site_line, char op, const char *type,
                             uint64_t left, uint64_t right);
const char *iron_int_overflow_text(char *buf, size_t size, char op, const char *type,
                                   uint64_t left, uint64_t right);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_fill_count(const char *site_file, int site_line, int64_t count);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_view_of_columns(const char *site_file, int site_line);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_repeat_count(const char *site_file, int site_line, int64_t count);
/* f.to_fixed(decimals) with a negative number of decimals (#1820). */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_to_fixed_decimals(const char *site_file, int site_line, int64_t decimals);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_byte_value(const char *site_file, int site_line, int64_t value);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_random_int_range(const char *site_file, int site_line, int64_t min, int64_t max);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_random_float_range(const char *site_file, int site_line, double min, double max);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_exit_code(const char *site_file, int site_line, int64_t code);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_extern_string_zero(const char *site_file, int site_line,
                                   int64_t offset, int64_t length);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_trap_signal(const char *signal_name, long error_code, const char *error_text);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_channel_capacity(const char *site_file, int site_line, int64_t capacity);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_channel_closed(const char *site_file, int site_line, bool send);
/* Definition in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_lock_order(const char *kind, int64_t rank, const char *site_file, int site_line,
                           const char *held_kind, int64_t held_rank, const char *held_file,
                           int held_line);

/* Interface `var` parameter boundary: a concrete `var` binding was passed
 * to a `var <Interface>` parameter (the call site wrapped it into a
 * temporary tagged union and writes the payload back after the call), but
 * the callee rebound the parameter to a different implementor, so the
 * payload no longer has the source binding's type.
 * Definition in src/runtime/iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_iface_rebound(const char *site_file, int site_line,
                              const char *iface_name, const char *expected_impl);

/* Generic index out of bounds (LIST-01): List get/set/pop + direct indexing.
 * Runtime call sites pass the operation name as site_file with line 0.
 * Definition in src/runtime/iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_index_oob(const char *site_file, int site_line,
                          int64_t index, int64_t bound);

/* 2026-07 UNCHK-IDX: index out of bounds through a site the author declared
 * unchecked (`xs.get_unchecked(i)` / `xs.set_unchecked(i, v)`). Only reachable
 * under --debug-build (-DIRON_DEBUG_ALLOCATOR), where unchecked sites keep
 * their guard; in normal builds the site is a raw access and OOB is UB.
 * Distinct headline so a debug-build catch is immediately attributable to the
 * unchecked opt-out rather than a compiler-emitted guard.
 * Definition in src/runtime/iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_index_oob_unchecked(const char *site_file, int site_line,
                                    int64_t index, int64_t bound);

/* Phase 24 DROP-04 (Plan 24-03): panicking destructor abort.
 * Called when any iron_panic_* fires while iron_in_destructor == true.
 * Mirrors iron_panic_bvec_oob: no malloc, fputs/fprintf only, reuses
 * s_iron_panic_format channel cache.
 * JSON channel: {"panic":"destructor_aborted","type":"<T>","drop_site":{"file":"<f>","line":<l>}}
 * Text channel: iron: destructor panicked\n  type: <T>\n  drop site: <f>:<l>\n
 * Finishes with abort() (noreturn).
 * Definition in src/runtime/iron_panic.c.
 * Forward-declared in src/runtime/iron_runtime.h for generated user binaries. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_destructor_aborted(const char *type_name,
                                    const char *drop_site_file,
                                    int drop_site_line);

/* Phase 28 GA1 / ARENA-10 (Plan 28-02): arena panic helpers.
 * Re-declared here (canonical declarations in diagnostics.h) so callers inside
 * src/runtime/ — notably iron_arena_rt.c's capacity-exhaustion path and the
 * static-inline iron_check_arena_pointer_gen in iron_runtime.h — resolve the
 * symbols with __attribute__((noreturn)) intact. Definitions in
 * src/runtime/iron_panic.c. */
struct IronArenaAllocHdr;  /* forward declaration; full def in runtime/iron_arena_rt.h */

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_arena_stale(const char *deref_file,
                            int deref_line,
                            const struct IronArenaAllocHdr *hdr);

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_arena_oom(const char *arena_name,
                          uint64_t requested_size,
                          uint64_t capacity);

/* restore() to a save point that a reset or a restore to an earlier save
 * point invalidated. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_arena_stale_save(const char *arena_name);

/* Phase 24 DROP-05 (Plan 24-03): partial-init cleanup machinery.
 * An init body registers each field of self it stores, once, via
 * iron_init_cleanup_register, so that a panic mid-init drops the fields it
 * has stored in reverse order. The entry is in the frame of the init, zero
 * until it is registered, and the init sets iron_init_cleanup_top back to
 * what it was on entry before it returns.
 * TLS definitions live in iron_panic.c; extern declarations also in
 * iron_runtime.h for generated user binaries. */
#ifndef IRON_INIT_CLEANUP_ENTRY_DEFINED
#define IRON_INIT_CLEANUP_ENTRY_DEFINED
typedef struct IronInitCleanupEntry {
    void (*drop_fn)(void *);
    void *field_ptr;
    struct IronInitCleanupEntry *prev;
} IronInitCleanupEntry;
#endif /* IRON_INIT_CLEANUP_ENTRY_DEFINED */

void iron_init_cleanup_register(IronInitCleanupEntry *entry,
                                 void (*drop_fn)(void *),
                                 void *field_ptr);
void iron_init_cleanup_run_and_clear(void);

/* Phase 24 DROP-04/05 (Plan 24-03): TLS state for panic-trap + cleanup.
 * Definitions in iron_panic.c; extern declarations also in iron_runtime.h. */
#ifdef IRON_TASKS_VIRTUAL
#include "runtime/iron_task_locals.h"
#ifndef iron_init_cleanup_top
#define iron_init_cleanup_top      (iron_tl()->init_cleanup_top)
#define iron_in_destructor         (iron_tl()->in_destructor)
#define iron_current_dropping_type (iron_tl()->current_dropping_type)
#endif
#else
extern _Thread_local IronInitCleanupEntry *iron_init_cleanup_top;
extern _Thread_local bool iron_in_destructor;
extern _Thread_local const char *iron_current_dropping_type;
#endif

#endif /* IRON_PANIC_H */
