#include "cli/iron_import_detect.h"
#include "lexer/lexer.h"
#include "diagnostics/diagnostics.h"
#include "vendor/stb_ds.h"
#include <string.h>

bool iron_detect_import(const char *source, const char *filename,
                        const char *module_name, Iron_Arena *arena) {
    if (!source || !module_name) return false;
    const char *fname = filename ? filename : "<import-detect>";

    /* Create a throwaway diagnostic list — lex errors are ignored for detection */
    Iron_DiagList diags = iron_diaglist_create();

    Iron_Lexer lexer = iron_lexer_create(source, fname, arena, &diags);
    const char **names = iron_lex_imports(&lexer);
    bool found = false;
    for (ptrdiff_t i = 0; !found && i < arrlen(names); i++)
        found = strcmp(names[i], module_name) == 0;
    arrfree(names);

    iron_diaglist_free(&diags);
    return found;
}
