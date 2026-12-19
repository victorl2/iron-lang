#include "pulse.h"
/* The prototypes of layout.iron's extern funcs, and the assertion that
 * PulseKey has the layout of the Iron object of that name (#2448). */
#include "layout_extern.h"

PulseKey *alignedKey(void) {
    static PulseKey key = {INT64_C(5000000000), 0.125};
    return &key;
}
PulseKey offsetKey(PulseKey key) {
    key.stream++;
    key.weight += 0.5;
    return key;
}
