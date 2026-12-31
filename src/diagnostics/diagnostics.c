#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "stb_ds.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "util/os.h"

/* ── Span helpers ────────────────────────────────────────────────────────── */

Iron_Span iron_span_make(const char *filename,
                          uint32_t line, uint32_t col,
                          uint32_t end_line, uint32_t end_col) {
    Iron_Span s;
    s.filename = filename;
    s.line     = line;
    s.col      = col;
    s.end_line = end_line;
    s.end_col  = end_col;
    return s;
}

Iron_Span iron_span_merge(Iron_Span start, Iron_Span end) {
    Iron_Span s;
    s.filename = start.filename;
    s.line     = start.line;
    s.col      = start.col;
    s.end_line = end.end_line;
    s.end_col  = end.end_col;
    return s;
}

/* ── DiagList ────────────────────────────────────────────────────────────── */

Iron_DiagList iron_diaglist_create(void) {
    Iron_DiagList list;
    list.items         = NULL; /* stb_ds empty array */
    list.count         = 0;
    list.error_count   = 0;
    list.warning_count = 0;
    list.attempts      = 0;
    return list;
}

static const char *diag_strdup(Iron_Arena *arena, const char *s) {
    return s ? iron_arena_strdup(arena, s, strlen(s)) : NULL;
}

void iron_diag_emit(Iron_DiagList *list,
                    Iron_Arena    *arena,
                    Iron_DiagLevel level,
                    int            code,
                    Iron_Span      span,
                    const char    *message,
                    const char    *suggestion) {
    Iron_Span none = {0};
    iron_diag_emit_labeled(list, arena, level, code, span, message,
                           NULL, none, NULL, NULL, suggestion);
}

void iron_diag_emit_labeled(Iron_DiagList *list,
                            Iron_Arena    *arena,
                            Iron_DiagLevel level,
                            int            code,
                            Iron_Span      span,
                            const char    *message,
                            const char    *label,
                            Iron_Span      related_span,
                            const char    *related_label,
                            const char    *note,
                            const char    *suggestion) {
    iron_diag_emit_path(list, arena, level, code, span, message, label, related_span,
                        related_label, note, suggestion, NULL, 0);
}

void iron_diag_emit_path(Iron_DiagList *list,
                         Iron_Arena    *arena,
                         Iron_DiagLevel level,
                         int            code,
                         Iron_Span      span,
                         const char    *message,
                         const char    *label,
                         Iron_Span      related_span,
                         const char    *related_label,
                         const char    *note,
                         const char    *suggestion,
                         const Iron_DiagStep *steps,
                         int            step_count) {
    /* The same error at the same place once is enough: the resolver and the
     * checker both report some errors (an unknown enum variant was printed
     * twice). Only the last 1024 entries are compared, so a runaway error
     * stream stays linear. */
    list->attempts++;
    for (int i = list->count - 1; i >= 0 && i >= list->count - 1024; i--) {
        const Iron_Diagnostic *o = &list->items[i];
        if (o->code == code && o->level == level &&
            o->span.line == span.line && o->span.col == span.col &&
            o->span.end_line == span.end_line && o->span.end_col == span.end_col &&
            ((o->span.filename == span.filename) ||
             (o->span.filename && span.filename && strcmp(o->span.filename, span.filename) == 0)) &&
            o->message && message && strcmp(o->message, message) == 0)
            return;
    }
    Iron_Diagnostic d;
    memset(&d, 0, sizeof(d));
    d.level      = level;
    d.code       = code;
    d.span       = span;
    d.message    = iron_arena_strdup(arena, message, strlen(message));
    d.suggestion = diag_strdup(arena, suggestion);
    d.label         = diag_strdup(arena, label);
    d.related_span  = related_span;
    d.related_label = diag_strdup(arena, related_label);
    d.note          = diag_strdup(arena, note);
    if (steps && step_count > 0) {
        Iron_DiagStep *copy = (Iron_DiagStep *)iron_arena_alloc(
            arena, sizeof(Iron_DiagStep) * (size_t)step_count, _Alignof(Iron_DiagStep));
        if (copy) {
            for (int i = 0; i < step_count; i++) {
                copy[i] = steps[i];
                copy[i].label = diag_strdup(arena, steps[i].label);
            }
            d.steps = copy;
            d.step_count = step_count;
        }
    }

    arrput(list->items, d);
    list->count += 1;

    switch (level) {
    case IRON_DIAG_ERROR:   list->error_count   += 1; break;
    case IRON_DIAG_WARNING: list->warning_count += 1; break;
    case IRON_DIAG_NOTE:    break; /* notes do not affect error/warning counts */
    }
}

/* ── Printing ────────────────────────────────────────────────────────────── */

/* Returns 1 if stderr supports ANSI color (isatty). */
static int use_color(void) {
    return isatty(STDERR_FILENO);
}

/* ── 2026-07 diagnostics remediation: stdlib-prepend line mapping ──────────
 *
 * The CLI passes the CONCATENATED compile buffer (prepended stdlib sources +
 * user source) as source_text, while spans now carry per-file identity: the
 * lexer re-tags filename AND resets its logical line counter at the
 * `-- @file: "<path>" @line: <n>` markers build.c / check.c wrap around each
 * prepended file (plain Phase 93 `-- @file: <name>` markers re-tag the
 * filename only and resync logical numbering to the physical count). To show
 * the right context/caret excerpt, the renderer replays those marker
 * semantics over source_text and maps the span's (filename, logical line)
 * back to the physical buffer line.
 *
 * Sources without markers resolve to physical == logical, i.e. the exact
 * pre-remediation behavior (unit tests, LSP buffers, fmt). */

/* Process wide, set once at startup (or around a unit test). */
static bool     g_marker_test_mode;
static bool     g_marker_packed_source;
static uint32_t g_diag_user_start_line = 1;

void iron_file_markers_set_test_mode(bool on) { g_marker_test_mode = on; }
bool iron_file_markers_test_mode(void) { return g_marker_test_mode; }
void iron_file_markers_set_packed_source(bool on) { g_marker_packed_source = on; }
bool iron_file_markers_packed_source(void) { return g_marker_packed_source; }
void iron_diag_set_user_start_line(uint32_t line) {
    g_diag_user_start_line = line > 0 ? line : 1;
}

size_t iron_comment_intro_len(const char *text, size_t len) {
    if (!text || len < 2) return 0;
    if (text[0] == '-' && text[1] == '-') return 2;
    /* `///` opens a doc comment, which is a token of its own. */
    if (text[0] == '/' && text[1] == '/' && !(len > 2 && text[2] == '/')) return 2;
    return 0;
}

static size_t marker_skip_blanks(const char *s, size_t i, size_t len) {
    while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
    return i;
}

/* `<key> <digits>` at s[*i]: reads the number and moves *i past it. */
static bool marker_number(const char *s, size_t *i, size_t len,
                          const char *key, uint32_t *out) {
    size_t klen = strlen(key);
    size_t j = *i;
    if (j + klen > len || memcmp(s + j, key, klen) != 0) return false;
    j = marker_skip_blanks(s, j + klen, len);
    uint32_t n = 0;
    bool any = false;
    while (j < len && s[j] >= '0' && s[j] <= '9') {
        if (n < 100000000u) n = n * 10u + (uint32_t)(s[j] - '0');
        any = true;
        j++;
    }
    if (!any) return false;
    *i = j;
    *out = n;
    return true;
}

bool iron_file_marker_parse(const char *text, size_t len, Iron_FileMarker *out) {
    static const char k_file[] = "@file:";
    const size_t k_file_len = sizeof(k_file) - 1;
    if (!text || !out) return false;

    size_t i = marker_skip_blanks(text, 0, len);
    if (i + k_file_len > len || memcmp(text + i, k_file, k_file_len) != 0) return false;
    i = marker_skip_blanks(text, i + k_file_len, len);

    size_t name_start, name_len;
    if (i < len && text[i] == '"') {
        i++;
        name_start = i;
        while (i < len && text[i] != '"' && text[i] != '\n' && text[i] != '\r') i++;
        name_len = i - name_start;
        if (i < len && text[i] == '"') i++;
        else return false; /* unterminated quote: not a well-formed marker */
    } else {
        name_start = i;
        while (i < len && text[i] != ' ' && text[i] != '\t' &&
               text[i] != '\n' && text[i] != '\r') i++;
        name_len = i - name_start;
    }
    if (name_len == 0) return false;

    out->name       = text + name_start;
    out->name_len   = name_len;
    out->line_reset = 0;
    out->has_lines  = false;
    out->lines      = 0;
    out->packed     = false;

    uint32_t n = 0;
    i = marker_skip_blanks(text, i, len);
    if (marker_number(text, &i, len, "@line:", &n)) {
        out->line_reset = n; /* 0 is not a line: no reset */
        i = marker_skip_blanks(text, i, len);
    }
    if (marker_number(text, &i, len, "@lines:", &n)) {
        out->has_lines = true;
        out->lines     = n;
        i = marker_skip_blanks(text, i, len);
    }
    static const char k_packed[] = "@packed";
    const size_t k_packed_len = sizeof(k_packed) - 1;
    if (i + k_packed_len <= len && memcmp(text + i, k_packed, k_packed_len) == 0 &&
        (i + k_packed_len == len || text[i + k_packed_len] == ' ' ||
         text[i + k_packed_len] == '\t' || text[i + k_packed_len] == '\r')) {
        out->packed = true;
    }
    return true;
}

Iron_FileMarkerGate iron_file_marker_gate(uint32_t user_start_line) {
    Iron_FileMarkerGate g;
    g.test_mode  = g_marker_test_mode;
    g.packed     = g_marker_packed_source;
    g.user_start = user_start_line > 0 ? user_start_line : 1;
    g.trust_from = g.user_start;
    return g;
}

bool iron_file_marker_admit(Iron_FileMarkerGate *gate, uint32_t phys_line,
                            const Iron_FileMarker *m) {
    if (!gate || !m) return false;
    if (gate->test_mode) return true;
    /* The prelude above the user's source is the compiler's own text. Its
     * marker for the user's file says when that source is a packed one. */
    if (phys_line < gate->user_start) {
        if (m->packed) gate->packed = true;
        return true;
    }
    if (!gate->packed || phys_line < gate->trust_from) return false;
    /* Between the files of a packed source. The file under this marker is
     * `lines` long; without a length it runs to the end of the buffer. */
    if (!m->has_lines || m->lines >= UINT32_MAX - phys_line - 1) {
        gate->trust_from = UINT32_MAX;
    } else {
        gate->trust_from = phys_line + 1 + m->lines;
    }
    return true;
}

/* The honored marker on one physical line of the buffer, if there is one.
 * Only a comment that starts its line counts here (the markers the compiler
 * and the harness write always do). */
static bool honored_marker_on_line(Iron_FileMarkerGate *gate, const char *line,
                                   size_t len, uint32_t phys,
                                   Iron_FileMarker *out) {
    size_t i = marker_skip_blanks(line, 0, len);
    size_t intro = iron_comment_intro_len(line + i, len - i);
    if (intro == 0) return false;
    i += intro;
    if (!iron_file_marker_parse(line + i, len - i, out)) return false;
    return iron_file_marker_admit(gate, phys, out);
}

/* One index per rendering, borrowing line starts only until the last
 * excerpt is printed. Replaying markers and walking from byte zero for
 * every context line made a batch of D errors in N bytes cost O(D*N).
 * Each file maps logical lines to their FIRST physical occurrence, even
 * when a later marker resets the line number or repeats a filename. */
typedef struct { const char *start; bool marker; } SourceLine;
typedef struct { uint32_t key, value; } LineEntry;
typedef struct { uint32_t logical, physical, count; } LineRange;
typedef struct {
    LineRange *ranges;
    size_t remaining;
    LineEntry *lines;
} LineMap;
typedef struct { char *key; LineMap map; } FileEntry;
typedef struct Iron_DiagSource {
    SourceLine *physical;
    FileEntry *files;
    LineMap any_file;  /* spans without a filename */
    uint32_t unnamed;     /* lines before the first marker match any file */
} SourceIndex;

/* Consecutive lines between two markers need only one entry. Appending
 * in source order preserves the first occurrence after an @line reset. */
static void add_range(LineMap *map, LineRange range) {
    arrput(map->ranges, range);
    map->remaining += range.count;
}

/* Spend at most one comparison per source line across all lookups before
 * building the full index. A single excerpt never needs it, and neither
 * many resets nor many diagnostics can force repeated full scans. */
static uint32_t lookup_line(LineMap *map, uint32_t logical) {
    if (map->lines) return hmget(map->lines, logical);
    for (ptrdiff_t i = 0; i < arrlen(map->ranges); i++) {
        if (!map->remaining) {
            for (ptrdiff_t j = 0; j < arrlen(map->ranges); j++) {
                LineRange r = map->ranges[j];
                for (uint32_t k = 0; k < r.count; k++) {
                    uint32_t key = r.logical + k;
                    if (hmgeti(map->lines, key) < 0)
                        hmput(map->lines, key, r.physical + k);
                }
            }
            arrfree(map->ranges);
            return hmget(map->lines, logical);
        }
        map->remaining--;
        LineRange r = map->ranges[i];
        uint32_t offset = logical - r.logical;
        if (offset < r.count) return r.physical + offset;
    }
    return 0;
}

static void free_map(LineMap *map) {
    arrfree(map->ranges);
    hmfree(map->lines);
}

static void index_source(SourceIndex *src, const char *text) {
    Iron_FileMarkerGate gate = iron_file_marker_gate(g_diag_user_start_line);
    char *name = NULL;
    FileEntry *file = NULL;
    LineRange range = {0};
    sh_new_arena(src->files);
    const char *p = text;
    for (;;) {
        uint32_t phys = (uint32_t)arrlen(src->physical) + 1;
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        Iron_FileMarker m;
        bool marker = honored_marker_on_line(&gate, p, len, phys, &m);
        SourceLine line = { p, marker };
        arrput(src->physical, line);
        if (file && !marker && *p) range.count++;
        if (file && (marker || !eol) && range.count) {
            add_range(&file->map, range);
            add_range(&src->any_file, range);
        }
        if (marker) {
            arrsetlen(name, m.name_len + 1);
            memcpy(name, m.name, m.name_len);
            name[m.name_len] = '\0';
            ptrdiff_t i = shgeti(src->files, name);
            if (i < 0) {
                FileEntry entry = { .key = name };
                shputs(src->files, entry);
                i = shgeti(src->files, name);
            }
            file = &src->files[i];
            range = (LineRange){ m.line_reset ? m.line_reset : phys + 1, phys + 1, 0 };
        } else if (!file && *p) {
            src->unnamed = phys;
        }
        if (!eol) break;
        p = eol + 1;  /* include the empty line after a final newline */
    }
    arrfree(name);
}

static void free_index(SourceIndex *src) {
    for (ptrdiff_t i = 0; i < shlen(src->files); i++) free_map(&src->files[i].map);
    shfree(src->files);
    free_map(&src->any_file);
    arrfree(src->physical);
}

static uint32_t find_physical_line(SourceIndex *src, const char *filename, uint32_t logical) {
    if (logical <= src->unnamed) return logical;
    if (!filename) return lookup_line(&src->any_file, logical);
    ptrdiff_t i = shgeti(src->files, filename);
    return i < 0 ? 0 : lookup_line(&src->files[i].map, logical);
}

static uint32_t resolve_physical_line(SourceIndex *src, const char *filename,
                                      uint32_t logical) {
    uint32_t phys = find_physical_line(src, filename, logical);
    return phys ? phys : logical;
}

Iron_DiagSource *iron_diag_source_open(const char *source_text) {
    if (!source_text) return NULL;
    SourceIndex *src = (SourceIndex *)calloc(1, sizeof(*src));
    if (src) index_source(src, source_text);
    return src;
}

void iron_diag_source_close(Iron_DiagSource *src) {
    if (!src) return;
    free_index(src);
    free(src);
}

const char *iron_diag_source_line(Iron_DiagSource *src, const char *filename, uint32_t line,
                                  size_t *len) {
    if (!src || line == 0) return NULL;
    uint32_t phys = find_physical_line(src, filename, line);
    if (phys == 0 || phys > arrlenu(src->physical)) return NULL;
    const char *p = src->physical[phys - 1].start;
    *len = strcspn(p, "\n");
    return p;
}

static bool physical_line_is_marker(const SourceIndex *src, uint32_t lineno) {
    return lineno && lineno <= arrlenu(src->physical) && src->physical[lineno - 1].marker;
}

static int get_source_line(const SourceIndex *src, uint32_t lineno,
                           char *buf, size_t buf_size) {
    if (lineno > arrlenu(src->physical)) return 0;
    const char *p = src->physical[lineno ? lineno - 1 : 0].start;

    /* Copy until newline or end. */
    size_t i = 0;
    while (*p != '\0' && *p != '\n' && i < buf_size - 1) {
        buf[i++] = *p++;
    }
    /* A line longer than the buffer is cut: not inside a UTF-8 sequence
     * (the output would not be valid UTF-8). */
    if (((unsigned char)*p & 0xC0) == 0x80) {
        while (i > 0 && ((unsigned char)buf[i - 1] & 0xC0) == 0x80) i--;
        if (i > 0) i--;   /* the sequence's lead byte */
    }
    buf[i] = '\0';
    return 1;
}

/* "      = help: text": a text of several lines keeps them aligned under the
 * first. */
static void print_multiline(const char *kind, const char *text) {
    fprintf(stderr, "      = %s: ", kind);
    size_t pad = 10 + strlen(kind);
    for (const char *p = text; *p; p++) {
        fputc(*p, stderr);
        if (*p == '\n' && p[1]) fprintf(stderr, "%*s", (int)pad, "");
    }
    fputc('\n', stderr);
}

/* One source line with a marker (`^` for the primary span, `-` for the
 * related one) under its column and the label after it. */
static void print_marked_line(SourceIndex *src, Iron_Span sp,
                              char mark, const char *label,
                              const char *color_start, const char *color_end) {
    char line_buf[512];
    uint32_t phys = resolve_physical_line(src, sp.filename, sp.line);
    if (!get_source_line(src, phys, line_buf, sizeof(line_buf))) return;
    fprintf(stderr, "%5u | %s\n", sp.line, line_buf);
    fprintf(stderr, "      | ");
    uint32_t col = sp.col > 0 ? sp.col : 1;
    for (uint32_t i = 1; i < col; i++) fputc(' ', stderr);
    if (mark == '^') fprintf(stderr, "%s^%s", color_start, color_end);
    else fputc(mark, stderr);
    if (label) fprintf(stderr, " %s", label);
    fputc('\n', stderr);
}

/* The source of a labeled diagnostic: the related line (a declaration,
 * usually above the use) and the primary line, each with its label. */
static void print_labeled_source(const Iron_Diagnostic *d, SourceIndex *src,
                                 const char *color_start, const char *color_end) {
    bool related = d->related_span.line > 0 &&
        (d->related_span.filename == d->span.filename ||
         (d->related_span.filename && d->span.filename &&
          strcmp(d->related_span.filename, d->span.filename) == 0));
    fprintf(stderr, "      |\n");
    if (related && d->related_span.line < d->span.line) {
        print_marked_line(src, d->related_span, '-', d->related_label,
                          color_start, color_end);
        if (d->span.line > d->related_span.line + 1) fprintf(stderr, "  ... |\n");
    }
    print_marked_line(src, d->span, '^', d->label, color_start, color_end);
    if (related && d->related_span.line >= d->span.line) {
        if (d->related_span.line > d->span.line + 1) fprintf(stderr, "  ... |\n");
        if (d->related_span.line == d->span.line) {
            fprintf(stderr, "      | ");
            uint32_t col = d->related_span.col > 0 ? d->related_span.col : 1;
            for (uint32_t i = 1; i < col; i++) fputc(' ', stderr);
            fprintf(stderr, "- %s\n", d->related_label ? d->related_label : "");
        } else {
            print_marked_line(src, d->related_span, '-', d->related_label,
                              color_start, color_end);
        }
    }
    fprintf(stderr, "      |\n");
}

const char *iron_diag_full_text(const Iron_Diagnostic *d, Iron_Arena *arena) {
    if (!d) return "";
    /* The related label names "here": an editor shows it at its own
     * location (relatedInformation), not in this text. */
    const char *parts[4] = { d->message, d->label, d->note, d->suggestion };
    const char *prefix[4] = { "", "", "note: ", "help: " };
    size_t n = 1;
    for (int i = 0; i < 4; i++) if (parts[i]) n += strlen(parts[i]) + strlen(prefix[i]) + 1;
    char *out = (char *)iron_arena_alloc(arena, n, 1);
    if (!out) return d->message ? d->message : "";
    out[0] = '\0';
    size_t len = 0;
    for (int i = 0; i < 4; i++) {
        if (!parts[i] || !parts[i][0]) continue;
        if (len > 0) out[len++] = '\n';
        size_t pl = strlen(prefix[i]), tl = strlen(parts[i]);
        memcpy(out + len, prefix[i], pl); len += pl;
        memcpy(out + len, parts[i], tl); len += tl;
        out[len] = '\0';
    }
    return out;
}

static void print_diag(const Iron_Diagnostic *d, SourceIndex *src) {
    int color = use_color();

    const char *level_str;
    const char *color_start = "";
    const char *color_end   = "";

    if (color) {
        color_end = "\033[0m";
    }

    switch (d->level) {
    case IRON_DIAG_ERROR:
        level_str   = "error";
        if (color) color_start = "\033[1;31m";
        break;
    case IRON_DIAG_WARNING:
        level_str   = "warning";
        if (color) color_start = "\033[1;33m";
        break;
    case IRON_DIAG_NOTE:
        level_str   = "note";
        if (color) color_start = "\033[1;36m";
        break;
    default:
        level_str = "unknown";
        break;
    }

    /* Header: "error[E0001]: message" / "warning[W0605]: message".
     * Phase 28 (Plan 28-03): warnings carry the `W` code prefix (not `E`) so
     * the W06xx warning range is distinguishable in tool output and matches
     * the fixture/ctest contract (W0605 ARENA-09). Errors and notes keep `E`. */
    char code_letter = (d->level == IRON_DIAG_WARNING) ? 'W' : 'E';
    fprintf(stderr, "%s%s[%c%04d]%s: %s\n",
            color_start, level_str, code_letter, d->code, color_end, d->message);

    /* Location: "  --> file.iron:5:10" */
    if (d->outside_source && d->span.line == 0)
        fprintf(stderr, "  --> %s\n", d->span.filename ? d->span.filename : "<unknown>");
    else
        fprintf(stderr, "  --> %s:%u:%u\n",
                d->span.filename ? d->span.filename : "<unknown>",
                d->span.line,
                d->span.col);

    /* Source context: up to 3 lines (line above, error line, line below).
     * 2026-07 diagnostics remediation: spans carry per-file line numbers
     * while src is the concatenated compile buffer, so the span's
     * (filename, line) is first mapped back to the physical buffer line
     * (identity for marker-less sources). Labels stay in the span's own
     * (per-file) numbering; `-- @file:` marker lines are suppressed from
     * the context window (they sit on file boundaries). */
    if (d->outside_source) {
        /* No excerpt: the file is not part of the source. */
    } else if (src != NULL && (d->label || d->related_label || d->note)) {
        print_labeled_source(d, src, color_start, color_end);
        if (d->note) print_multiline("note", d->note);
    } else if (src != NULL) {
        char line_buf[512];
        uint32_t error_line = d->span.line;
        uint32_t phys_line  = resolve_physical_line(src,
                                                    d->span.filename,
                                                    error_line);

        /* Line above (if it exists and is not a file-boundary marker). */
        if (error_line > 1 && phys_line > 1) {
            if (get_source_line(src, phys_line - 1, line_buf, sizeof(line_buf)) &&
                !physical_line_is_marker(src, phys_line - 1)) {
                fprintf(stderr, "%5u | %s\n", error_line - 1, line_buf);
            }
        }

        /* Error line. */
        if (get_source_line(src, phys_line, line_buf, sizeof(line_buf))) {
            fprintf(stderr, "%5u | %s\n", error_line, line_buf);

            /* Caret pointing to the column. */
            fprintf(stderr, "      | ");
            uint32_t col = d->span.col > 0 ? d->span.col : 1;
            for (uint32_t i = 1; i < col; i++) {
                fprintf(stderr, " ");
            }
            fprintf(stderr, "%s^%s\n", color_start, color_end);
        }

        /* Line below (unless it is a file-boundary marker). */
        if (get_source_line(src, phys_line + 1, line_buf, sizeof(line_buf)) &&
            !physical_line_is_marker(src, phys_line + 1)) {
            fprintf(stderr, "%5u | %s\n", error_line + 1, line_buf);
        }
    }

    if ((src == NULL || d->outside_source) && d->note) print_multiline("note", d->note);

    /* Suggestion. */
    if (d->suggestion != NULL) {
        print_multiline("help", d->suggestion);
    }

    fprintf(stderr, "\n");
}

void iron_diag_emit_outside(Iron_DiagList *list, Iron_Arena *arena, Iron_DiagLevel level,
                            int code, Iron_Span span, const char *message,
                            const char *suggestion) {
    int before = list->count;
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    iron_diag_emit_labeled(list, arena, level, code, span, message, NULL, none, NULL, NULL,
                           suggestion);
    if (list->count > before) list->items[list->count - 1].outside_source = true;
}

void iron_diag_print_all(const Iron_DiagList *list, const char *source_text) {
    int n = arrlen(list->items);
    if (!n) return;
    SourceIndex index = {0};
    if (source_text) index_source(&index, source_text);
    for (int i = 0; i < n; i++)
        print_diag(&list->items[i], source_text ? &index : NULL);
    free_index(&index);
}

void iron_diag_print(const Iron_Diagnostic *d, const char *source_text) {
    SourceIndex index = {0};
    if (source_text) index_source(&index, source_text);
    print_diag(d, source_text ? &index : NULL);
    free_index(&index);
}

void iron_diaglist_free(Iron_DiagList *list) {
    arrfree(list->items);
    list->items         = NULL;
    list->count         = 0;
    list->error_count   = 0;
    list->warning_count = 0;
}

/* ── Internal compiler error (PROT-03) ───────────────────────────────────── */

void iron_ice(const char *fmt, ...) {
    fprintf(stderr, "iron: internal compiler error: ");
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fprintf(stderr, "\n");
    fflush(stderr);
    abort();
}

/* ── AST node kind assertion impl (PROT-03) ──────────────────────────────── */

/* Forward declared in src/parser/ast.h. Lives here (not in ast.h) so the impl
 * can call iron_ice without pulling the diagnostics surface into ast.h as a
 * transitive dependency. ast.h already includes diagnostics.h for Iron_Span,
 * so the declaration of iron_node_assert_kind_impl piggybacks on that include. */
void iron_node_assert_kind_impl(const Iron_Node *node,
                                Iron_NodeKind expected,
                                const char *file,
                                int line,
                                const char *func) {
    if (!node) {
        iron_ice("iron_node_assert_kind: NULL node (expected kind %d) at %s:%d in %s",
                 (int)expected, file, line, func);
    }
    if (node->kind != expected) {
        iron_ice("iron_node_assert_kind: expected kind %d, got %d at %s:%d in %s",
                 (int)expected, (int)node->kind, file, line, func);
    }
}

void iron_diaglist_truncate(Iron_DiagList *list, int count) {
    if (!list || count < 0 || count >= list->count) return;
    arrsetlen(list->items, count);
    list->count = count;
    list->error_count = 0;
    list->warning_count = 0;
    for (int i = 0; i < count; i++) {
        if (list->items[i].level == IRON_DIAG_ERROR) list->error_count++;
        else if (list->items[i].level == IRON_DIAG_WARNING) list->warning_count++;
    }
}
