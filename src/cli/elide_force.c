#include "cli/elide_force.h"
#include "analyzer/borrow_elide.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void iron_cli_elide_force_init(void) {
#ifdef IRON_ELIDE_MEASURE
    const char *v = getenv("IRON_ELIDE_FORCE");
    if (!v || !*v || strcmp(v, "none") == 0) return;
    if (strcmp(v, "rules") == 0) {
        iron_elide_set_force(IRON_ELIDE_FORCE_RULES);
    } else if (strcmp(v, "all") == 0) {
        iron_elide_set_force(IRON_ELIDE_FORCE_ALL);
    } else {
        fprintf(stderr, "error: IRON_ELIDE_FORCE takes none, rules or all, not '%s'\n", v);
        exit(2);
    }
#endif
}
