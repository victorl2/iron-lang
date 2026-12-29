/* stream_check.c -- the UTF-8 check of the stream reader (js_utf8 in
 * iron_json_stream.h, a vector one where the machine has it) against the
 * runtime's, for every pair of bytes from 0x70 on with every kind of third and fourth
 * byte behind it, at the places where a sequence crosses a block. */
#include "stdlib/iron_json.c"

int main(void) {
    static const uint8_t kinds[] = {0x7F, 0x80, 0x8F, 0x90, 0x9F, 0xA0, 0xBF, 0xE1};
    static const size_t places[] = {0, 12, 13, 14, 15};
    uint8_t text[64];
    long checked = 0, valid = 0;
    memset(text, 'a', sizeof text);
    for (size_t at = 0; at < sizeof places / sizeof *places; at++) {
        uint8_t *q = text + places[at];
        for (unsigned pair = 0x7000; pair < 65536; pair++) {
            q[0] = (uint8_t)(pair >> 8);
            q[1] = (uint8_t)pair;
            for (size_t c = 0; c < sizeof kinds; c++) {
                for (size_t d = 0; d < sizeof kinds; d++) {
                    q[2] = kinds[c];
                    q[3] = kinds[d];
                    for (size_t more = 0; more < 2; more++) {
                        /* Ending inside the four bytes or with them, and after. */
                        size_t n = places[at] + (more ? 21 : 1 + (c + d) % 4);
                        bool want = iron_bytes_valid_utf8((Iron_View_uint8_t){text, (int64_t)n});
                        if (js_utf8(text, 0, n) != want) {
                            printf("FAIL %02x %02x %02x %02x at %zu of %zu: want %d\n", q[0], q[1], q[2], q[3],
                                   places[at], n, want);
                            return 1;
                        }
                        checked++;
                        valid += want;
                    }
                }
            }
        }
        memset(q, 'a', 4);
    }
    printf("utf-8: %ld texts agree, %ld of them valid\n", checked, valid);
    return 0;
}
