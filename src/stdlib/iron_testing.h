#ifndef IRON_TESTING_H
#define IRON_TESTING_H

/* iron_testing.h: the generated input of `test` blocks, behind
 * src/stdlib/testing.iron (#3262).
 *
 * A case is a sequence of choices. The test runner (src/cli/test_runner.c)
 * says which case a test process runs, through the environment, read at
 * the first draw:
 *
 *   IRON_TEST_INPUT   seed:<hex>   the choices come from this seed; seed 0
 *                                  is the simplest input, every choice 0
 *                     tape:<path>  the choices are those of the file; after
 *                                  its end every choice is 0
 *                     unset        seed:0
 *   IRON_TEST_RECORD  a file that gets every choice as it is made. It is
 *                     created by the first draw: that is how the runner
 *                     knows that a test takes generated input.
 *   IRON_TEST_NOTES   a file that gets the values drawn, one per line
 *   IRON_TEST_NO_DUMP set while a failing case is made smaller: no core
 *                     dumps for the many failures on the way
 *
 * And for `iron test --allocations` (#3270):
 *
 *   IRON_TEST_ALLOCATIONS  the file a build with the counters writes its
 *                          report to when the test ends
 *   IRON_TEST_TIMES        the file a build without them writes the time of
 *                          each region to
 *   IRON_TEST_WARMUP       passes of a region that do not count (1)
 *   IRON_TEST_SOURCES      the directory the program's file names start
 *                          from, to show a line; unset: the current one
 *
 * The files of a case hold choices as 8 bytes each, least significant first.
 *
 * Not included by generated C: the compiler emits its own prototypes for
 * the stubs. */

#include <stdbool.h>
#include <stdint.h>
#include "runtime/iron_runtime.h"

/* A test that draws more than this many choices in one case stops. */
#define IRON_TESTING_MAX_CHOICES (1u << 20)

bool        Iron_testingnative_flag(void);
int64_t     Iron_testingnative_int_in(int64_t min, int64_t max);
double      Iron_testingnative_float_in(double min, double max);
Iron_String Iron_testingnative_text(int64_t min_len, int64_t max_len);
Iron_String Iron_testingnative_bytes(int64_t min_len, int64_t max_len);
int64_t     Iron_testingnative_list_begin(int64_t min_len, int64_t max_len);
bool        Iron_testingnative_list_more(int64_t count, int64_t goal, int64_t min_len, int64_t max_len);
void        Iron_testingnative_list_end(void);
int64_t     Iron_testingnative_pick_begin(int64_t count);
void        Iron_testingnative_region_begin(Iron_String name);
void        Iron_testingnative_region_end(Iron_String name);

#endif /* IRON_TESTING_H */
