/* layout_analysis.c -- Phase 48: Field access analysis for layout optimization.
 *
 * 1. Which fields of each implementor a list of interface values stores
 *    (iron_layout_analyze): one whole-module answer per (implementor,
 *    field), see the comment above the analysis.
 *
 * 2. SoA/AoS layout selection (Phase 48-02, iron_layout_select):
 *    For each split-eligible for-loop, counts accessed fields per type and
 *    selects SoA when the access ratio is below IRON_SOA_THRESHOLD.
 *    Also detects common fields shared across all alive implementors.
 */

#include "lir/layout_analysis.h"
#include "lir/emit_helpers.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

/* ── Which fields a list of interface values stores ───────────────────────
 *
 * A list of interface values keeps its elements per implementor, and may
 * leave a field of an implementor out of that storage; an element read
 * from the list is then rebuilt with that field zero. The rebuilt element
 * is an ordinary value of the interface: it is passed to functions,
 * narrowed by `match` or `is`, copied into other objects. So a field may
 * be left out only when nothing in the whole program can read it, and the
 * answer is one per (implementor, field) for the whole module: the struct
 * of the list, every function that fills it and every function that reads
 * it ask the same question and must get the same answer (#1692: the
 * answer used to be kept per list literal, so a function that received
 * the list, or read the field after a type test, disagreed with the
 * storage and read zero).
 *
 * A field is kept when any of these holds:
 *   1. some GET_FIELD or SET_FIELD in the module names it, on a value of
 *      any type (by name: over-approximates, never misses a read written
 *      in Iron);
 *   2. it is not a plain scalar (a left-out field is rebuilt as `0`, which
 *      is not a value of an object, String, list, rc or pointer type, and
 *      would lose its destructor);
 *   3. its implementor has a user `drop` (whose body may read any field);
 *   4. its implementor can be read by code this module does not hold:
 *      it is declared by a library stub, a function without a body
 *      (runtime, extern or library) receives or returns it or its
 *      interface, or the module has an unchecked pointer to it (C code or
 *      a pointer cast reads the bytes).
 */

typedef struct { const void *key; bool value; } LayoutPtrSet;

/* Record every object and interface declaration `t` holds a value of. */
static void note_escaping_type(Iron_Type *t, LayoutPtrSet **objs,
                               LayoutPtrSet **ifaces, int depth) {
    if (!t || depth > 16) return;
    if (t->kind == IRON_TYPE_OBJECT) {
        if (t->object.decl) hmput(*objs, (const void *)t->object.decl, true);
        /* Box[T], Map[K, V] */
        note_escaping_type(t->object.elem, objs, ifaces, depth + 1);
        note_escaping_type(t->object.elem2, objs, ifaces, depth + 1);
    } else if (t->kind == IRON_TYPE_INTERFACE) {
        if (t->interface.decl) hmput(*ifaces, (const void *)t->interface.decl, true);
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        note_escaping_type(t->nullable.inner, objs, ifaces, depth + 1);
    } else if (t->kind == IRON_TYPE_ARRAY) {
        note_escaping_type(t->array.elem, objs, ifaces, depth + 1);
    } else if (t->kind == IRON_TYPE_RC) {
        note_escaping_type(t->rc.inner, objs, ifaces, depth + 1);
    } else if (t->kind == IRON_TYPE_WEAK_RC) {
        note_escaping_type(t->weak_rc.inner, objs, ifaces, depth + 1);
    } else if (t->kind == IRON_TYPE_PTR) {
        note_escaping_type(t->ptr.pointee, objs, ifaces, depth + 1);
    } else if (t->kind == IRON_TYPE_VIEW) {
        note_escaping_type(t->view.elem, objs, ifaces, depth + 1);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            note_escaping_type(t->tuple.elem_types[i], objs, ifaces, depth + 1);
    }
}

/* An unchecked pointer anywhere in `t`: what it points to escapes. */
static void note_unchecked_pointee(Iron_Type *t, LayoutPtrSet **objs,
                                   LayoutPtrSet **ifaces, int depth) {
    if (!t || depth > 16) return;
    if (t->kind == IRON_TYPE_PTR) {
        if (t->ptr.is_unchecked)
            note_escaping_type(t->ptr.pointee, objs, ifaces, 0);
        else
            note_unchecked_pointee(t->ptr.pointee, objs, ifaces, depth + 1);
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        note_unchecked_pointee(t->nullable.inner, objs, ifaces, depth + 1);
    } else if (t->kind == IRON_TYPE_OBJECT) {
        note_unchecked_pointee(t->object.elem, objs, ifaces, depth + 1);
        note_unchecked_pointee(t->object.elem2, objs, ifaces, depth + 1);
    } else if (t->kind == IRON_TYPE_ARRAY) {
        note_unchecked_pointee(t->array.elem, objs, ifaces, depth + 1);
    } else if (t->kind == IRON_TYPE_VIEW) {
        note_unchecked_pointee(t->view.elem, objs, ifaces, depth + 1);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            note_unchecked_pointee(t->tuple.elem_types[i], objs, ifaces, depth + 1);
    }
}

static void mark_field_used(LayoutAnalysis *la, const char *type_name,
                            const char *field_name) {
    char buf[512];
    int len = snprintf(buf, sizeof(buf), "%s:%s", type_name, field_name);
    if (len < 0 || (size_t)len >= sizeof(buf)) {
        /* A name too long for the key: the query cannot find it either
         * and answers "used" (iron_layout_is_field_used). */
        la->key_overflow = true;
        return;
    }
    shput(la->field_used, buf, true);
}

/* The LIR name of a type's user drop: the lowercased type name + "_drop",
 * as in emit_helpers. */
static bool module_has_user_drop(IronLIR_Module *module, const char *type_name) {
    char dn[256];
    size_t tl = strlen(type_name);
    if (tl + 6 >= sizeof(dn)) return true;   /* cannot tell: keep the fields */
    for (size_t ci = 0; ci < tl; ci++) {
        char ch = type_name[ci];
        dn[ci] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
    }
    memcpy(dn + tl, "_drop", 6);
    return iron_lir_module_find_func(module, dn) != NULL;
}

/* ── SoA/AoS layout selection helpers (Phase 48-02) ─────────────────────── */

/* String-keyed boolean hash map entry for stb_ds (avoids anonymous struct issues) */
typedef struct {
    char *key;
    bool value;
} FieldNameEntry;

/* Count how many GET_FIELD/SET_FIELD accesses a loop body makes on the loop
 * variable (or its LOAD aliases).  Populates out_fields with field names. */
static void count_loop_body_fields(IronLIR_Func *fn, IronLIR_Block *body,
                                    int body_start_ii,
                                    IronLIR_ValueId get_index_vid,
                                    FieldNameEntry **out_fields) {
    if (!fn || !body || !out_fields) return;

    /* Build set of value ids that represent the loop element:
     * 1. The GET_INDEX result (get_index_vid)
     * 2. LOADs from ALLOCAs that store the GET_INDEX result */
    struct { IronLIR_ValueId key; bool value; } *elem_vids = NULL;
    hmput(elem_vids, get_index_vid, true);

    /* Find STORE(alloca, get_index_vid) in the body, then LOAD from that alloca */
    for (int ii = 0; ii < body->instr_count; ii++) {
        IronLIR_Instr *instr = body->instrs[ii];
        if (instr->kind == IRON_LIR_STORE && instr->store.value == get_index_vid) {
            hmput(elem_vids, instr->store.ptr, true);
        }
    }
    /* Also find LOADs from those ALLOCAs */
    for (int ii = 0; ii < body->instr_count; ii++) {
        IronLIR_Instr *instr = body->instrs[ii];
        if (instr->kind == IRON_LIR_LOAD) {
            if (hmgeti(elem_vids, instr->load.ptr) >= 0) {
                hmput(elem_vids, instr->id, true);
            }
        }
    }

    /* Scan GET_FIELD/SET_FIELD on element-derived values */
    for (int ii = body_start_ii; ii < body->instr_count; ii++) {
        IronLIR_Instr *instr = body->instrs[ii];
        if (instr->kind == IRON_LIR_JUMP) break;
        if (instr->kind != IRON_LIR_GET_FIELD &&
            instr->kind != IRON_LIR_SET_FIELD) continue;

        const char *fname = instr->field.field;
        if (!fname || strcmp(fname, "count") == 0) continue;

        if (hmgeti(elem_vids, instr->field.object) >= 0) {
            shput(*out_fields, fname, true);
        }
    }

    hmfree(elem_vids);
}

/* Map type annotation name to C type string (minimal version for layout analysis). */
static const char *layout_annotation_to_c(const char *name) {
    if (!name) return "int64_t";
    if (strcmp(name, "Int") == 0)     return "int64_t";
    if (strcmp(name, "Int8") == 0)    return "int8_t";
    if (strcmp(name, "Int16") == 0)   return "int16_t";
    if (strcmp(name, "Int32") == 0)   return "int32_t";
    if (strcmp(name, "Int64") == 0)   return "int64_t";
    if (strcmp(name, "UInt") == 0)    return "uint64_t";
    if (strcmp(name, "UInt8") == 0)   return "uint8_t";
    if (strcmp(name, "UInt16") == 0)  return "uint16_t";
    if (strcmp(name, "UInt32") == 0)  return "uint32_t";
    if (strcmp(name, "UInt64") == 0)  return "uint64_t";
    if (strcmp(name, "Float") == 0)   return "double";
    if (strcmp(name, "Float32") == 0) return "float";
    if (strcmp(name, "Float64") == 0) return "double";
    if (strcmp(name, "Bool") == 0)    return "bool";
    if (strcmp(name, "String") == 0)  return "Iron_String";
    return "int64_t";
}

/* ── Public API ──────────────────────────────────────────────────────────── */

void iron_layout_analyze(LayoutAnalysis *la,
                         IronLIR_Module *module,
                         Iron_IfaceRegistry *iface_reg) {
    if (!la || !module) return;

    sh_new_strdup(la->field_used);

    /* stb_ds string set: every field name some GET_FIELD/SET_FIELD reads
     * or writes, anywhere in the module. */
    struct { char *key; bool value; } *names = NULL;
    sh_new_strdup(names);
    LayoutPtrSet *whole_objs = NULL;    /* Iron_ObjectDecl * read elsewhere */
    LayoutPtrSet *whole_ifaces = NULL;  /* Iron_InterfaceDecl * read elsewhere */

    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn) continue;
        bool bodiless = fn->is_extern || fn->block_count == 0;
        for (int pi = 0; pi < fn->param_count; pi++) {
            Iron_Type *pt = fn->params[pi].type;
            if (bodiless) note_escaping_type(pt, &whole_objs, &whole_ifaces, 0);
            else note_unchecked_pointee(pt, &whole_objs, &whole_ifaces, 0);
        }
        if (bodiless) {
            note_escaping_type(fn->return_type, &whole_objs, &whole_ifaces, 0);
            continue;
        }
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *instr = blk->instrs[ii];
                if ((instr->kind == IRON_LIR_GET_FIELD ||
                     instr->kind == IRON_LIR_SET_FIELD) && instr->field.field)
                    shput(names, instr->field.field, true);
                note_unchecked_pointee(instr->type, &whole_objs, &whole_ifaces, 0);
            }
        }
    }

    if (iface_reg) {
        for (int ri = 0; ri < (int)shlen(iface_reg->map); ri++) {
            Iron_IfaceEntry *entry = &iface_reg->map[ri].value;
            bool iface_whole = entry->iface_decl &&
                (hmgeti(whole_ifaces, (const void *)entry->iface_decl) >= 0 ||
                 iron_origin_is_library_stub(entry->iface_decl->span.filename));
            for (int j = 0; j < entry->impl_count; j++) {
                Iron_IfaceImpl *impl = &entry->impls[j];
                Iron_ObjectDecl *od = impl->decl;
                if (!od || !impl->type_name) continue;
                bool whole = iface_whole ||
                    hmgeti(whole_objs, (const void *)od) >= 0 ||
                    iron_origin_is_library_stub(od->span.filename) ||
                    module_has_user_drop(module, od->name ? od->name : impl->type_name);
                for (int fi = 0; fi < od->field_count; fi++) {
                    Iron_Field *f = (Iron_Field *)od->fields[fi];
                    if (!f || !f->name) continue;
                    Iron_Type *ft = f->resolved_type ? f->resolved_type
                                                     : f->field_type_cached;
                    bool scalar = ft && (iron_type_is_integer(ft) ||
                                         iron_type_is_float(ft) ||
                                         ft->kind == IRON_TYPE_BOOL);
                    if (whole || !scalar || shgeti(names, f->name) >= 0)
                        mark_field_used(la, impl->type_name, f->name);
                }
            }
        }
    }

    shfree(names);
    hmfree(whole_objs);
    hmfree(whole_ifaces);
}

bool iron_layout_is_field_used(LayoutAnalysis *la,
                               const char *type_name,
                               const char *field_name) {
    /* Conservative: if no analysis was performed, assume all fields used */
    if (!la || !la->field_used || la->key_overflow) return true;
    if (!type_name || !field_name) return true;

    char buf[512];
    int len = snprintf(buf, sizeof(buf), "%s:%s", type_name, field_name);
    if (len < 0 || (size_t)len >= sizeof(buf)) return true;
    return shgeti(la->field_used, buf) >= 0;
}

const char *iron_layout_literal_interface(const IronLIR_Instr *in) {
    if (!in || in->kind != IRON_LIR_ARRAY_LIT) return NULL;
    /* A fixed array or bounded vector holds its elements inline. */
    if (in->type && in->type->kind == IRON_TYPE_ARRAY && in->type->array.size >= 0)
        return NULL;
    const Iron_Type *elem = in->array_lit.elem_type;
    return elem && elem->kind == IRON_TYPE_INTERFACE && elem->interface.decl
        ? elem->interface.decl->name : NULL;
}

void iron_layout_select(LayoutAnalysis *la,
                        IronLIR_Module *module,
                        Iron_IfaceRegistry *iface_reg) {
    if (!la || !module || !iface_reg) return;

    /* Initialize hash maps */
    sh_new_strdup(la->layout_decisions);
    sh_new_strdup(la->common_fields);

    /* ── Pass 1: Per-loop field access ratio analysis ─────────────────────
     * For each function, find split-eligible for-loops (same pattern as emit_c.c),
     * count field accesses in the loop body, and compute access ratios per type.
     * The interface with the lowest ratio across all loops gets SoA. */

    /* Track lowest ratio per "iface_mangled:type_name" */
    struct { char *key; double value; } *min_ratios = NULL;
    sh_new_strdup(min_ratios);

    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn || fn->is_extern || fn->block_count == 0) continue;

        /* Find split-eligible for-loops (mirror emit_c.c SplitLoopInfo detection) */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            if (!blk->label || strncmp(blk->label, "for_pre", 7) != 0) continue;

            /* A value id belongs to one function. A literal with the
             * same number in another function says nothing about this
             * loop's list (#1702). */
            IronLIR_ValueId split_arr_vid = IRON_LIR_VALUE_INVALID;
            const char *iface = NULL;
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in2 = blk->instrs[ii];
                if (in2->kind != IRON_LIR_GET_FIELD || !in2->field.field ||
                    strcmp(in2->field.field, "count") != 0) continue;
                IronLIR_ValueId id = in2->field.object;
                if (id >= arrlenu(fn->value_table)) continue;
                iface = iron_layout_literal_interface(fn->value_table[id]);
                if (iface) {
                    split_arr_vid = id;
                    break;
                }
            }
            if (!iface) continue;
            const char *iface_mangled = emit_mangle_name(iface, la->arena);

            /* Navigate to body block following same pattern as emit_c.c */
            IronLIR_Instr *pre_term = blk->instrs[blk->instr_count - 1];
            if (pre_term->kind != IRON_LIR_JUMP) continue;
            int header_bi = -1;
            for (int bi2 = 0; bi2 < fn->block_count; bi2++) {
                if (fn->blocks[bi2]->id == pre_term->jump.target) { header_bi = bi2; break; }
            }
            if (header_bi < 0) continue;

            IronLIR_Block *header = fn->blocks[header_bi];
            IronLIR_Instr *hdr_term = header->instrs[header->instr_count - 1];
            if (hdr_term->kind != IRON_LIR_BRANCH) continue;
            int body_bi = -1;
            for (int bi2 = 0; bi2 < fn->block_count; bi2++) {
                if (fn->blocks[bi2]->id == hdr_term->branch.then_block) { body_bi = bi2; break; }
            }
            if (body_bi < 0) continue;

            IronLIR_Block *body = fn->blocks[body_bi];
            IronLIR_Instr *body_term = body->instrs[body->instr_count - 1];
            if (body_term->kind != IRON_LIR_JUMP) continue;

            /* Find GET_INDEX and body_start_ii */
            IronLIR_ValueId get_index_vid = IRON_LIR_VALUE_INVALID;
            int body_start = 0;
            for (int ii = 0; ii < body->instr_count; ii++) {
                IronLIR_Instr *in2 = body->instrs[ii];
                if (in2->kind == IRON_LIR_GET_INDEX &&
                    in2->index.array == split_arr_vid) {
                    get_index_vid = in2->id;
                    body_start = ii + 1;
                    if (body_start < body->instr_count &&
                        body->instrs[body_start]->kind == IRON_LIR_STORE) {
                        body_start++;
                    }
                    break;
                }
                if (in2->kind == IRON_LIR_LOAD) continue;
            }
            if (get_index_vid == IRON_LIR_VALUE_INVALID) continue;

            /* Count directly accessed fields in loop body */
            FieldNameEntry *body_fields = NULL;
            sh_new_strdup(body_fields);
            count_loop_body_fields(fn, body, body_start, get_index_vid, &body_fields);

            /* For each implementor type of this interface, compute access ratio */
            for (int ri = 0; ri < (int)shlen(iface_reg->map); ri++) {
                Iron_IfaceEntry *entry = &iface_reg->map[ri].value;
                const char *mangled_buf = emit_mangle_name(entry->iface_name, la->arena);
                if (strcmp(mangled_buf, iface_mangled) != 0) continue;

                for (int ji = 0; ji < entry->impl_count; ji++) {
                    Iron_IfaceImpl *impl = &entry->impls[ji];
                    if (!impl->is_alive || !impl->decl) continue;

                    int total = impl->decl->field_count;
                    if (total == 0) continue;

                    /* Count how many of this type's fields are accessed:
                     * - directly in the loop body (body_fields)
                     * - anywhere in the program (the fields the list stores) */
                    int accessed = 0;
                    Iron_ObjectDecl *od = impl->decl;
                    for (int fdi = 0; fdi < od->field_count; fdi++) {
                        Iron_Field *f = (Iron_Field *)od->fields[fdi];
                        /* Check direct access in loop body */
                        if (shgeti(body_fields, f->name) >= 0) {
                            accessed++;
                            continue;
                        }
                        /* A field the list stores is rebuilt on every
                         * element read, whether this loop reads it or not */
                        if (la->field_used &&
                            iron_layout_is_field_used(la, impl->type_name, f->name)) {
                            accessed++;
                        }
                    }

                    double ratio = (double)accessed / (double)total;

                    /* Build key: "iface_mangled:type_name" */
                    char rkey[768];
                    snprintf(rkey, sizeof(rkey), "%s:%s", iface_mangled, impl->type_name);

                    /* Keep the lowest ratio (most SoA-friendly) */
                    ptrdiff_t ri2 = shgeti(min_ratios, rkey);
                    if (ri2 < 0 || ratio < min_ratios[ri2].value) {
                        shput(min_ratios, rkey, ratio);
                    }
                }
                break;
            }

            shfree(body_fields);
        }
    }

    /* Convert minimum ratios to layout decisions */
    for (ptrdiff_t i = 0; i < shlen(min_ratios); i++) {
        IronLayoutKind kind = (min_ratios[i].value < IRON_SOA_THRESHOLD)
            ? IRON_LAYOUT_SOA : IRON_LAYOUT_AOS;
        shput(la->layout_decisions, min_ratios[i].key, kind);
    }
    shfree(min_ratios);

    /* ── Pass 2: Common field detection ──────────────────────────────────── */
    for (int ri = 0; ri < (int)shlen(iface_reg->map); ri++) {
        Iron_IfaceEntry *entry = &iface_reg->map[ri].value;
        if (entry->alive_count < 2) continue;  /* Need >= 2 implementors */

        /* Find the maximum field count across all alive implementors */
        int max_fields = 0;
        for (int ji = 0; ji < entry->impl_count; ji++) {
            if (!entry->impls[ji].is_alive || !entry->impls[ji].decl) continue;
            if (entry->impls[ji].decl->field_count > max_fields)
                max_fields = entry->impls[ji].decl->field_count;
        }

        CommonField *common = NULL;  /* stb_ds array */

        for (int pos = 0; pos < max_fields; pos++) {
            const char *expected_name = NULL;
            const char *expected_type = NULL;
            bool all_match = true;

            for (int ji = 0; ji < entry->impl_count; ji++) {
                Iron_IfaceImpl *impl = &entry->impls[ji];
                if (!impl->is_alive || !impl->decl) continue;

                Iron_ObjectDecl *od = impl->decl;
                if (pos >= od->field_count) {
                    all_match = false;
                    break;
                }

                Iron_Field *f = (Iron_Field *)od->fields[pos];
                const char *fname = f->name;
                const char *ftype = NULL;
                if (f->type_ann) {
                    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)f->type_ann;
                    if (!ta->is_func && !ta->is_nullable && !ta->is_array) {
                        ftype = ta->name;
                    }
                }

                if (!expected_name) {
                    expected_name = fname;
                    expected_type = ftype;
                } else {
                    if (!fname || !expected_name || strcmp(fname, expected_name) != 0) {
                        all_match = false;
                        break;
                    }
                    /* Compare types: both must be non-NULL and equal */
                    if (!ftype || !expected_type || strcmp(ftype, expected_type) != 0) {
                        all_match = false;
                        break;
                    }
                }
            }

            if (all_match && expected_name && expected_type) {
                CommonField cf;
                cf.name = expected_name;
                cf.c_type = layout_annotation_to_c(expected_type);
                cf.position = pos;
                arrput(common, cf);
            }
        }

        if (arrlen(common) > 0) {
            shput(la->common_fields, entry->iface_name, common);
        } else {
            arrfree(common);
        }
    }
}

IronLayoutKind iron_layout_get_kind(LayoutAnalysis *la,
                                     const char *iface_mangled,
                                     const char *type_name) {
    if (!la || !la->layout_decisions || !iface_mangled || !type_name)
        return IRON_LAYOUT_AOS;

    char key[768];
    snprintf(key, sizeof(key), "%s:%s", iface_mangled, type_name);
    ptrdiff_t idx = shgeti(la->layout_decisions, key);
    if (idx >= 0) return la->layout_decisions[idx].value;
    return IRON_LAYOUT_AOS;
}

CommonField *iron_layout_get_common_fields(LayoutAnalysis *la,
                                            const char *iface_name) {
    if (!la || !la->common_fields || !iface_name) return NULL;
    ptrdiff_t idx = shgeti(la->common_fields, iface_name);
    if (idx >= 0) return la->common_fields[idx].value;
    return NULL;
}

void iron_layout_free(LayoutAnalysis *la) {
    if (!la) return;
    shfree(la->field_used);
    la->field_used = NULL;

    /* Free layout decisions (Phase 48-02) */
    shfree(la->layout_decisions);
    la->layout_decisions = NULL;

    /* Free common fields arrays (Phase 48-02) */
    if (la->common_fields) {
        for (ptrdiff_t i = 0; i < shlen(la->common_fields); i++) {
            arrfree(la->common_fields[i].value);
        }
        shfree(la->common_fields);
        la->common_fields = NULL;
    }
}
