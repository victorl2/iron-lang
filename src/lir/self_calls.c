/* self_calls.c -- see self_calls.h. */
#include "lir/self_calls.h"
#include "parser/ast.h"
#include "vendor/stb_ds.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* The graph has a node for each function and one, the last, for "code the
 * LIR does not name": a function with an instruction that may run such code
 * has an edge to it, and it has one to every function that may be run that
 * way. */
typedef struct {
    const IronLIR_Module *module;
    int    n;           /* functions; node n is the unnamed code */
    int  **edges;       /* [n + 1], stb_ds arrays */
    bool  *by_value;    /* [n] the function is used other than by calling it */
    struct { char *key; int *value; } *by_name;             /* name -> functions */
    struct { const Iron_Type *key; bool value; } *plain;
} SelfGraph;

/* As lir_reach.c compares names: two that may become one C symbol are one. */
static const char *self_key(const char *name, char *buf, size_t cap) {
    if (strncmp(name, "Iron_", 5) == 0) name += 5;
    size_t n = 0;
    for (; name[n] && n + 1 < cap; n++) buf[n] = (char)tolower((unsigned char)name[n]);
    buf[n] = '\0';
    return buf;
}

static int *self_find(SelfGraph *g, const char *name) {
    char buf[512];
    if (!name || strlen(name) >= sizeof(buf)) return NULL;
    ptrdiff_t i = shgeti(g->by_name, self_key(name, buf, sizeof(buf)));
    return i < 0 ? NULL : g->by_name[i].value;
}

static bool self_has_hook(SelfGraph *g, const char *type_name) {
    static const char *const hooks[] = {"drop", "copy", "hash", "equals", "to_string"};
    for (size_t h = 0; h < sizeof(hooks) / sizeof(hooks[0]); h++) {
        char name[512];
        if (strlen(type_name) + strlen(hooks[h]) + 2 > sizeof(name)) return true;
        strcpy(name, type_name);
        strcat(name, "_");
        strcat(name, hooks[h]);
        if (self_find(g, name)) return true;
    }
    return false;
}

/* True when no operation on a value of type `t` (its copy, its end, a
 * comparison, a hash) runs code of the program. */
static bool self_plain_type(SelfGraph *g, const Iron_Type *t, int depth) {
    if (!t) return true;
    if (depth > 6) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_ARRAY:    return self_plain_type(g, t->array.elem, depth + 1);
    case IRON_TYPE_VIEW:     return self_plain_type(g, t->view.elem, depth + 1);
    case IRON_TYPE_PTR:      return self_plain_type(g, t->ptr.pointee, depth + 1);
    case IRON_TYPE_NULLABLE: return self_plain_type(g, t->nullable.inner, depth + 1);
    case IRON_TYPE_ENUM:     return t->enu.decl && !t->enu.decl->has_payloads;
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!self_plain_type(g, t->tuple.elem_types[i], depth + 1)) return false;
        return true;
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od || !od->name || t->object.elem || od->field_count == 0 || od->extends_name ||
            od->implements_count || od->patch_implements_count) return false;
        ptrdiff_t seen = hmgeti(g->plain, t);
        if (seen >= 0) return g->plain[seen].value;
        bool plain = !self_has_hook(g, od->name);
        for (int i = 0; i < od->field_count && plain; i++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[i];
            plain = f->resolved_type && self_plain_type(g, f->resolved_type, depth + 1);
        }
        hmput(g->plain, t, plain);
        return plain;
    }
    case IRON_TYPE_INTERFACE: case IRON_TYPE_FUNC: case IRON_TYPE_RC: case IRON_TYPE_WEAK_RC:
    case IRON_TYPE_GENERIC_PARAM: case IRON_TYPE_ERROR:
        return false;
    default:
        return true;   /* numbers, Bool, String, SIMD, Void, null */
    }
}

static bool self_is_number(const Iron_Type *t) {
    return t && ((t->kind >= IRON_TYPE_INT && t->kind <= IRON_TYPE_FLOAT64) ||
                 t->kind == IRON_TYPE_BOOL);
}

static const IronLIR_Instr *self_value(const IronLIR_Func *fn, IronLIR_ValueId id) {
    return id != IRON_LIR_VALUE_INVALID && id < (IronLIR_ValueId)arrlen(fn->value_table)
               ? fn->value_table[id] : NULL;
}

static const char *self_func_ref(const IronLIR_Func *fn, IronLIR_ValueId id) {
    const IronLIR_Instr *v = self_value(fn, id);
    return v && v->kind == IRON_LIR_FUNC_REF ? v->func_ref.func_name : NULL;
}

/* The functions a call names, as edges. False when it names none: a call of
 * a value, of a method behind an interface, of the runtime. */
static bool self_call_targets(SelfGraph *g, const IronLIR_Func *fn, const IronLIR_Instr *call,
                              int **out) {
    bool found = false;
    const char *names[2] = {call->call.func_decl ? call->call.func_decl->name : NULL,
                            self_func_ref(fn, call->call.func_ptr)};
    for (int k = 0; k < 2; k++) {
        if (!names[k]) continue;
        /* (hir_lower.c may have put `u`s before the name of the declaration.) */
        char buf[512];
        size_t len = strlen(names[k]);
        for (size_t u = 0; u <= 4 && u + len + 1 < sizeof(buf); u++) {
            memset(buf, 'u', u);
            memcpy(buf + u, names[k], len + 1);
            int *to = self_find(g, buf);
            for (ptrdiff_t i = 0; i < arrlen(to); i++) {
                if (g->module->funcs[to[i]]->block_count == 0) continue;
                arrput(*out, to[i]);
                found = true;
            }
        }
    }
    return found;
}

static void self_scan(SelfGraph *g, int fi) {
    const IronLIR_Func *fn = g->module->funcs[fi];
    bool plain = fn->capture_count == 0 && !fn->dispatch_of;
    for (int i = 0; i < fn->param_count && plain; i++)
        plain = self_plain_type(g, fn->params[i].type, 0);
    for (int bi = 0; bi < fn->block_count; bi++) {
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            const IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            IronLIR_ValueId callee = IRON_LIR_VALUE_INVALID;
            if (in->kind != IRON_LIR_FUNC_REF && !self_plain_type(g, in->type, 0)) plain = false;
            switch ((int)in->kind) {
            case IRON_LIR_CALL:
                /* (The runtime runs code of the program only through a value
                 * that is not plain.) */
                self_call_targets(g, fn, in, &g->edges[fi]);
                if (self_func_ref(fn, in->call.func_ptr)) callee = in->call.func_ptr;
                else if (!in->call.func_decl) plain = false;
                if (in->call.func_decl && in->call.func_decl->is_extern) plain = false;
                break;
            case IRON_LIR_CONST_INT: case IRON_LIR_CONST_FLOAT: case IRON_LIR_CONST_BOOL:
            case IRON_LIR_CONST_STRING: case IRON_LIR_CONST_NULL:
            case IRON_LIR_ADD: case IRON_LIR_SUB: case IRON_LIR_MUL: case IRON_LIR_DIV:
            case IRON_LIR_MOD: case IRON_LIR_EQ: case IRON_LIR_NEQ: case IRON_LIR_LT:
            case IRON_LIR_LTE: case IRON_LIR_GT: case IRON_LIR_GTE: case IRON_LIR_AND:
            case IRON_LIR_OR: case IRON_LIR_SHL: case IRON_LIR_SHR: case IRON_LIR_BAND:
            case IRON_LIR_BOR: case IRON_LIR_BXOR: case IRON_LIR_NEG: case IRON_LIR_NOT:
            case IRON_LIR_BNOT: case IRON_LIR_ALLOCA: case IRON_LIR_LOAD: case IRON_LIR_STORE:
            case IRON_LIR_GET_FIELD: case IRON_LIR_SET_FIELD: case IRON_LIR_GET_INDEX:
            case IRON_LIR_SET_INDEX: case IRON_LIR_JUMP: case IRON_LIR_BRANCH:
            case IRON_LIR_SWITCH: case IRON_LIR_RETURN: case IRON_LIR_CAST:
            case IRON_LIR_CONSTRUCT: case IRON_LIR_ARRAY_LIT: case IRON_LIR_SLICE:
            case IRON_LIR_IS_NULL: case IRON_LIR_IS_NOT_NULL: case IRON_LIR_INTERP_STRING:
            case IRON_LIR_SCOPE_ENTER: case IRON_LIR_SCOPE_LEAVE: case IRON_LIR_FUNC_REF:
            case IRON_LIR_PHI: case IRON_LIR_POISON: case IRON_LIR_ADDR_OF:
            case IRON_LIR_PTR_LOAD: case IRON_LIR_PTR_STORE: case IRON_LIR_PTR_OFFSET:
            case IRON_LIR_PTR_DIFF: case IRON_LIR_GENCHECK:
                break;
            /* Tasks, closures, the heap, arenas and counted handles. (-Wswitch-enum
             * opt-out: an instruction not listed above may run any code.) */
            default:
                plain = false;
                break;
            }
            IronLIR_Operands ops = iron_lir_operands(in);
            IronLIR_ValueId op;
            while (iron_lir_next_operand(&ops, &op)) {
                if (op == callee) { callee = IRON_LIR_VALUE_INVALID; continue; }
                const char *ref = self_func_ref(fn, op);
                if (!ref) continue;
                plain = false;
                int *to = self_find(g, ref);
                for (ptrdiff_t i = 0; i < arrlen(to); i++) g->by_value[to[i]] = true;
            }
        }
    }
    if (!plain) arrput(g->edges[fi], g->n);
}

/* A plain function of the program is run only by a call that names it, unless
 * it is used as a value. Methods (hooks, implementors), lifted bodies and the
 * library's functions may be run by code the emitter writes. */
static bool self_run_by_name_only(const SelfGraph *g, int fi) {
    const IronLIR_Func *fn = g->module->funcs[fi];
    if (!fn->is_user_func || fn->is_user_method || fn->dispatch_of || g->by_value[fi] ||
        fn->capture_count > 0 || strncmp(fn->name, "__", 2) == 0) return false;
    static const char *const hooks[] = {"_drop", "_copy", "_hash", "_equals", "_to_string"};
    size_t len = strlen(fn->name);
    for (size_t h = 0; h < sizeof(hooks) / sizeof(hooks[0]); h++) {
        size_t hl = strlen(hooks[h]);
        if (len > hl && strcmp(fn->name + len - hl, hooks[h]) == 0) return false;
    }
    return true;
}

/* Strongly connected components (Tarjan, with a stack of its own). comp[v] is
 * the component of v, size[c] its nodes. */
static void self_components(SelfGraph *g, int *comp, int *size) {
    int n = g->n + 1, next = 1, comps = 0;
    int *index = (int *)calloc((size_t)n * 3, sizeof(int));
    if (!index) iron_oom_abort("self_calls.c:self_components");
    int *low = index + n, *at = low + n;
    int *stack = NULL, *work = NULL;
    for (int v = 0; v < n; v++) comp[v] = -1;
    for (int root = 0; root < n; root++) {
        if (index[root]) continue;
        arrput(work, root);
        while (arrlen(work) > 0) {
            int v = work[arrlen(work) - 1];
            if (!index[v]) {
                index[v] = low[v] = next++;
                arrput(stack, v);
            }
            if (at[v] < (int)arrlen(g->edges[v])) {
                int to = g->edges[v][at[v]];
                if (!index[to]) { arrput(work, to); continue; }   /* back here after it */
                if (comp[to] < 0 && low[to] < low[v]) low[v] = low[to];
                at[v]++;
                continue;
            }
            (void)arrpop(work);
            if (low[v] != index[v]) continue;
            size[comps] = 0;
            for (int w = -1; w != v; ) {
                w = arrpop(stack);
                comp[w] = comps;
                size[comps]++;
            }
            comps++;
        }
    }
    arrfree(stack);
    arrfree(work);
    free(index);
}

/* Whether a call of `fn` may lead back into the component of functions that
 * `fi` is in. */
static bool self_call_stays(SelfGraph *g, int fi, const IronLIR_Instr *call, const int *comp) {
    int *to = NULL;
    bool stays = false;
    self_call_targets(g, g->module->funcs[fi], call, &to);
    for (ptrdiff_t i = 0; i < arrlen(to); i++) stays = stays || comp[to[i]] == comp[fi];
    arrfree(to);
    return stays;
}

/* True when only arithmetic on numbers and moves between the function's own
 * variables stand between the call at instruction `ii` of block `bi` and the
 * return. `alone`: the function is the only one of its component, and then
 * anything may stand there if the next call of itself comes before the
 * return: the pass has to move that call too, and it can only when the
 * function writes nothing. */
static bool self_call_is_last(SelfGraph *g, int fi, int bi, int ii, const int *comp, bool alone) {
    const IronLIR_Func *fn = g->module->funcs[fi];
    bool more = false;   /* something else was seen */
    for (int jumps = 0; jumps <= fn->block_count; jumps++) {
        const IronLIR_Block *blk = fn->blocks[bi];
        const IronLIR_Instr *in = NULL;
        for (ii++; ii < blk->instr_count; ii++) {
            in = blk->instrs[ii];
            bool harmless = false;
            switch ((int)in->kind) {
            case IRON_LIR_CONST_INT: case IRON_LIR_CONST_FLOAT: case IRON_LIR_CONST_BOOL:
            case IRON_LIR_CONST_NULL: case IRON_LIR_PHI: case IRON_LIR_POISON:
            case IRON_LIR_FUNC_REF:
                harmless = true;
                break;
            /* (No comparison: with a choice it may become `max`, which the
             * pass gives a wrong range, llvm/llvm-project#233085.) */
            case IRON_LIR_ADD: case IRON_LIR_SUB: case IRON_LIR_MUL: case IRON_LIR_BAND:
            case IRON_LIR_BOR: case IRON_LIR_BXOR: case IRON_LIR_SHL: case IRON_LIR_SHR:
            case IRON_LIR_NEG: case IRON_LIR_NOT: case IRON_LIR_BNOT: case IRON_LIR_CAST:
                harmless = self_is_number(in->type);
                break;
            case IRON_LIR_LOAD: case IRON_LIR_STORE: {
                const IronLIR_Instr *slot =
                    self_value(fn, in->kind == IRON_LIR_LOAD ? in->load.ptr : in->store.ptr);
                harmless = slot && slot->kind == IRON_LIR_ALLOCA && !slot->alloca.global_name &&
                           !slot->alloca.reference_param && !slot->alloca.is_boxed &&
                           self_plain_type(g, slot->alloca.alloc_type, 0);
                break;
            }
            case IRON_LIR_RETURN:
                return !more;
            case IRON_LIR_CALL:
                if (self_call_stays(g, fi, in, comp)) return alone;
                break;
            default:   /* -Wswitch-enum opt-out: anything else is not known to be harmless */
                break;
            }
            if (iron_lir_is_terminator(in->kind)) break;
            more = more || !harmless;
        }
        if (!in || in->kind != IRON_LIR_JUMP) return false;
        int to = 0;
        while (to < fn->block_count && fn->blocks[to]->id != in->jump.target) to++;
        if (to == fn->block_count) return false;
        bi = to;
        ii = -1;
    }
    return false;   /* a loop */
}

/* The answer for one function by itself. That of several functions that call
 * each other is the worst of theirs: inlined into one, what follows the call
 * in each of them follows the call to itself. */
static IronSelfCalls self_answer(SelfGraph *g, int fi, const int *comp, const int *size) {
    const IronLIR_Func *fn = g->module->funcs[fi];
    IronSelfCalls answer = IRON_SELF_CALLS_NONE;
    for (int bi = 0; bi < fn->block_count; bi++) {
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            const IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in->kind != IRON_LIR_CALL || !self_call_stays(g, fi, in, comp)) continue;
            if (!self_call_is_last(g, fi, bi, ii, comp, size[comp[fi]] == 1))
                return IRON_SELF_CALLS_UNPROVEN;
            answer = IRON_SELF_CALLS_LAST;
        }
    }
    return answer;
}

IronSelfCallsEntry *iron_lir_self_calls(const IronLIR_Module *module) {
    SelfGraph g = {.module = module, .n = module->func_count};
    size_t n = (size_t)g.n;
    g.edges = (int **)calloc(n + 1, sizeof(int *));
    g.by_value = (bool *)calloc(n + 1, sizeof(bool));
    int *comp = (int *)calloc((n + 1) * 2, sizeof(int));
    if (!g.edges || !g.by_value || !comp) iron_oom_abort("self_calls.c:iron_lir_self_calls");
    sh_new_strdup(g.by_name);
    char buf[512];
    for (int fi = 0; fi < g.n; fi++) {
        const char *key = self_key(module->funcs[fi]->name, buf, sizeof(buf));
        int *idx = shget(g.by_name, key);
        arrput(idx, fi);
        shput(g.by_name, key, idx);
    }
    for (int fi = 0; fi < g.n; fi++) self_scan(&g, fi);
    for (int fi = 0; fi < g.n; fi++)
        if (!self_run_by_name_only(&g, fi)) arrput(g.edges[g.n], fi);

    int *size = comp + n + 1;
    self_components(&g, comp, size);
    /* (A component is numbered below g.n + 1.) */
    IronSelfCalls *worst = (IronSelfCalls *)malloc((n + 1) * sizeof(*worst));
    if (!worst) iron_oom_abort("self_calls.c:iron_lir_self_calls");
    for (int c = 0; c <= g.n; c++) worst[c] = IRON_SELF_CALLS_NONE;
    for (int fi = 0; fi < g.n; fi++) {
        IronSelfCalls a = self_answer(&g, fi, comp, size);
        if (a < worst[comp[fi]]) worst[comp[fi]] = a;
    }
    /* In a component with the unnamed code no call is known. */
    if (size[comp[g.n]] > 1) worst[comp[g.n]] = IRON_SELF_CALLS_UNPROVEN;
    IronSelfCallsEntry *answers = NULL;
    for (int fi = 0; fi < g.n; fi++) {
        if (module->funcs[fi]->is_extern || module->funcs[fi]->block_count == 0) continue;
        hmput(answers, module->funcs[fi], worst[comp[fi]]);
    }
    free(worst);

    for (int fi = 0; fi <= g.n; fi++) arrfree(g.edges[fi]);
    for (ptrdiff_t i = 0; i < shlen(g.by_name); i++) arrfree(g.by_name[i].value);
    shfree(g.by_name);
    hmfree(g.plain);
    free(g.edges);
    free(g.by_value);
    free(comp);
    return answers;
}
