/* iron_testing.c: the generated input of `test` blocks, and the regions of
 * `iron test --allocations`. See iron_testing.h for how the test runner
 * names a case, and testing.iron for the values. */

#include "iron_testing.h"

#include "runtime/iron_spin.h"
#include "util/os.h"   /* clock_gettime on Windows */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

static struct {
    int       test;       /* the test the state belongs to, -1: none yet */
    uint64_t  rng;        /* state of the generator of a new case */
    bool      simplest;   /* seed 0: every choice is 0 */
    uint64_t *tape;       /* the choices to give again; NULL for a new case */
    size_t    tape_len;
    size_t    count;      /* choices made so far */
    FILE     *record;
    FILE     *notes;
    int       depth;      /* lists being made, for the notes */
} g = { .test = -1 };

/* The address of a thread-local names the thread that draws. */
#ifdef IRON_TASKS_VIRTUAL
static IronTaskSlot s_thread_slot;
#define s_thread (*(char *)iron_task_slot(&s_thread_slot, sizeof(char)))
#else
static _Thread_local char s_thread;
#endif
static const char *s_owner;

static uint64_t next_random(void) {   /* splitmix64 */
    uint64_t z = (g.rng += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}

static void read_tape(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) iron_panic_test_input("the file of the case to run cannot be read");
    size_t cap = 256;
    g.tape = malloc(cap * sizeof(*g.tape));
    unsigned char b[8];
    while (g.tape && fread(b, 1, 8, f) == 8) {
        if (g.tape_len == cap) {
            uint64_t *bigger = realloc(g.tape, (cap *= 2) * sizeof(*g.tape));
            if (!bigger) free(g.tape);
            g.tape = bigger;
            if (!bigger) break;
        }
        uint64_t v = 0;
        for (int i = 7; i >= 0; i--) v = v << 8 | b[i];
        g.tape[g.tape_len++] = v;
    }
    fclose(f);
    if (!g.tape) iron_panic_test_input("no memory for the case to run");
}

static FILE *open_output(const char *variable) {
    const char *path = getenv(variable);
    if (!path || !*path) return NULL;
    FILE *f = fopen(path, "wb");
    if (!f) iron_panic_test_input("a file for the test runner cannot be written");
    /* A test that fails ends the process where it stands. */
    setvbuf(f, NULL, _IONBF, 0);
    return f;
}

/* Reads which case to run, at the first draw of a test. */
static void begin(void) {
    if (iron_test_current < 0)
        iron_panic_test_input("a Gen gives values only inside a `test` block run by `iron test`");
    if (g.test == iron_test_current) {
        if (s_owner != &s_thread)
            iron_panic_test_input("a Gen was used by a task: draw the values in the test itself, "
                                  "before it starts tasks, so that a case can be run again");
        return;
    }
    if (g.record) fclose(g.record);
    if (g.notes) fclose(g.notes);
    free(g.tape);
    memset(&g, 0, sizeof(g));
    g.test = iron_test_current;
    s_owner = &s_thread;
    const char *input = getenv("IRON_TEST_INPUT");
    if (input && strncmp(input, "tape:", 5) == 0) {
        read_tape(input + 5);
    } else {
        uint64_t seed = input && strncmp(input, "seed:", 5) == 0 ? strtoull(input + 5, NULL, 16) : 0;
        g.simplest = seed == 0;
        g.rng = seed;
        g.rng = next_random();   /* neighbouring seeds start far apart */
    }
#ifdef __linux__
    if (getenv("IRON_TEST_NO_DUMP")) prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
#endif
    g.record = open_output("IRON_TEST_RECORD");
    g.notes = open_output("IRON_TEST_NOTES");
}

/* The next choice of the tape, or `fresh` for a new case, made to fit
 * 0..last, and recorded. */
static uint64_t choice(uint64_t last, uint64_t fresh) {
    if (g.count >= IRON_TESTING_MAX_CHOICES)
        iron_panic_test_input("one case of the test drew more than 1048576 values");
    uint64_t c = g.tape ? (g.count < g.tape_len ? g.tape[g.count] : 0) : g.simplest ? 0 : fresh;
    if (c > last) c = last;
    g.count++;
    if (g.record) {
        unsigned char b[8];
        for (int i = 0; i < 8; i++) b[i] = (unsigned char)(c >> (8 * i));
        fwrite(b, 1, 8, g.record);
    }
    return c;
}

static uint64_t uniform(uint64_t last) {
    if (last == UINT64_MAX) return next_random();
    uint64_t n = last + 1, r, limit = UINT64_MAX - UINT64_MAX % n;
    do r = next_random(); while (r >= limit);
    return r % n;
}

/* A number of 0..last with a random count of bits: small ones as likely
 * as large ones. */
static uint64_t any_size(uint64_t last) {
    int bits = 0;
    while (bits < 64 && last >> bits) bits++;
    int keep = (int)uniform((uint64_t)bits);
    uint64_t r = keep == 0 ? 0 : next_random() >> (64 - keep);
    return r > last ? last : r;
}

/* The choice of a new case: half of them uniform, the others near the two
 * ends and of every size, where programs fail most often. */
static uint64_t draw_upto(uint64_t last) {
    uint64_t fresh = 0;
    if (!g.tape && !g.simplest && last > 0) {
        switch (next_random() >> 61) {
        case 0:  fresh = uniform(last < 8 ? last : 8); break;
        case 1:  fresh = last - uniform(last < 2 ? last : 2); break;
        case 2:
        case 3:  fresh = any_size(last); break;
        default: fresh = uniform(last); break;
        }
    }
    return choice(last, fresh);
}

/* ── Notes: the values drawn, for the report of a failure ─────────────── */

static void note_indent(void) {
    for (int i = 0; i < g.depth; i++) fputs("  ", g.notes);
}

static void note_text(const char *s, size_t n, bool bytes) {
    size_t shown = n > 200 ? 200 : n;
    /* Not in the middle of a character. */
    while (!bytes && shown < n && ((unsigned char)s[shown] & 0xC0) == 0x80) shown--;
    fputc('"', g.notes);
    for (size_t i = 0; i < shown; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') fprintf(g.notes, "\\%c", c);
        else if (c == '\n') fputs("\\n", g.notes);
        else if (c == '\t') fputs("\\t", g.notes);
        else if (c < 0x20 || c == 0x7F || (bytes && c >= 0x80)) fprintf(g.notes, "\\x%02x", c);
        else fputc(c, g.notes);
    }
    fputc('"', g.notes);
    if (shown < n) fprintf(g.notes, "... (%zu bytes)", n);
}

/* ── Values ───────────────────────────────────────────────────────────── */

bool Iron_testingnative_flag(void) {
    begin();
    bool v = choice(1, next_random() >> 63) == 1;
    if (g.notes) {
        note_indent();
        fprintf(g.notes, "bool: %s\n", v ? "true" : "false");
    }
    return v;
}

/* min to max. A range with 0 in it takes the sign first, then the size, so
 * that a smaller size is always a simpler number. */
static int64_t draw_int(int64_t min, int64_t max) {
    if (min > 0) return (int64_t)((uint64_t)min + draw_upto((uint64_t)max - (uint64_t)min));
    if (max < 0) return (int64_t)((uint64_t)max - draw_upto((uint64_t)max - (uint64_t)min));
    if (min == 0) return (int64_t)draw_upto((uint64_t)max);
    uint64_t below = (uint64_t)0 - (uint64_t)min;   /* how many numbers are negative */
    if (max == 0) return (int64_t)((uint64_t)0 - draw_upto(below));
    if (choice(1, next_random() >> 63) == 0) return (int64_t)draw_upto((uint64_t)max);
    return (int64_t)((uint64_t)0 - draw_upto(below - 1) - 1);
}

int64_t Iron_testingnative_int_in(int64_t min, int64_t max) {
    begin();
    if (max < min) iron_panic_test_input("Gen.int with a max below its min");
    int64_t v = draw_int(min, max);
    if (g.notes) {
        note_indent();
        fprintf(g.notes, "int(%lld, %lld): %lld\n", (long long)min, (long long)max, (long long)v);
    }
    return v;
}

double Iron_testingnative_float_in(double min, double max) {
    begin();
    if (!isfinite(min) || !isfinite(max)) iron_panic_test_input("Gen.float with an end that is not finite");
    if (max < min) iron_panic_test_input("Gen.float with a max below its min");
    double v, low = ceil(min), high = floor(max);
    const double whole = 9007199254740992.0;   /* 2^53: every whole number up to it is a Float */
    if (low < -whole) low = -whole;
    if (high > whole) high = whole;
    if (low <= high && choice(3, next_random() >> 62) == 0) {
        v = (double)draw_int((int64_t)low, (int64_t)high);
    } else {
        double t = (double)draw_upto(UINT64_C(1) << 53) / whole;
        v = min * (1.0 - t) + max * t;
        if (v < min) v = min;
        if (v > max) v = max;
    }
    if (g.notes) {
        note_indent();
        fprintf(g.notes, "float(%.17g, %.17g): %.17g\n", min, max, v);
    }
    return v;
}

static void check_lengths(int64_t min_len, int64_t max_len, const char *negative, const char *order) {
    if (min_len < 0) iron_panic_test_input(negative);
    if (max_len < min_len) iron_panic_test_input(order);
}

/* The length a new case aims at: mostly short, sometimes the shortest or
 * the longest allowed. */
static int64_t length_goal(int64_t min_len, int64_t max_len) {
    uint64_t span = (uint64_t)(max_len - min_len);
    if (g.tape || g.simplest || span == 0) return min_len;
    uint64_t kind = next_random() >> 60, extra;
    if (kind == 0) extra = 0;
    else if (kind == 1) extra = span < 1000 ? span : any_size(span);
    else if (span <= 32 || kind == 2) extra = uniform(span < 1000 ? span : 1000);
    else extra = any_size(span < 1000 ? span : 1000);
    return min_len + (int64_t)extra;
}

/* Whether one more item follows: no choice where the limits decide. */
static bool one_more(int64_t count, int64_t goal, int64_t min_len, int64_t max_len) {
    if (count < min_len) return true;
    if (count >= max_len) return false;
    return choice(1, count < goal ? 1 : 0) == 1;
}

/* The characters of Gen.string, the simplest first. */
static const char *const k_other_chars[] = {
    "\t", "\n", "\xC3\xA9" /* e acute */, "\xC3\x9F" /* sharp s */, "\xC3\xB8" /* o with stroke */,
    "\xD0\x96" /* Cyrillic Zhe */, "\xD7\x90" /* Hebrew Alef, right to left */,
    "\xE4\xB8\xAD" /* a CJK character */, "\xE2\x82\xAC" /* euro sign */, "\xC2\xA0" /* no-break space */,
    "\xCC\x81" /* combining acute */, "\xE2\x80\x8D" /* zero-width joiner */,
    "\xEF\xBB\xBF" /* byte order mark */, "\xF0\x9F\x98\x80" /* an emoji */,
    "\xF4\x8F\xBF\xBF" /* U+10FFFF, the last code point */,
};
static const char k_ascii_chars[] =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
    " .,-_/:;!?'\"()[]{}<>=+*&%$#@|\\~^`";

static Iron_String draw_text(int64_t min_len, int64_t max_len, bool bytes) {
    const uint64_t ascii = sizeof(k_ascii_chars) - 1;
    const uint64_t others = sizeof(k_other_chars) / sizeof(k_other_chars[0]);
    int64_t goal = length_goal(min_len, max_len);
    size_t len = 0, cap = 64;
    char *buf = malloc(cap);
    for (int64_t n = 0; buf && one_more(n, goal, min_len, max_len); n++) {
        if (len + 4 > cap) {
            char *bigger = realloc(buf, cap *= 2);
            if (!bigger) free(buf);
            buf = bigger;
            if (!buf) break;
        }
        if (bytes) {
            buf[len++] = (char)draw_upto(255);
            continue;
        }
        uint64_t c = choice(ascii + others - 1, uniform(ascii + others - 1));
        if (c < ascii) {
            buf[len++] = k_ascii_chars[c];
        } else {
            size_t w = strlen(k_other_chars[c - ascii]);
            memcpy(buf + len, k_other_chars[c - ascii], w);
            len += w;
        }
    }
    if (!buf) iron_panic_test_input("no memory for a generated string");
    if (g.notes) {
        note_indent();
        fprintf(g.notes, "%s(%lld, %lld): ", bytes ? "bytes" : "string", (long long)min_len, (long long)max_len);
        note_text(buf, len, bytes);
        fputc('\n', g.notes);
    }
    Iron_String out = iron_string_from_cstr(buf, len);
    free(buf);
    return out;
}

Iron_String Iron_testingnative_text(int64_t min_len, int64_t max_len) {
    begin();
    check_lengths(min_len, max_len, "Gen.string with a negative length",
                  "Gen.string with a max_len below its min_len");
    return draw_text(min_len, max_len, false);
}

Iron_String Iron_testingnative_bytes(int64_t min_len, int64_t max_len) {
    begin();
    check_lengths(min_len, max_len, "Gen.bytes with a negative length",
                  "Gen.bytes with a max_len below its min_len");
    return draw_text(min_len, max_len, true);
}

int64_t Iron_testingnative_list_begin(int64_t min_len, int64_t max_len) {
    begin();
    check_lengths(min_len, max_len, "Gen.list with a negative length",
                  "Gen.list with a max_len below its min_len");
    if (g.notes) {
        note_indent();
        fprintf(g.notes, "list(%lld, %lld):\n", (long long)min_len, (long long)max_len);
        g.depth++;
    }
    return length_goal(min_len, max_len);
}

bool Iron_testingnative_list_more(int64_t count, int64_t goal, int64_t min_len, int64_t max_len) {
    begin();
    return one_more(count, goal, min_len, max_len);
}

void Iron_testingnative_list_end(void) {
    if (g.depth > 0) g.depth--;
}

int64_t Iron_testingnative_pick_begin(int64_t count) {
    begin();
    if (count < 1) iron_panic_test_input("Gen.pick from an empty list");
    int64_t i = (int64_t)choice((uint64_t)count - 1, uniform((uint64_t)count - 1));
    if (g.notes) {
        note_indent();
        fprintf(g.notes, "pick: item %lld of %lld\n", (long long)i, (long long)count);
    }
    return i;
}

/* ── Regions of `iron test --allocations` ────────────────────────────── */

#ifdef IRON_COUNT_ALLOCATIONS

void Iron_testingnative_region_begin(Iron_String name) { iron_alloc_region_begin(iron_string_cstr(&name)); }
void Iron_testingnative_region_end(Iron_String name) { iron_alloc_region_end(iron_string_cstr(&name)); }

#else

/* The build without counters is run a second time for the time of each
 * region, and does nothing here in an ordinary run. The clock is read last
 * at the start of a pass and first at its end. */
enum { MAX_REGIONS = 32, MAX_OPEN = 16 };
static struct { char name[96]; uint64_t passes, counted, total, least; } s_timed[MAX_REGIONS];
static int         s_ntimed;
static iron_spin_t s_times_lock = IRON_SPIN_INIT;
#ifdef IRON_TASKS_VIRTUAL
typedef struct { struct { int region; uint64_t start; } open[MAX_OPEN]; int nopen; } OpenTimes;
static IronTaskSlot s_open_slot;
#define t_open  (((OpenTimes *)iron_task_slot(&s_open_slot, sizeof(OpenTimes)))->open)
#define t_nopen (((OpenTimes *)iron_task_slot(&s_open_slot, sizeof(OpenTimes)))->nopen)
#else
static _Thread_local struct { int region; uint64_t start; } t_open[MAX_OPEN];
static _Thread_local int t_nopen;
#endif

static uint64_t clock_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static uint64_t warmup(void) {
    const char *n = getenv("IRON_TEST_WARMUP");
    return n && *n ? strtoull(n, NULL, 10) : 1;
}

static void write_times(void) {
    FILE *f = fopen(getenv("IRON_TEST_TIMES"), "w");
    if (!f) return;
    for (int r = 0; r < s_ntimed; r++) {
        if (s_timed[r].counted == 0) continue;
        fprintf(f, "time of region \"%s\", from a run without the counters: %.3f us a pass, the fastest %.3f us\n",
                s_timed[r].name, (double)s_timed[r].total / (double)s_timed[r].counted / 1e3,
                (double)s_timed[r].least / 1e3);
    }
    fclose(f);
}

static bool timing(void) {
    static _Atomic int s_on;       /* 0: not asked yet, 1: no, 2: yes */
    int on = atomic_load_explicit(&s_on, memory_order_acquire);
    if (on == 0) {
        iron_spin_lock(&s_times_lock);
        on = atomic_load(&s_on);
        if (on == 0) {
            const char *path = getenv("IRON_TEST_TIMES");
            on = path && *path ? 2 : 1;
            if (on == 2) atexit(write_times);
            atomic_store_explicit(&s_on, on, memory_order_release);
        }
        iron_spin_unlock(&s_times_lock);
    }
    return on == 2;
}

void Iron_testingnative_region_begin(Iron_String name) {
    if (!timing()) return;
    char key[sizeof(s_timed[0].name)];
    snprintf(key, sizeof(key), "%s", iron_string_cstr(&name));
    int r = 0;
    iron_spin_lock(&s_times_lock);
    while (r < s_ntimed && strcmp(s_timed[r].name, key) != 0) r++;
    if (r == s_ntimed && r < MAX_REGIONS) memcpy(s_timed[s_ntimed++].name, key, sizeof(key));
    iron_spin_unlock(&s_times_lock);
    if (r == MAX_REGIONS || t_nopen == MAX_OPEN) return;   /* the run with the counters has said so */
    t_open[t_nopen].region = r;
    t_open[t_nopen++].start = clock_ns();
}

void Iron_testingnative_region_end(Iron_String name) {
    (void)name;
    if (!timing()) return;
    uint64_t now = clock_ns();
    if (t_nopen == 0) return;
    int r = t_open[--t_nopen].region;
    uint64_t took = now - t_open[t_nopen].start;
    iron_spin_lock(&s_times_lock);
    if (++s_timed[r].passes > warmup()) {
        if (s_timed[r].counted++ == 0 || took < s_timed[r].least) s_timed[r].least = took;
        s_timed[r].total += took;
    }
    iron_spin_unlock(&s_times_lock);
}

#endif
