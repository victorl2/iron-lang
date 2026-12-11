#include "pulse.h"

const PulseKey *alignedKey(void) {
    static const PulseKey key = {INT64_C(5000000000), 0.125};
    return &key;
}
PulseKey offsetKey(PulseKey key) {
    key.stream++;
    key.weight += 0.5;
    return key;
}
