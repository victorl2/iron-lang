/* diag_json.h: a diagnostic as JSON (#3249), for `--format=json` and for
 * `ironc check --why`. The fields are documented in the manual, 10.7; a
 * change that takes one away or gives one another meaning raises
 * IRON_DIAG_JSON_SCHEMA (cli/json_summary.h). */
#ifndef IRON_DIAG_JSON_H
#define IRON_DIAG_JSON_H

#include "analyzer/diag_fix.h"
#include "diagnostics/diagnostics.h"

#include <stdio.h>

/* A string, `null` for NULL. Bytes that are not UTF-8 become U+FFFD: the
 * output is always valid JSON. */
void iron_json_string(FILE *out, const char *s);

/* `{"file": .., "line": .., "col": .., "end_line": .., "end_col": ..}`:
 * 1-based, columns in bytes, the end exclusive. With a `source`, also
 * `char_col` and `end_char_col`, the same columns counted in characters
 * (`null` when the source does not hold the line). */
void iron_json_span(FILE *out, Iron_Span span, Iron_DiagSource *source);

/* What a diagnostic is printed with. */
typedef struct {
    const Iron_BorrowResult *borrow;    /* names the function of a borrow-check error */
    Iron_DiagSource         *source;    /* NULL: no character columns */
    const Iron_DiagFix      *fixes;     /* iron_diag_fixes, best first */
    int                      fix_count;
} Iron_DiagJson;

/* The fields of a diagnostic, without the braces, so that a caller can add
 * its own. `with` NULL: no fix fields. */
void iron_diag_json_fields(FILE *out, const Iron_Diagnostic *d, const Iron_DiagJson *with);

#endif /* IRON_DIAG_JSON_H */
