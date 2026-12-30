# The two power tables go in src/runtime/iron_ryu.h and the remaining
# JSON writer tables in src/stdlib/iron_json_ryu.h, inside their guards.
# The table for reading decimals is the runtime's:
# scripts/gen_pow5_table.py. Ryu double tables: POW5_INV_SPLIT[q] = floor(2^(len(5^q)-1+125) / 5^q) + 1,
# POW5_SPLIT[i] = top 125 bits of 5^i. Each as two uint64 words (low, high).
POW5_INV_BITCOUNT = 125
POW5_BITCOUNT = 125
def words(v):
    return (v & ((1 << 64) - 1), v >> 64)
out = []
out.append("static const uint64_t ryu_pow5_inv_split[342][2] = {")
for q in range(342):
    p = 5 ** q
    j = p.bit_length() - 1 + POW5_INV_BITCOUNT
    v = (1 << j) // p + 1
    assert v.bit_length() <= 128
    lo, hi = words(v)
    out.append("    { 0x%016xULL, 0x%016xULL }," % (lo, hi))
out.append("};")
out.append("static const uint64_t ryu_pow5_split[326][2] = {")
for i in range(326):
    p = 5 ** i
    n = p.bit_length()
    v = p >> (n - POW5_BITCOUNT) if n > POW5_BITCOUNT else p << (POW5_BITCOUNT - n)
    lo, hi = words(v)
    out.append("    { 0x%016xULL, 0x%016xULL }," % (lo, hi))
out.append("};")
print("\n".join(out))

# The normalized binary64 significand has exponent raw - 1075. Store the
# power table index and the residual shift together for the interval writer.
writer_scale = []
for raw in range(2048):
    e = raw - 1075
    q = -((e * 315653) >> 20)
    h = e + ((q * 217707) >> 16)
    assert 0 <= h <= 3
    writer_scale.append(((q + 342) << 2 | h) if q <= 308 else 0)
print("static const uint16_t json_writer_scale[2048] = {")
for start in range(0, len(writer_scale), 16):
    print("    " + ", ".join(map(str, writer_scale[start:start+16])) + ",")
print("};")

# Each word packs the ASCII digits of a four-digit group, most significant
# digit in the low byte. The writer byte-swaps before storing on big endian.
digits4 = [int.from_bytes(f"{group:04d}".encode("ascii"), "little") for group in range(10000)]
print("static const uint32_t json_digits4[10000] = {")
for start in range(0, len(digits4), 8):
    print("    " + ", ".join(f"0x{word:08x}" for word in digits4[start:start+8]) + ",")
print("};")

# Scaling to twelve digits fits three four-digit groups, with one carry
# digit when a binary exponent bucket crosses a power of ten. Restrict
# this table to exact powers and shifts expressible in a single word.
intervals = {}
for raw in range(1, 2047):
    e = raw - 1023
    decade = len(str(1 << e)) - 1 if e >= 0 else -len(str(1 << -e))
    decimal = 11 - decade
    shift = 52 - e - decimal
    if 0 <= decimal <= 22 and 1 <= shift < 64:
        power = 5 ** decimal
        assert power < 1 << shift
        intervals[raw] = (power, (1 << shift) - 1, shift, decimal)
print("#define JSON_FIRST_SHORT_EXPONENT %du" % min(intervals))
print("static const struct { uint64_t power, mask; int shift, decimal; } json_short_intervals[] = {")
for raw in range(min(intervals), max(intervals) + 1):
    print("    { %dULL, 0x%xULL, %d, %d }," % intervals[raw])
print("};")
