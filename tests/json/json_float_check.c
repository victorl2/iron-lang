/* json_float_check.c -- the json module's float formatter (in
 * iron_json.c) against a brute-force shortest round-trip search, over random
 * bit patterns, decimal-looking values and subnormals; and its number
 * parser (exact fast path, Eisel-Lemire, strtod) against strtod on random
 * decimal strings and on the shortest forms of random doubles.
 * usage: json_float_check [count] [seed] */
#include "stdlib/iron_json.c"
#include <time.h>
/* Brute-force reference: the first precision whose correctly rounded form
 * reads back (the correctly rounded form is the closest of its length). */
static int json_shortest_slow(double v, char *digits, int *exp, int *neg) {
    char sci[40];
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(sci, sizeof(sci), "%.*e", prec - 1, v);
        if (prec == 17 || strtod(sci, NULL) == v) break;
    }
    const char *c = sci;
    *neg = (*c == '-');
    if (*neg) c++;
    int n = 0;
    for (; *c && *c != 'e'; c++) {
        if (*c >= '0' && *c <= '9') digits[n++] = *c;
    }
    *exp = (*c == 'e') ? atoi(c + 1) : 0;
    while (n > 1 && digits[n - 1] == '0') n--;
    digits[n] = '\0';
    return n;
}
static uint64_t rng = 88172645463325252ULL;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
/* Parse `text` as one JSON number with the scanner; returns the double
 * (an integer result is converted) or NAN when it was rejected. */
static double scan_number(const char *text) {
    JsonScan j;
    memset(&j, 0, sizeof j);
    j.p = (const unsigned char *)text;
    j.len = strlen(text);
    j.max_depth = 8;
    double d = NAN;
    if (js_number(&j, NULL) && j.pos == j.len) {
        if (j.ops[0] == IRON_JSON_OP_INT) d = (double)j.ops[1];
        else d = j.fl[0];
    }
    iron_mem_free(j.ops);
    iron_mem_free(j.fl);
    return d;
}

static long check_parse(long n) {
    long bad = 0;
    char buf[64];
    for (long i = 0; i < n; i++) {
        int mode = (int)(i % 3);
        if (mode == 0) {
            /* Random digits, a fraction and an exponent: hits Eisel-Lemire. */
            int nd = 1 + (int)(next() % 19), fd = (int)(next() % 20);
            char *o = buf;
            if (next() & 1) *o++ = '-';
            *o++ = (char)('1' + next() % 9);
            for (int k = 1; k < nd; k++) *o++ = (char)('0' + next() % 10);
            if (fd) { *o++ = '.'; for (int k = 0; k < fd; k++) *o++ = (char)('0' + next() % 10); }
            o += snprintf(o, (size_t)(buf + sizeof buf - o), "e%d", (int)(next() % 640) - 340);
            *o = 0;
        } else {
            uint64_t b = next();
            double v;
            memcpy(&v, &b, 8);
            if (!isfinite(v)) continue;
            snprintf(buf, sizeof buf, mode == 1 ? "%.17g" : "%.16g", v);
            if (!strchr(buf, '.') && !strchr(buf, 'e')) strncat(buf, ".0", sizeof buf - strlen(buf) - 1);
        }
        double want = strtod(buf, NULL);
        if (!isfinite(want)) continue;          /* the scanner rejects these */
        double got = scan_number(buf);
        if (memcmp(&got, &want, 8) != 0 && !(got == 0 && want == 0 && signbit(got) == signbit(want))) {
            if (bad < 10) printf("PARSE MISMATCH %s strtod=%.17g scan=%.17g\n", buf, want, got);
            bad++;
        }
    }
    return bad;
}

int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 1000000;
    if (argc > 2) rng = strtoull(argv[2], NULL, 10);
    long bad = 0;
    for (long i = 0; i < n; i++) {
        double v; uint64_t b;
        int mode = (int)(i % 4);
        if (mode == 0) { b = next(); memcpy(&v, &b, 8); }
        else if (mode == 1) { v = (double)(int64_t)(next() % 2000000001) / 1000.0 * ((next() & 1) ? 1 : -1); }
        else if (mode == 2) { b = next() & 0x000FFFFFFFFFFFFFULL; memcpy(&v, &b, 8); } /* subnormals */
        else { v = (double)(next() % 1000000) * pow(10.0, (double)((int)(next() % 40) - 20)); }
        if (!isfinite(v) || v == 0.0) continue;
        char got[48], want[48], digits[32];
        int exponent, neg;
        int count = json_shortest_slow(v, digits, &exponent, &neg);
        char *out = want;
        if (neg) *out++ = '-';
        if (exponent < -7 || exponent >= 21) {
            *out++ = digits[0];
            if (count > 1) {
                *out++ = '.';
                memcpy(out, digits + 1, (size_t)count - 1);
                out += count - 1;
            }
            snprintf(out, (size_t)(want + sizeof want - out), "e%+d", exponent);
        } else if (exponent < 0) {
            *out++ = '0';
            *out++ = '.';
            for (int j = -1; j > exponent; j--) *out++ = '0';
            strcpy(out, digits);
        } else {
            for (int j = 0; j <= exponent; j++) *out++ = j < count ? digits[j] : '0';
            *out++ = '.';
            strcpy(out, count > exponent + 1 ? digits + exponent + 1 : "0");
        }
        size_t length = json_fmt_float(v, got);
        got[length] = 0;
        if (strcmp(got, want) != 0) {
            if (bad < 10) printf("MISMATCH %.17g got=%s expected=%s\n", v, got, want);
            bad++;
        }
        memcpy(&b, &v, sizeof b);
        int decimal;
        uint64_t coarse = compact_short_decimal(b, &decimal);
        if (coarse) {
            length = compact_write_short(got, coarse, decimal, b >> 63);
            got[length] = 0;
            if (strcmp(got, want) != 0) {
                if (bad < 10) printf("SHORT MISMATCH %.17g got=%s expected=%s\n", v, got, want);
                bad++;
            }
        }
    }
    printf("format: checked %ld, mismatches %ld\n", n, bad);
    long pbad = check_parse(n);
    printf("parse: checked %ld, mismatches %ld\n", n, pbad);
    return bad != 0 || pbad != 0;
}
