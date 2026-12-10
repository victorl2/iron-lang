#ifndef IRON_CLI_ELIDE_FORCE_H
#define IRON_CLI_ELIDE_FORCE_H

/* The measurement switch of #1133 (analyzer/borrow_elide.h). Compiled
 * twice: into ironc, where it does nothing, and with IRON_ELIDE_MEASURE
 * into ironc_elide_measure, a compiler built for the benchmarks and the
 * differential oracle only, where IRON_ELIDE_FORCE=rules|all sets it. */
void iron_cli_elide_force_init(void);

#endif /* IRON_CLI_ELIDE_FORCE_H */
