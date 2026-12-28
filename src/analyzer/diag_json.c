/* diag_json.c: a diagnostic as JSON. See diag_json.h. */
#include "analyzer/diag_json.h"

#include <string.h>

/* The length of the UTF-8 sequence at `p` (NUL-terminated), 0 when it is
 * not one. */
static int utf8_len(const unsigned char *p) {
    int n = *p < 0x80 ? 1 : *p >= 0xC2 && *p < 0xE0 ? 2 : (*p & 0xF0) == 0xE0 ? 3
          : *p >= 0xF0 && *p < 0xF5 ? 4 : 0;
    for (int i = 1; i < n; i++)
        if ((p[i] & 0xC0) != 0x80) return 0;
    if ((*p == 0xE0 && p[1] < 0xA0) || (*p == 0xED && p[1] > 0x9F) ||
        (*p == 0xF0 && p[1] < 0x90) || (*p == 0xF4 && p[1] > 0x8F))
        return 0;
    return n;
}

void iron_json_string(FILE *out, const char *s) {
    if (!s) { fputs("null", out); return; }
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        int n = utf8_len(p);
        if (n == 0) fputs("\\ufffd", out);
        else if (*p == '"' || *p == '\\') fprintf(out, "\\%c", *p);
        else if (*p == '\n') fputs("\\n", out);
        else if (*p == '\t') fputs("\\t", out);
        else if (*p == '\r') fputs("\\r", out);
        else if (*p < 0x20) fprintf(out, "\\u%04x", *p);
        else fwrite(p, 1, (size_t)n, out);
        p += n ? n : 1;
    }
    fputc('"', out);
}

/* `, "<key>": N`, the 1-based byte column `col` counted in characters. */
static void char_column(FILE *out, const char *key, Iron_DiagSource *source, const char *file,
                        uint32_t line, uint32_t col) {
    size_t len = 0;
    const char *text = iron_diag_source_line(source, file, line, &len);
    if (!text) {
        fprintf(out, ", \"%s\": null", key);
        return;
    }
    uint32_t chars = col;
    for (size_t i = 0; i < len && i + 1 < col; i++)
        if (((unsigned char)text[i] & 0xC0) == 0x80) chars--;
    fprintf(out, ", \"%s\": %u", key, (unsigned)chars);
}

/* The fields of a span whose end is exclusive. */
static void span_fields(FILE *out, const char *file, uint32_t line, uint32_t col,
                        uint32_t end_line, uint32_t end_col, Iron_DiagSource *source) {
    fputs("{\"file\": ", out);
    iron_json_string(out, file ? file : "");
    fprintf(out, ", \"line\": %u, \"col\": %u, \"end_line\": %u, \"end_col\": %u",
            (unsigned)line, (unsigned)col, (unsigned)end_line, (unsigned)end_col);
    if (!source) return;
    char_column(out, "char_col", source, file, line, col);
    char_column(out, "end_char_col", source, file, end_line, end_col);
}

void iron_json_span(FILE *out, Iron_Span s, Iron_DiagSource *source) {
    /* Some spans have a start only: the end is one byte after it. */
    span_fields(out, s.filename, s.line, s.col, s.end_line ? s.end_line : s.line,
                (s.end_line ? s.end_col : s.col) + 1, source);
    fputc('}', out);
}

static void fix_json(FILE *out, const Iron_DiagFix *fix, Iron_DiagSource *source) {
    fputs("{\"kind\": ", out);
    iron_json_string(out, fix->kind);
    fputs(", \"title\": ", out);
    iron_json_string(out, fix->title);
    fprintf(out, ", \"preferred\": %s, \"effect\": ", fix->preferred ? "true" : "false");
    iron_json_string(out, fix->effect);
    fputs(", \"behaviour\": ", out);
    iron_json_string(out, fix->behaviour);
    fputs(", \"order\": ", out);
    iron_json_string(out, fix->order);
    fprintf(out, ", \"cost\": %d, \"edits\": [", fix->cost);
    for (int i = 0; i < fix->edit_count; i++) {
        const Iron_FixEdit *e = &fix->edits[i];
        if (i) fputs(", ", out);
        span_fields(out, e->file, e->line, e->col, e->end_line, e->end_col, source);
        fputs(", \"new_text\": ", out);
        iron_json_string(out, e->new_text);
        fputc('}', out);
    }
    fputs("]}", out);
}

/* One entry of `notes`. */
static void note_json(FILE *out, int *count, const char *kind, const char *message,
                      const Iron_Span *span, Iron_DiagSource *source) {
    fputs((*count)++ ? ", {\"kind\": " : "{\"kind\": ", out);
    iron_json_string(out, kind);
    fputs(", \"message\": ", out);
    iron_json_string(out, message);
    fputs(", \"span\": ", out);
    if (span) iron_json_span(out, *span, source);
    else fputs("null", out);
    fputc('}', out);
}

void iron_diag_json_fields(FILE *out, const Iron_Diagnostic *d, const Iron_DiagJson *with) {
    static const Iron_DiagJson none;
    const Iron_DiagJson *w = with ? with : &none;
    const char *severity = d->level == IRON_DIAG_ERROR ? "error"
                         : d->level == IRON_DIAG_WARNING ? "warning" : "note";
    char code[16];
    snprintf(code, sizeof(code), "%c%04d", d->level == IRON_DIAG_WARNING ? 'W' : 'E', d->code);
    fprintf(out, "\"code\": \"%s\", \"severity\": \"%s\", \"message\": ", code, severity);
    iron_json_string(out, d->message);
    fputs(", \"file\": ", out);
    iron_json_string(out, d->span.filename);
    fputs(", \"span\": ", out);
    if (d->span.line) iron_json_span(out, d->span, w->source);
    else fputs("null", out);   /* about a file as a whole */
    fputs(", \"label\": ", out);
    iron_json_string(out, d->label);
    fputs(", \"notes\": [", out);
    int notes = 0;
    if (d->related_span.line)
        note_json(out, &notes, "related", d->related_label, &d->related_span, w->source);
    if (d->note) note_json(out, &notes, "note", d->note, NULL, w->source);
    if (d->suggestion) note_json(out, &notes, "help", d->suggestion, NULL, w->source);
    fputc(']', out);
    if (with) {
        fputs(", \"fix\": ", out);
        if (w->fix_count > 0) fix_json(out, &w->fixes[0], w->source);
        else fputs("null", out);
        fputs(", \"other_fixes\": [", out);
        for (int i = 1; i < w->fix_count; i++) {
            if (i > 1) fputs(", ", out);
            fix_json(out, &w->fixes[i], w->source);
        }
        fputc(']', out);
    }
    fprintf(out, ", \"explain\": \"iron explain %s\"", code);
    const char *rule = iron_borrow_rule_of_code(d->code);
    if (!rule) return;
    fputs(", \"rule\": ", out);
    iron_json_string(out, rule);
    fputs(", \"function\": ", out);
    iron_json_string(out, iron_borrow_unit_at(w->borrow, d->span));
    fputs(", \"path\": [", out);
    for (int i = 0; i < d->step_count; i++) {
        fputs(i ? ", {\"role\": " : "{\"role\": ", out);
        iron_json_string(out, d->steps[i].role);
        fputs(", \"span\": ", out);
        iron_json_span(out, d->steps[i].span, w->source);
        fputs(", \"label\": ", out);
        iron_json_string(out, d->steps[i].label);
        fputc('}', out);
    }
    fputc(']', out);
}
