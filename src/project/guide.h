#ifndef IRON_PROJECT_GUIDE_H
#define IRON_PROJECT_GUIDE_H

/* The documentation installed with the compiler (scripts/build_docs.py). */

/* A file of the documentation, whole, or NULL when it is not there.
 * `relative` uses `/`. The caller frees it. */
char *iron_docs_read(const char *relative);

int cmd_guide(int argc, char **argv);
int cmd_explain(int argc, char **argv);

#endif /* IRON_PROJECT_GUIDE_H */
