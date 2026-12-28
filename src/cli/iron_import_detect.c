#include "cli/iron_import_detect.h"
#include "lexer/lexer.h"
#include "diagnostics/diagnostics.h"
#include "vendor/stb_ds.h"
#include <ctype.h>
#include <string.h>

/* Whether the text has the word `import` and then, after nothing but spaces,
 * the word `module_name`. A source without them has no such import, and one
 * pass over its bytes says so; with them it takes the lexer to tell an
 * import from a comment or a string. */
static bool may_import(const char *source, const char *module_name) {
    size_t name_len = strlen(module_name);
    for (const char *p = source; (p = strstr(p, "import")) != NULL; ) {
        p += 6;
        const char *q = p;
        /* What the lexer skips between two tokens: these and a byte-order mark. */
        while (*q == ' ' || *q == '\t' || *q == '\r' ||
               strncmp(q, "\xEF\xBB\xBF", 3) == 0)
            q += (unsigned char)*q == 0xEF ? 3 : 1;
        if (strncmp(q, module_name, name_len) == 0 &&
            !isalnum((unsigned char)q[name_len]) && q[name_len] != '_')
            return true;
    }
    return false;
}

bool iron_detect_import(const char *source, const char *filename,
                        const char *module_name, Iron_Arena *arena) {
    if (!source || !module_name || !may_import(source, module_name)) return false;
    const char *fname = filename ? filename : "<import-detect>";

    /* Create a throwaway diagnostic list — lex errors are ignored for detection */
    Iron_DiagList diags = iron_diaglist_create();

    Iron_Lexer lexer = iron_lexer_create(source, fname, arena, &diags);
    Iron_Token *tokens = iron_lex_all(&lexer);

    bool found = false;
    if (tokens) {
        ptrdiff_t count = arrlen(tokens);
        for (ptrdiff_t i = 0; i < count - 1; i++) {
            if (tokens[i].kind == IRON_TOK_IMPORT &&
                tokens[i + 1].kind == IRON_TOK_IDENTIFIER &&
                tokens[i + 1].value != NULL &&
                strcmp(tokens[i + 1].value, module_name) == 0) {
                found = true;
                break;
            }
        }
        arrfree(tokens);
    }

    iron_diaglist_free(&diags);
    return found;
}
