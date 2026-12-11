/* Phase 4 Plan 04-04 Task 01 (EDIT-07) — code-action registry.
 *
 * Dispatch table keyed on Iron_Diagnostic.code; mirrors the bsearch
 * pattern in src/lsp/server/dispatch.c. The table MUST remain sorted
 * ASC by code — bsearch relies on it, and the unit test asserts it.
 */

#include "lsp/facade/edit/codeaction/registry.h"

#include <stdlib.h>

/* The parser anchors this diagnostic on the final token of the signature.
 * Resolve translates its inclusive byte endpoint to the client's encoding. */
static void add_void_return(const Iron_Diagnostic *diag, struct IronLsp_Document *doc,
                            struct IronLsp_WorkspaceIndex *wi, Iron_Arena *arena,
                            IronLsp_CodeAction *out, size_t cap, size_t *count) {
    (void)wi;
    (void)arena;
    *count = 0;
    if (!diag || !doc || !cap || !diag->span.end_line) return;
    out[0] = (IronLsp_CodeAction){
        .title = "Insert ' -> Void'",
        .kind = "quickfix",
        .originating_diag = diag,
        .is_preferred = true,
        .insert_after = diag->span,
        .edit_new_text = " -> Void",
    };
    *count = 1;
}

/* Sort order MUST be ASC by numeric code value (bsearch invariant; the
 * test_table_sorted_asc_by_code unit test enforces this). Note that
 * IRON_ERR_TYPE_MISMATCH_LITERAL = 292 and IRON_ERR_MISSING_RETURN = 293
 * after the Phase 80 MUT renumber (see diagnostics.h:283-285); they
 * therefore sort AFTER 262/264, not before. */
const IronLsp_QuickfixEntry ilsp_quickfix_table[] = {
    /* 176  */ { IRON_ERR_MISSING_VAL_VAR,          ilsp_quickfix_missing_val_var          },  /* Phase 34 LSP-06 */
    /* 177  */ { IRON_ERR_FUNC_TYPE_RETURN,         add_void_return                       },
    /* 200  */ { IRON_ERR_UNDEFINED_VAR,            ilsp_quickfix_undefined_var            },
    /* 238  */ { IRON_ERR_READONLY_WRITE_SELF,      ilsp_quickfix_readonly_write_self      },
    /* 239  */ { IRON_ERR_READONLY_CALLS_MUTATING,  ilsp_quickfix_readonly_calls_mutating  },
    /* 262  */ { IRON_ERR_V3_INLINE_DEFAULT,        ilsp_quickfix_v3_inline_default        },
    /* 264  */ { IRON_ERR_V3_NO_INIT,               ilsp_quickfix_object_no_init           },
    /* 292  */ { IRON_ERR_TYPE_MISMATCH_LITERAL,    ilsp_quickfix_type_mismatch_literal    },
    /* 293  */ { IRON_ERR_MISSING_RETURN,           ilsp_quickfix_missing_return           },
    /* 328  */ { IRON_ERR_LIST_IMPLICIT_COPY,       ilsp_quickfix_implicit_copy            },  /* #1376 */
    /* 374  */ { IRON_ERR_BORROW_RAW_MEMORY,        ilsp_quickfix_borrow_raw               },  /* borrow checker, B5 */
    /* 375  */ { IRON_ERR_BORROW_CONSUMED,          ilsp_quickfix_borrow_verified          },  /* B2: verified fixes */
    /* 376  */ { IRON_ERR_BORROW_OUTLIVES,          ilsp_quickfix_borrow_verified          },  /* B1 */
    /* 377  */ { IRON_ERR_BORROW_STRUCTURAL,        ilsp_quickfix_borrow_verified          },  /* B3 */
    /* 378  */ { IRON_ERR_BORROW_LONG_LIVED,        ilsp_quickfix_borrow_verified          },  /* B4 */
    /* 379  */ { IRON_ERR_BORROW_NOT_SENDABLE,      ilsp_quickfix_borrow_verified          },  /* B7 */
    /* 380  */ { IRON_ERR_BORROW_GLOBAL_RACE,       ilsp_quickfix_borrow_verified          },  /* B7 */
    /* 606  */ { IRON_WARN_FORGOTTEN_FREE,          ilsp_quickfix_forgotten_free           },  /* Phase 34 LSP-07 */
    /* 611  */ { IRON_WARN_UNUSED_IMPORT,           ilsp_quickfix_unused_import            },
    /* 612  */ { IRON_WARN_REDUNDANT_CAST,          ilsp_quickfix_redundant_cast           },
    /* 613  */ { IRON_WARN_UNUSED_VAR,              ilsp_quickfix_unused_var_alloc         },  /* Phase 34 LSP-08 */
    /* 820  */ { IRON_ERR_READONLY_MEMORY,          ilsp_quickfix_readonly_memory          },  /* Phase 34 LSP-10 */
};
const size_t ilsp_quickfix_table_size =
    sizeof(ilsp_quickfix_table) / sizeof(ilsp_quickfix_table[0]);

static int qf_cmp(const void *key, const void *entry) {
    int ca = ((const IronLsp_QuickfixEntry *)key)->code;
    int cb = ((const IronLsp_QuickfixEntry *)entry)->code;
    return (ca > cb) - (ca < cb);
}

IronLsp_QuickfixFn ilsp_quickfix_lookup(int code) {
    IronLsp_QuickfixEntry key = { code, NULL };
    const IronLsp_QuickfixEntry *hit = (const IronLsp_QuickfixEntry *)bsearch(
        &key, ilsp_quickfix_table, ilsp_quickfix_table_size,
        sizeof(IronLsp_QuickfixEntry), qf_cmp);
    return hit ? hit->handler : NULL;
}
