#ifndef IRON_ENCODING_H
#define IRON_ENCODING_H

/* iron_encoding.h: hex and base64 codecs behind src/stdlib/encoding.iron.
 *
 * Binary data is an Iron String (binary safe, as in IO.read_file and
 * TcpSocket.read). Encoders cannot fail. A decoder returns the data, or ""
 * for malformed input after recording why on the calling thread:
 * Iron_hex__error_kind() is 0 when the last decode succeeded, 1 for an
 * invalid character, 2 for truncated input and 3 for invalid padding, and
 * Iron_hex__error_at() is the byte offset that goes with it. The Iron side
 * (Hex.decode, Base64.decode, Base64.url_decode) reads both at once and
 * returns a Result[String, DecodeError], so the "" never reaches a program.
 *
 * Not included by generated C: the compiler emits its own prototypes for
 * the stubs. */

#include <stdint.h>
#include <stdbool.h>
#include "runtime/iron_runtime.h"

Iron_String Iron_hex_encode(Iron_String data);
Iron_String Iron_hex__decode(Iron_String text);
int64_t     Iron_hex__error_kind(void);
int64_t     Iron_hex__error_at(void);
Iron_String Iron_base64_encode(Iron_String data);
Iron_String Iron_base64__decode(Iron_String text);
Iron_String Iron_base64_url_encode(Iron_String data);
Iron_String Iron_base64__url_decode(Iron_String text);

/* The codecs on raw buffers, shared with iron_crypto.c (password hash
 * strings, tokens). Base64 output carries padding when `pad`; the decoder
 * takes the standard (url = false) or url-safe alphabet and requires
 * padding when `require_pad` (otherwise it is optional). Decoding returns
 * 0 or an IRON_ERR_ENCODING_* code and the offending byte offset. */
size_t  iron_base64_encoded_len(size_t len, bool pad);
void    iron_base64_encode_raw(const uint8_t *in, size_t len, char *out, bool url, bool pad);
int64_t iron_base64_decode_raw(const char *in, size_t len, bool url, bool require_pad,
                               uint8_t *out, size_t *out_len, size_t *bad_at);

#endif /* IRON_ENCODING_H */
