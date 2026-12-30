/* Phase 10 Plan 10-01 (VIS-01..04, D-02) -- LSP-only visibility adapter
 * implementation. Per RESEARCH Conflict 3, only 3 decl kinds carry a
 * visibility bit in the rebased v3 AST; all others default-true.
 *
 * Two pure functions:
 *   ilsp_vis_is_public  -- per-decl-kind switch over the v3 AST
 *   ilsp_vis_can_see    -- cross-module gate (path equality +
 *                          stdlib carve-out + visibility)
 * and ilsp_vis_library_private (#1559, see the header), which reads the
 * program and this thread's library registry.
 *
 * No allocation, no globals, no I/O. NULL inputs return defensively
 * (false for is_public; true for can_see same-module-without-canonical
 * graceful fallback per D-04 Pitfall 5). Phase 1 HARD-04 abort-audit
 * posture preserved -- no iron_ice / iron_oom_abort sites added. */

#include "lsp/facade/nav/visibility.h"

#include "lsp/facade/nav/nav_common.h"  /* ilsp_nav_path_is_stdlib (D-08) */

#include "analyzer/stdlib_private.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

bool ilsp_vis_is_public(const Iron_Node *d) {
    if (!d) return false;
    /* Cast to int to silence -Werror=switch-enum on the explicit default
     * arm; the analyzer convention (e.g. buckets.c:104, workspace_symbol.c:62)
     * uses the same cast for partial-enum switches. */
    switch ((int)d->kind) {
        case IRON_NODE_FIELD:
            return ((const Iron_Field *)d)->is_pub;
        /* Declarations are private to their file unless marked `pub`,
         * matching what the compiler enforces (E0320). */
        case IRON_NODE_FUNC_DECL:
            return ((const Iron_FuncDecl *)d)->is_pub;
        case IRON_NODE_METHOD_DECL:
            return ((const Iron_MethodDecl *)d)->is_pub;
        case IRON_NODE_OBJECT_DECL:
            return ((const Iron_ObjectDecl *)d)->is_pub;
        case IRON_NODE_ENUM_DECL:
            return ((const Iron_EnumDecl *)d)->is_pub;
        default:
            /* InterfaceDecl / ValDecl / VarDecl carry no visibility bit;
             * params and locals are scope-local. */
            return true;
    }
}

bool ilsp_vis_can_see(const char       *decl_canonical,
                      const char       *requester_canonical,
                      const Iron_Node  *decl_node) {
    /* D-04 + Pitfall 5 defensive default-allow when paths are
     * unavailable (open-doc-without-canonical-path treated as
     * same-module). */
    if (!decl_canonical || !requester_canonical) return true;
    /* D-13 pointer-equality fast path; arena-interned canonicals
     * may compare equal by pointer (Phase 3 NAV-15). */
    if (decl_canonical == requester_canonical) return true;
    if (strcmp(decl_canonical, requester_canonical) == 0) return true;
    /* XXX_PHASE_14 MIG-01: stdlib carve-out lives until MIG-01 stamps
     * `pub` onto the stdlib .iron surface (src/stdlib + src/runtime).
     * After that flip this branch is removed and stdlib symbols obey
     * the same visibility predicate as user-workspace symbols. */
    if (ilsp_nav_path_is_stdlib(decl_canonical)) return true;
    return ilsp_vis_is_public(decl_node);
}

/* The object whose fields include `field`, among every declaration the
 * analysis saw (the document's, its package's and the library's). */
static const Iron_ObjectDecl *field_owner(const Iron_Program *program, const Iron_Node *field) {
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        for (int j = 0; j < od->field_count; j++)
            if (od->fields[j] == field) return od;
    }
    return NULL;
}

/* The conditions of the resolver (E0320 for a name) and of
 * report_library_private_field in typecheck.c (for a field). A program's
 * own declaration of a listed name is not the library's. */
bool ilsp_vis_library_private(const Iron_Program    *program,
                              const Iron_Node       *decl,
                              const Iron_ObjectDecl *owner) {
    if (!program || !decl) return false;
    int start = program->user_source_start_line;
    const char *name = NULL;
    switch ((int)decl->kind) {
        case IRON_NODE_FUNC_DECL:
            name = ((const Iron_FuncDecl *)decl)->name;
            break;
        case IRON_NODE_VAL_DECL:
            if (!((const Iron_ValDecl *)decl)->is_global) return false;
            name = ((const Iron_ValDecl *)decl)->name;
            break;
        case IRON_NODE_VAR_DECL:
            if (!((const Iron_VarDecl *)decl)->is_global) return false;
            name = ((const Iron_VarDecl *)decl)->name;
            break;
        case IRON_NODE_FIELD: {
            const Iron_Field *f = (const Iron_Field *)decl;
            if (!owner) owner = field_owner(program, decl);
            return owner && owner->name && f->name &&
                   iron_stdlib_private_field(owner->name, f->name) &&
                   iron_stdlib_private_in_library(owner->span, start);
        }
        default:
            return false;
    }
    return name && iron_stdlib_private_decl(name) &&
           iron_stdlib_private_in_library(decl->span, start);
}

bool ilsp_vis_library_private_constructor(const Iron_Program *program,
                                         const Iron_ObjectDecl *object) {
    if (!object || !iron_stdlib_private_object(object->name)) return false;
    for (int i = 0; i < object->field_count; i++)
        if (ilsp_vis_library_private(program, object->fields[i], object)) return true;
    return false;
}
