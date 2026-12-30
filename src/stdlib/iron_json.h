#ifndef IRON_JSON_H
#define IRON_JSON_H

/* iron_json.h -- native half of the `json` module (src/stdlib/json.iron).
 *
 * The eager Iron parser constructs the public mutable DOM using the owned
 * container and string primitives below. The strict tape scanner supplies
 * diagnostics and handles deeper input. The streaming writer owns a growable
 * byte buffer. Compact whole-tree writing borrows the generated DOM types. */

#include <stdint.h>
#include <stdbool.h>
#include "runtime/iron_runtime.h"
#include "iron_json_dom.generated.h"

/* Tape opcodes. An OP_INT word is followed by the value word; OP_FLOAT,
 * OP_STR and OP_KEY take the next element of `floats` / `strs`. */
enum {
    IRON_JSON_OP_NULL  = 0,
    IRON_JSON_OP_FALSE = 1,
    IRON_JSON_OP_TRUE  = 2,
    IRON_JSON_OP_INT   = 3,
    IRON_JSON_OP_FLOAT = 4,
    IRON_JSON_OP_STR   = 5,
    IRON_JSON_OP_ARR   = 6,
    IRON_JSON_OP_OBJ   = 7,
    IRON_JSON_OP_END   = 8,
    IRON_JSON_OP_KEY   = 9
};

/* Why a scan failed: one kind per variant of `enum JsonError` in
 * src/stdlib/json.iron, which builds the variant from the tape. */
enum Iron_JsonFailure {
    IRON_JSON_FAIL_NONE       = 0,
    IRON_JSON_FAIL_EXPECTED   = 1, /* what: the expectation; found: the byte, -1 at the end */
    IRON_JSON_FAIL_SYNTAX     = 2, /* what: the name of the grammar error */
    IRON_JSON_FAIL_TOO_DEEP   = 3, /* limit: the depth limit applied */
    IRON_JSON_FAIL_TOO_LARGE  = 4, /* size: the input's bytes; limit: max_bytes */
    IRON_JSON_FAIL_BAD_UTF8   = 5,
    IRON_JSON_FAIL_BAD_STRING = 6, /* what: the name of the string error */
    IRON_JSON_FAIL_BAD_NUMBER = 7  /* what: the name of the number error */
};

/* Must match `object JsonTape` in src/stdlib/json.iron field for field. */
typedef struct Iron_JsonTape {
    Iron_List_int64_t ops;
    Iron_List_double floats;
    Iron_List_Iron_String strs;
    int64_t error;      /* an Iron_JsonFailure; 0 when the scan succeeded */
    Iron_String what;
    int64_t found;
    int64_t limit;
    int64_t size;
    int64_t line;
    int64_t column;
    int64_t offset;
} Iron_JsonTape;

/* Must match `object JsonReader` in src/stdlib/json.iron field for field. */
typedef struct Iron_JsonReader {
    Iron_String text;    /* a checked document */
    int64_t pos;         /* the first byte of the next token */
    uint64_t containers; /* a bit per open container, the innermost lowest: 1 is an object */
    int64_t end;         /* where the text of the next token ends when it is a number */
    int64_t known;       /* how many of those bits are true, up to 64 */
    int64_t next;        /* what the next token is, as a tape opcode */
    int64_t number;      /* the next token when it is one: an Int, or the bits of a Float */
    int64_t gap;         /* the whitespace after the last comma that had some, for the steps in Iron */
    Iron_String decoded;       /* what the last lent read decoded */
} Iron_JsonReader;

/* Must match `object JsonStream` in src/stdlib/json.iron field for field, up
 * to the errors of Json.decode, which only Iron reads. */
typedef struct Iron_JsonStream {
    Iron_JsonReader r;         /* `known` is the depth, `number` and `end` of every token */
    Iron_List_uint64_t outer;  /* the open containers beyond the 64 of `containers` */
    int64_t max_depth;
    int64_t max_bytes;
    int64_t state;             /* 0 reading, 1 an error was found, 2 finished */
    Iron_List_uint8_t scratch; /* for the steps in Iron */
} Iron_JsonStream;

/* `String?`, `Int?`, `Float?` and `Bool?` as the compiler lays them out. */
typedef struct { Iron_String value; bool has_value; } Iron_JsonMaybeText;
typedef struct { int64_t value; bool has_value; } Iron_JsonMaybeInt;
typedef struct { double value; bool has_value; } Iron_JsonMaybeFloat;
typedef struct { bool value; bool has_value; } Iron_JsonMaybeBool;

/* The deepest nesting any parse accepts, whatever limit is asked for.
 * Dropping a Json tree recurses once per level (about 80 bytes of stack
 * each); 4096 levels stay far inside the smallest stack an Iron program
 * runs on (the 1 MiB main thread on Windows). */
#define IRON_JSON_MAX_DEPTH 4096

/* Parse `text` (strict RFC 8259). On failure `error` is an Iron_JsonFailure,
 * the lists are empty, `what`, `found`, `limit` and `size` hold what that
 * kind keeps, and line/column (1-based, column in characters) and offset
 * (0-based byte) locate the problem. */
Iron_JsonTape Iron_jsonnative_scan(Iron_String text, int64_t max_depth, int64_t max_bytes);

/* The steps of a JsonReader (iron_json_reader.h). One that asks for
 * another type than the next value has goes past the value. */
void Iron_jsonnative_reader_start(Iron_JsonReader *r);
bool Iron_jsonnative_reader_begin_object(Iron_JsonReader *r);
bool Iron_jsonnative_reader_begin_array(Iron_JsonReader *r);
bool Iron_jsonnative_reader_next_item(Iron_JsonReader *r);
Iron_JsonMaybeText Iron_jsonnative_reader_next_key(Iron_JsonReader *r);
Iron_JsonMaybeText Iron_jsonnative_reader_string(Iron_JsonReader *r);
Iron_JsonMaybeInt Iron_jsonnative_reader_int(Iron_JsonReader *r);
Iron_JsonMaybeFloat Iron_jsonnative_reader_float(Iron_JsonReader *r);
Iron_JsonMaybeBool Iron_jsonnative_reader_bool(Iron_JsonReader *r);
Iron_String Iron_jsonnative_reader_string_or(Iron_JsonReader *r, Iron_String fallback);
int64_t Iron_jsonnative_reader_int_or(Iron_JsonReader *r, int64_t fallback);
double Iron_jsonnative_reader_float_or(Iron_JsonReader *r, double fallback);
bool Iron_jsonnative_reader_bool_or(Iron_JsonReader *r, bool fallback);
void Iron_jsonnative_reader_skip(Iron_JsonReader *r);
Iron_View_uint8_t Iron_jsonnative_reader_key_bytes(Iron_JsonReader *r);
Iron_View_uint8_t Iron_jsonnative_reader_string_bytes(Iron_JsonReader *r);

/* The same steps of a JsonStream (iron_json_stream.h), which check what they
 * pass. */
void Iron_jsonnative_stream_start(Iron_JsonStream *s);
bool Iron_jsonnative_stream_begin_object(Iron_JsonStream *s);
bool Iron_jsonnative_stream_begin_array(Iron_JsonStream *s);
bool Iron_jsonnative_stream_next_item(Iron_JsonStream *s);
Iron_JsonMaybeText Iron_jsonnative_stream_next_key(Iron_JsonStream *s);
Iron_JsonMaybeText Iron_jsonnative_stream_string(Iron_JsonStream *s);
Iron_JsonMaybeInt Iron_jsonnative_stream_int(Iron_JsonStream *s);
Iron_JsonMaybeFloat Iron_jsonnative_stream_float(Iron_JsonStream *s);
Iron_JsonMaybeBool Iron_jsonnative_stream_bool(Iron_JsonStream *s);
Iron_String Iron_jsonnative_stream_string_or(Iron_JsonStream *s, Iron_String fallback);
int64_t Iron_jsonnative_stream_int_or(Iron_JsonStream *s, int64_t fallback);
double Iron_jsonnative_stream_float_or(Iron_JsonStream *s, double fallback);
bool Iron_jsonnative_stream_bool_or(Iron_JsonStream *s, bool fallback);
void Iron_jsonnative_stream_skip(Iron_JsonStream *s);
Iron_View_uint8_t Iron_jsonnative_stream_key_bytes(Iron_JsonStream *s);
Iron_View_uint8_t Iron_jsonnative_stream_string_bytes(Iron_JsonStream *s);
int64_t Iron_jsonnative_stream_value_end(Iron_JsonStream *s);
bool Iron_jsonnative_stream_finish(Iron_JsonStream *s);

int64_t Iron_jsonnative_escape_scalar(Iron_View_uint8_t data, int64_t slash, int64_t limit, int64_t *next);
int64_t Iron_jsonnative_hex_quad(Iron_View_uint8_t data, int64_t at);
int64_t Iron_jsonnative_utf8_width(Iron_View_uint8_t data, int64_t position, int64_t limit);

/* SIMD structural mask for one 64-byte block; state carries across blocks. */
uint64_t Iron_jsonnative_marks(Iron_View_uint8_t data, int64_t base, uint64_t *escape,
                               uint64_t *string_mask, uint64_t *atom);
uint64_t Iron_jsonnative_string_marks(Iron_View_uint8_t data, int64_t base, uint64_t *escape,
                                      uint64_t *string_mask, uint64_t *atom,
                                      uint64_t *special, uint64_t *special_quotes);

/* Copy a borrowed byte span (optionally checking for plain ASCII), or
 * decode one complete quoted JSON token using the strict string scanner. */
Iron_String Iron_jsonnative_ascii_string(Iron_View_uint8_t bytes);
Iron_String Iron_jsonnative_copy_string(Iron_View_uint8_t bytes);
/* The text of a checked string; `plain` when it had no escape. */
Iron_String Iron_jsonnative_checked_string(Iron_View_uint8_t bytes, bool plain);
Iron_String Iron_jsonnative_decoded_string(Iron_View_uint8_t bytes, bool *ok);
Iron_String Iron_jsonnative_read_string(Iron_View_uint8_t bytes, int64_t *position, bool *ok, Iron_Optional_Iron_JsonBuildContext_ handle);
Iron_Json Iron_jsonnative_read_string_value(Iron_View_uint8_t bytes, int64_t *position, bool *ok, Iron_Optional_Iron_JsonBuildContext_ handle);

/* Correctly rounded binary64 bits for an exact, nonzero significand of
 * at most 19 digits. Zero requests the general decimal conversion path. */
uint64_t Iron_jsonnative_decimal_bits(uint64_t significand, int64_t exponent, bool negative);
/* Full conversion after the caller has checked the JSON number grammar. */
uint64_t Iron_jsonnative_slow_decimal_bits(Iron_View_uint8_t token);
uint64_t Iron_jsonnative_begin_numbers(void);
void Iron_jsonnative_end_numbers(uint64_t saved);

/* `s` encoded as a JSON string literal, quotes included. */
Iron_String Iron_jsonnative_quote(Iron_String s);

/* Shortest round-trip text of a float as a JSON number ("1.0", "0.1",
 * "1e+300"); non-finite values give "null". */
Iron_String Iron_jsonnative_format_float(double f);

/* ── Writer ───────────────────────────────────────────────────────────── */
/* Move owned lists into containers with stack-bounded child finalization. */
Iron_Json Iron_jsonnative_small_object(bool two, Iron_String *k1, Iron_Json *v1, Iron_String *k2, Iron_Json *v2);
void Iron_jsonnative_prepare_members(Iron_List_Iron_String *keys, Iron_List_Iron_Json *values);
Iron_JsonObject *Iron_jsonnative_take_object(Iron_List_Iron_String *keys, Iron_List_Iron_Json *values,
                                            int64_t count, bool more);
Iron_Json Iron_jsonnative_number_pair(int64_t k1, uint64_t a, int64_t k2, uint64_t b);
bool Iron_jsonnative_push_digits(Iron_View_uint8_t bytes, int64_t start, int64_t width, int64_t stride, int64_t count, Iron_List_Iron_Json *out);
void Iron_jsonnative_push_number(Iron_List_Iron_Json *out, int64_t kind, uint64_t bits);
/* Append consecutive decimal rows from start and return the next byte.
 * A consumed closing bracket completes the enclosing array. */
int64_t Iron_jsonnative_decimal_rows(Iron_Optional_Iron_JsonBuildContext_ state, Iron_View_uint8_t data, int64_t start, Iron_List_Iron_Json *out, bool *closed);
void Iron_jsonnative_push_pair(Iron_Optional_Iron_JsonBuildContext_ state, Iron_List_Iron_Json *out, int64_t k1, uint64_t a, int64_t k2, uint64_t b);
void Iron_jsonnative_reserve_numeric(Iron_Optional_Iron_JsonBuildContext_ state, Iron_View_uint8_t bytes, int64_t start, Iron_List_Iron_Json *out);
Iron_Json Iron_jsonnative_pooled_pair(Iron_Optional_Iron_JsonBuildContext_ state, int64_t k1, uint64_t a, int64_t k2, uint64_t b);
Iron_JsonObject *Iron_jsonnative_pooled_object(Iron_Optional_Iron_JsonBuildContext_ state, Iron_List_Iron_String *keys,
                                              Iron_List_Iron_Json *values, int64_t count, bool more);
Iron_JsonBuildContext *Iron_jsonnative_builder(Iron_String input, bool batch_containers);
Iron_Json Iron_jsonnative_empty_array(Iron_Optional_Iron_JsonBuildContext_ state);
int64_t Iron_jsonnative_object_records(Iron_Optional_Iron_JsonBuildContext_ state, Iron_View_uint8_t bytes, int64_t start,
                                       int64_t next, int64_t depth, Iron_JsonObject *object, bool *closed);
bool Iron_jsonnative_has_repeated_text(Iron_Optional_Iron_JsonBuildContext_ handle);
Iron_Json Iron_jsonnative_repeated_object(Iron_Optional_Iron_JsonBuildContext_ handle, Iron_View_uint8_t data,
        int64_t start, int64_t depth, int64_t *end);
void Iron_jsonnative_sample_object(Iron_Optional_Iron_JsonBuildContext_ handle, Iron_View_uint8_t data,
        int64_t start, int64_t end, Iron_Json value);
int64_t Iron_jsonnative_object_sequence(Iron_Optional_Iron_JsonBuildContext_ handle, Iron_View_uint8_t bytes,
                                       int64_t start, int64_t depth, Iron_List_Iron_Json *values, bool *closed);
int64_t Iron_jsonnative_array_records(Iron_Optional_Iron_JsonBuildContext_ state, Iron_View_uint8_t bytes, int64_t start,
                                      int64_t next, int64_t depth, Iron_List_Iron_Json *values, bool *closed);
Iron_Optional_Iron_JsonObject_ Iron_jsonnative_context_shape(Iron_Optional_Iron_JsonBuildContext_ state,
    int64_t base, int64_t slot);
Iron_Optional_Iron_JsonObject_ Iron_jsonnative_start_shape(Iron_Optional_Iron_JsonBuildContext_ state, int64_t slot);
void Iron_jsonnative_remember_shape(Iron_Optional_Iron_JsonBuildContext_ state, int64_t slot, Iron_Json value);
void Iron_jsonnative_shorter_shape(Iron_JsonObject *obj, int64_t count);
int64_t Iron_jsonnative_key_end(Iron_View_uint8_t bytes, int64_t position, Iron_JsonObject *obj, int64_t field);
Iron_Json Iron_jsonnative_own_array(Iron_List_Iron_Json *values);
Iron_Json Iron_jsonnative_own_object(Iron_List_Iron_String *keys, Iron_List_Iron_Json *values);

/* A valid compact string, or an empty sentinel to use the Iron traversal. */
Iron_String Iron_jsonnative_compact_tree(Iron_Json tree);
int64_t     Iron_jsonnative_w_new(int64_t indent);
void        Iron_jsonnative_w_free(int64_t h);
void        Iron_jsonnative_w_begin_object(int64_t h);
void        Iron_jsonnative_w_end_object(int64_t h);
void        Iron_jsonnative_w_begin_array(int64_t h);
void        Iron_jsonnative_w_end_array(int64_t h);
void        Iron_jsonnative_w_key(int64_t h, Iron_String key);
void        Iron_jsonnative_w_string(int64_t h, Iron_String s);
void        Iron_jsonnative_w_int(int64_t h, int64_t v);
void        Iron_jsonnative_w_float(int64_t h, double v);
void        Iron_jsonnative_w_node_float(int64_t h, double v);
void        Iron_jsonnative_w_bool(int64_t h, bool v);
void        Iron_jsonnative_w_null(int64_t h);
void        Iron_jsonnative_w_raw(int64_t h, Iron_String json);
void        Iron_jsonnative_w_field_string(int64_t h, Iron_String key, Iron_String s);
void        Iron_jsonnative_w_field_int(int64_t h, Iron_String key, int64_t v);
void        Iron_jsonnative_w_field_float(int64_t h, Iron_String key, double v);
void        Iron_jsonnative_w_field_bool(int64_t h, Iron_String key, bool v);
void        Iron_jsonnative_w_field_null(int64_t h, Iron_String key);
int64_t     Iron_jsonnative_w_len(int64_t h);
int64_t     Iron_jsonnative_w_depth(int64_t h);
Iron_String Iron_jsonnative_w_finish(int64_t h);
void        Iron_jsonnative_w_reset(int64_t h);

#endif /* IRON_JSON_H */
