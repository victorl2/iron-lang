/*
 * iron guide, iron explain — print the documentation installed with this
 * version (#3247). scripts/build_docs.py makes the files; they are Markdown,
 * and are printed as they are: no colour and no pager, so the output is the
 * same in a terminal, in a pipe and in a tool that captures it.
 */

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cli/version.h"
#include "project/guide.h"
#include "project/iron_project.h"

/* ── Finding the directory ──────────────────────────────────────────────── */

static char *path_join(const char *dir, const char *rest) {
    size_t n = strlen(dir) + strlen(rest) + 2;
    char *out = (char *)malloc(n);
    if (out) snprintf(out, n, "%s/%s", dir, rest);
    return out;
}

/* dir/rest when it holds the documentation, else NULL. */
static char *docs_candidate(const char *dir, const char *rest) {
    char *docs = path_join(dir, rest);
    char *probe = docs ? path_join(docs, "VERSION") : NULL;
    struct stat st;
    bool found = probe && stat(probe, &st) == 0;
    free(probe);
    if (found) return docs;
    free(docs);
    return NULL;
}

/* Cut the last component of a path. Returns false when there is none. */
static bool parent_dir(char *path) {
    char *cut = strrchr(path, '/');
#ifdef _WIN32
    char *back = strrchr(path, '\\');
    if (!cut || (back && back > cut)) cut = back;
#endif
    if (!cut) return false;
    *cut = '\0';
    return true;
}

/* $IRON_LIB_DIR/docs, then <prefix>/lib/docs beside <prefix>/bin/iron, then
 * docs/ beside the binary (a build tree). NULL when none exists. */
static char *docs_dir(void) {
    const char *lib = getenv("IRON_LIB_DIR");
    if (lib && *lib) {
        char *docs = docs_candidate(lib, "docs");
        if (docs) return docs;
    }
    char bin[4096];
    if (iron_self_path(bin, sizeof(bin)) != 0 || !parent_dir(bin)) return NULL;
    char prefix[4096];
    snprintf(prefix, sizeof(prefix), "%s", bin);
    char *docs = parent_dir(prefix) ? docs_candidate(prefix, "lib/docs") : NULL;
    return docs ? docs : docs_candidate(bin, "docs");
}

char *iron_docs_read(const char *relative) {
    char *dir = docs_dir();
    char *path = dir ? path_join(dir, relative) : NULL;
    free(dir);
    FILE *f = path ? fopen(path, "rb") : NULL;
    free(path);
    if (!f) return NULL;
    char *text = NULL;
    size_t len = 0, cap = 0;
    for (;;) {
        if (cap - len < 65536) {
            cap = cap ? cap * 2 : 131072;
            char *grown = (char *)realloc(text, cap);
            if (!grown) break;
            text = grown;
        }
        size_t got = fread(text + len, 1, cap - len - 1, f);
        if (got == 0) {
            bool ok = ferror(f) == 0;
            fclose(f);
            if (!ok) { free(text); return NULL; }
            text[len] = '\0';
            return text;
        }
        len += got;
    }
    fclose(f);
    free(text);
    return NULL;
}

/* Say what is wrong with the installation, once, before anything is printed.
 * Returns false when there is nothing to print. */
static bool docs_present(void) {
    char *version = iron_docs_read("VERSION");
    if (!version) {
        fprintf(stderr,
                "error: the documentation of Iron %s is not installed: no lib/docs beside bin/,\n"
                "and no docs/ beside this binary. Install Iron again, or read it at\n"
                "https://ironlang.dev/docs/.\n",
                IRON_VERSION_STRING);
        return false;
    }
    version[strcspn(version, "\r\n")] = '\0';
    if (strcmp(version, IRON_VERSION_STRING) != 0)
        fprintf(stderr, "warning: this is iron %s, and its documentation is that of %s: install Iron again\n",
                IRON_VERSION_STRING, version);
    free(version);
    return true;
}

/* ── Tables: one row per line, fields separated by tabs ─────────────────── */

#define TABLE_FIELDS 5

typedef struct {
    char *next;
    char *field[TABLE_FIELDS];
} TableRow;

static bool table_next(TableRow *row) {
    if (!row->next || !*row->next) return false;
    char *line = row->next;
    char *end = strchr(line, '\n');
    if (end) *end = '\0';
    row->next = end ? end + 1 : NULL;
    static char none[] = "";
    for (int i = 0; i < TABLE_FIELDS; i++) {
        row->field[i] = line ? line : none;
        char *tab = line ? strchr(line, '\t') : NULL;
        if (tab) *tab = '\0';
        line = tab ? tab + 1 : NULL;
    }
    return true;
}

/* Is `word` one of the comma-separated `list`? */
static bool in_list(const char *list, const char *word) {
    size_t n = strlen(word);
    while (*list) {
        size_t len = strcspn(list, ",");
        if (len == n && memcmp(list, word, n) == 0) return true;
        list += len;
        if (*list == ',') list++;
    }
    return false;
}

static int print_file(const char *relative) {
    char *text = iron_docs_read(relative);
    if (!text) {
        fprintf(stderr, "error: %s is missing from the documentation: install Iron again\n", relative);
        return 1;
    }
    fputs(text, stdout);
    free(text);
    return 0;
}

/* ── iron guide ─────────────────────────────────────────────────────────── */

static int print_overview(void) {
    printf("Iron %s: a statically typed native language that compiles to C.\n"
           "\n"
           "  iron init NAME       make a project: NAME/iron.toml, NAME/src/main.iron\n"
           "  iron run             build it and run it (iron run FILE.iron for one file)\n"
           "  iron build           build it: the program is in target/\n"
           "  iron check           report errors without building\n"
           "  iron test            run its `test \"name\" { }` blocks\n"
           "\n"
           "  iron guide TOPIC     print one of the topics below (start with language, then traps)\n"
           "  iron guide std       list the standard library; iron guide std io prints a module\n"
           "  iron explain E0377   what a diagnostic means and how to fix it\n"
           "  iron guide --path    the directory of these files\n"
           "\n"
           "Topics, one page each:\n",
           IRON_VERSION_STRING);
    char *table = iron_docs_read("topics.tsv");
    if (!table) return print_file("topics.tsv");
    TableRow row = { table, {0} };
    bool longer = false;
    while (table_next(&row)) {
        if (!longer && strcmp(row.field[4], "long") == 0) {
            longer = true;
            printf("\nIn full:\n");
        }
        printf("  %-23s  %s\n", row.field[0], row.field[3]);
    }
    free(table);
    return 0;
}

static int print_std_list(void) {
    char *table = iron_docs_read("std.tsv");
    if (!table) return print_file("std.tsv");
    printf("The standard library of Iron %s. iron guide std MODULE prints the declarations.\n\n",
           IRON_VERSION_STRING);
    TableRow row = { table, {0} };
    while (table_next(&row)) printf("  %-13s  %-17s  %s\n", row.field[0], row.field[1], row.field[2]);
    free(table);
    return 0;
}

static int print_std_module(const char *name) {
    char *table = iron_docs_read("std.tsv");
    if (!table) return print_file("std.tsv");
    TableRow row = { table, {0} };
    bool found = false;
    while (!found && table_next(&row)) found = strcmp(row.field[0], name) == 0;
    free(table);
    if (!found) {
        fprintf(stderr, "error: the standard library has no module '%s'\n"
                        "Run 'iron guide std' to see the modules.\n", name);
        return 1;
    }
    char relative[256];
    snprintf(relative, sizeof(relative), "std/%s.md", name);
    return print_file(relative);
}

/* A section of the manual by its number: `6.7`, or `6.7.` as a text writes it. */
static int print_manual_section(const char *number) {
    size_t n = strlen(number);
    if (n > 0 && number[n - 1] == '.') n--;
    bool valid = n > 0 && n < 32;
    for (size_t i = 0; valid && i < n; i++)
        valid = isdigit((unsigned char)number[i]) != 0 || (number[i] == '.' && i > 0);
    char relative[64];
    snprintf(relative, sizeof(relative), "manual/%.*s.md", valid ? (int)n : 0, number);
    char *text = valid ? iron_docs_read(relative) : NULL;
    if (!text) {
        fprintf(stderr, "error: the manual has no section '%s'\n"
                        "Run 'iron guide manual' to see the sections.\n", number);
        return 1;
    }
    fputs(text, stdout);
    free(text);
    return 0;
}

static int print_topic(const char *name) {
    char *table = iron_docs_read("topics.tsv");
    if (!table) return print_file("topics.tsv");
    TableRow row = { table, {0} };
    int ret = -1;
    while (ret < 0 && table_next(&row))
        if (strcmp(row.field[0], name) == 0 || in_list(row.field[2], name)) ret = print_file(row.field[1]);
    free(table);
    if (ret >= 0) return ret;
    fprintf(stderr, "error: the guide has no topic '%s'\nRun 'iron guide' to see the topics.\n", name);
    return 1;
}

int cmd_guide(int argc, char **argv) {
    const char *words[2] = { NULL, NULL };
    int count = 0;
    bool path = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--path") == 0) {
            path = true;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "error: unknown flag '%s' for 'iron guide'\n", argv[i]);
            return 1;
        } else if (count == 2) {
            count++;
            break;
        } else {
            words[count++] = argv[i];
        }
    }
    bool std = count > 0 && strcmp(words[0], "std") == 0;
    bool manual = count > 0 && strcmp(words[0], "manual") == 0;
    if (count > (std || manual ? 2 : 1) || (path && count > 0)) {
        fprintf(stderr, "usage: iron guide [TOPIC]\n"
                        "       iron guide std [MODULE]\n"
                        "       iron guide manual [SECTION]\n"
                        "       iron guide --path\n");
        return 1;
    }
    if (!docs_present()) return 1;
    if (path) {
        char *dir = docs_dir();
        printf("%s\n", dir ? dir : "");
        free(dir);
        return 0;
    }
    if (count == 0) return print_overview();
    if (std) return count == 1 ? print_std_list() : print_std_module(words[1]);
    if (manual && count == 2) return print_manual_section(words[1]);
    return print_topic(words[0]);
}

/* ── iron explain ───────────────────────────────────────────────────────── */

int cmd_explain(int argc, char **argv) {
    if (argc != 3 || argv[2][0] == '-') {
        fprintf(stderr, "usage: iron explain CODE    (iron explain E0377)\n");
        return 1;
    }
    /* E0377, e377 and 377 are the same code: a number is never both an
     * error's and a warning's. */
    const char *digits = argv[2];
    if (strchr("EeWw", *digits)) digits++;
    size_t n = strlen(digits);
    bool valid = n > 0 && n <= 4;
    for (size_t i = 0; valid && i < n; i++) valid = isdigit((unsigned char)digits[i]) != 0;
    if (!valid) {
        fprintf(stderr, "error: '%s' is not a diagnostic code: they are written E0377 or W0601\n", argv[2]);
        return 1;
    }
    if (!docs_present()) return 1;
    static const char letters[] = { 'E', 'W' };
    for (int i = 0; i < 2; i++) {
        char relative[64];
        snprintf(relative, sizeof(relative), "diagnostics/%c%04d.md", letters[i], atoi(digits));
        char *text = iron_docs_read(relative);
        if (!text) continue;
        fputs(text, stdout);
        free(text);
        return 0;
    }
    fprintf(stderr, "error: Iron %s has no diagnostic %s\n", IRON_VERSION_STRING, argv[2]);
    return 1;
}
