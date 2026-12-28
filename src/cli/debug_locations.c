#include "cli/debug_locations.h"

#ifndef _WIN32
#include "cli/toolchain.h"
#include "vendor/stb_ds.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "util/io_record.h"   /* last: what is read here is recorded */

/* C can describe a pointer to the caller's storage, but has no declaration
 * for a local variable at that address. In the pinned Clang's debug records,
 * keep the scope and location of that pointer, give the variable its Iron
 * name and pointee type, and dereference the location once. */
#define VAR_PREFIX "_iron_dbg_var_"
#define LOCAL_RECORD "!DILocalVariable(name: \"" VAR_PREFIX
#define POINTER_RECORD "!DIDerivedType(tag: DW_TAG_pointer_type,"

typedef struct { unsigned key, value; } TypeEntry;

static bool write_locations(FILE *ir, FILE *out) {
    TypeEntry *pointees = NULL, *variables = NULL;
    char *line = NULL;
    size_t capacity = 0;
    unsigned id, type;
    int start;
    while (getline(&line, &capacity, ir) >= 0) {
        start = 0;
        if (sscanf(line, "!%u = %n", &id, &start) != 1 || !start) continue;
        const char *record = line + start;
        if (!strncmp(record, POINTER_RECORD, sizeof(POINTER_RECORD) - 1)) {
            const char *base = strstr(record, ", baseType: !");
            if (base && sscanf(base, ", baseType: !%u", &type) == 1)
                hmput(pointees, id, type);
        } else if (!strncmp(record, LOCAL_RECORD, sizeof(LOCAL_RECORD) - 1)) {
            const char *field = strstr(record, ", type: !");
            if (field && sscanf(field, ", type: !%u", &type) == 1)
                hmput(variables, id, type);
        }
    }
    bool ok = !ferror(ir) && fseek(ir, 0, SEEK_SET) == 0;
    while (ok && getline(&line, &capacity, ir) >= 0) {
        start = 0;
        if (sscanf(line, "!%u = %n", &id, &start) == 1 && start && hmgeti(variables, id) >= 0) {
            unsigned pointer = hmget(variables, id);
            ptrdiff_t p = hmgeti(pointees, pointer);
            if (p < 0) { ok = false; break; }
            char *name = line + start + sizeof(LOCAL_RECORD) - 1;
            char *field = strstr(name, ", type: !") + strlen(", type: !");
            char *after_type = field + strspn(field, "0123456789");
            fwrite(line, 1, (size_t)(name - line) - strlen(VAR_PREFIX), out);
            fwrite(name, 1, (size_t)(field - name), out);
            fprintf(out, "%u%s", pointees[p].value, after_type);
        } else {
            char *decl = line + strspn(line, " \t");
            if (!strncmp(decl, "#dbg_declare(", 13)) {
                char *var = strstr(decl, ", !");
                if (var && sscanf(var, ", !%u", &id) == 1 && hmgeti(variables, id) >= 0) {
                    char *expr = strstr(var, "!DIExpression()");
                    if (!expr) { ok = false; break; }
                    expr += strlen("!DIExpression(");
                    *expr = '\0';
                    fprintf(out, "%sDW_OP_deref)%s", line, expr + 1);
                    continue;
                }
            }
            fputs(line, out);
        }
    }
    ok = ok && !ferror(ir) && !ferror(out);
    hmfree(variables);
    hmfree(pointees);
    free(line);
    return ok;
}

char *iron_debug_var_ir(const char *const *cc, size_t cc_count, const char *source) {
    char raw[] = "/tmp/iron-debug-XXXXXX";
    int fd = mkstemp(raw);
    if (fd < 0) return NULL;
    close(fd);
    char **args = NULL;
    for (size_t i = 0; i < cc_count; i++) arrput(args, (char *)cc[i]);
    arrput(args, "-S");
    arrput(args, "-emit-llvm");
    arrput(args, "-Xclang");
    arrput(args, "-disable-llvm-passes");
    arrput(args, "-DIRON_VAR_LOCATION(name)=" VAR_PREFIX "##name");
    arrput(args, (char *)source);
    arrput(args, "-o");
    arrput(args, raw);
    arrput(args, NULL);
    int status = iron_toolchain_run(args);
    arrfree(args);
    FILE *ir = status == 0 ? fopen(raw, "r") : NULL;
    unlink(raw);
    if (!ir) return NULL;
    char result[] = "/tmp/iron-debug-XXXXXX.ll";
    fd = mkstemps(result, 3);
    FILE *out = fd < 0 ? NULL : fdopen(fd, "w");
    bool ok = out && write_locations(ir, out);
    if (out && fclose(out) != 0) ok = false;
    if (fd >= 0 && !out) close(fd);
    fclose(ir);
    char *path = ok ? strdup(result) : NULL;
    if (!path && fd >= 0) unlink(result);
    if (!path) fprintf(stderr, "error: could not emit var parameter debug locations\n");
    return path;
}
#endif
