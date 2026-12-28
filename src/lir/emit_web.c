/* emit_web.c: the C file of a --target=web build.
 *
 * It is the file of the native target (emit_module, emit_c.c) but for the
 * header of Emscripten and the C `main`: a program with a frame loop was
 * split by web_main_loop_split.c, and its `main` gives the browser a function
 * to call for each frame.
 */

#include "lir/emit_web.h"
#include "lir/web_main_loop_split.h"
#include "lir/emit_helpers.h"
#include "util/strbuf.h"
#include <string.h>

/* The C `main` of a program with a frame loop (web_main_loop_split.c): it
 * runs `main` up to the loop, gives the browser the function that runs one
 * round of it, and returns. The program ends when a round says there is no
 * other. */
static void ew_emit_frame_main(EmitCtx *ctx) {
    Iron_StrBuf *sb = &ctx->main_wrapper;
    iron_strbuf_appendf(sb, "static void iron_web_exit(void) {\n");
    emit_program_exit(sb, ctx->module);
    iron_strbuf_appendf(sb,
        "}\n\n"
        "static void iron_web_frame(void *unused) {\n"
        "    (void)unused;\n"
        "    if (" IRON_WEB_FRAME_FUNC "()) return;\n"
        "    emscripten_cancel_main_loop();\n"
        "    iron_web_exit();\n"
        "}\n\n"
        "int main(int argc, char **argv) {\n");
    emit_program_enter(sb, ctx->module);
    iron_strbuf_appendf(sb,
        "    if (Iron_main()) emscripten_set_main_loop_arg(iron_web_frame, NULL, 0, 0);\n"
        "    else iron_web_exit();\n"
        "    return 0;\n"
        "}\n");
}

static IronLIR_Func *ew_entry(const IronLIR_Module *module) {
    for (int i = 0; i < module->func_count; i++) {
        IronLIR_Func *fn = module->funcs[i];
        if (fn && !fn->is_extern && fn->name && strcmp(fn->name, "main") == 0) return fn;
    }
    return NULL;
}

static void ew_emit_includes(EmitCtx *ctx) {
    iron_strbuf_appendf(&ctx->includes, "#include <emscripten/emscripten.h>\n");
    /* The browser has no command line, so `func main(args: [String])`
     * cannot be a web entry point. */
    IronLIR_Func *entry = ew_entry(ctx->module);
    if (entry && entry->param_count > 0) {
        iron_strbuf_appendf(&ctx->includes,
            "#error \"--target=web: main takes no command-line arguments; write func main()\"\n");
    }
}

static void ew_emit_main(EmitCtx *ctx) {
    IronLIR_Func *entry = ew_entry(ctx->module);
    if (ctx->module->web_frame) {
        ew_emit_frame_main(ctx);
    } else if (entry && entry->param_count == 0) {
        emit_program_main(ctx);
    } else if (ctx->module->global_count > 0) {
        /* The generated Emscripten shell invokes C main. Library-only
         * modules still need their globals initialized at instantiation. */
        iron_strbuf_appendf(&ctx->main_wrapper,
            "__attribute__((constructor)) static void "
            "__iron_module_init_ctor(void) {\n"
            "    __iron_module_init();\n"
            "}\n");
    }
}

/* ── Public entry point ───────────────────────────────────────────────────── */

const char *emit_web_module(IronLIR_Module *module,
                            Iron_Arena *arena,
                            Iron_DiagList *diags,
                            IronLIR_OptimizeInfo *opt_info,
                            Iron_IfaceRegistry *iface_reg,
                            bool warn_fusion_break,
                            bool report_compression) {
    static const EmitTarget web = { "web target", ew_emit_includes, ew_emit_main };
    return emit_module(module, arena, diags, opt_info, iface_reg, warn_fusion_break,
                       report_compression, &web);
}
