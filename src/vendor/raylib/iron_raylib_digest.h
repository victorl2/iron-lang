/*
*   LICENSE: zlib/libpng
*
*   Copyright (c) 2013-2026 Ramon Santamaria (@raysan5) and contributors
*
*   This software is provided "as-is", without any express or implied warranty. In no event
*   will the authors be held liable for any damages arising from the use of this software.
*
*   Permission is granted to anyone to use this software for any purpose, including commercial
*   applications, and to alter it and redistribute it freely, subject to the following restrictions:
*
*     1. The origin of this software must not be misrepresented; you must not claim that you
*     wrote the original software. If you use this software in a product, an acknowledgment
*     in the product documentation would be appreciated but is not required.
*
*     2. Altered source versions must be plainly marked as such, and must not be misrepresented
*     as being the original software.
*
*     3. This notice may not be removed or altered from any source distribution.
*
**********************************************************************************************/
/* Adapted from the vendored raylib 6 rcore.c. The compression rounds are
 * shared with Iron's bindings. Each call owns its padding and digest words. */
#ifndef IRON_RAYLIB_DIGEST_H
#define IRON_RAYLIB_DIGEST_H

#include <stdint.h>
#include <string.h>

static inline unsigned int raylib_digest_rotl(unsigned int x, unsigned int bits)
{
    return (x << bits) | (x >> (32 - bits));
}

static inline void raylib_md5_block(unsigned int hash[4], const unsigned char block[64])
{
    // NOTE: r specifies the per-round shift amounts
    static const unsigned int r[] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
    };

    // Using binary integer part of the sines of integers (in radians) as constants
    static const unsigned int k[] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee,
        0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
        0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
        0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
        0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
        0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
        0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
        0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391
    };

    unsigned int w[16];
    memcpy(w, block, sizeof(w));
    // Initialize hash value for this chunk
    unsigned int a = hash[0];
    unsigned int b = hash[1];
    unsigned int c = hash[2];
    unsigned int d = hash[3];

    for (int i = 0; i < 64; i++)
    {
        unsigned int f = 0;
        unsigned int g = 0;

        if (i < 16)
        {
            f = (b & c) | ((~b) & d);
            g = i;
        }
        else if (i < 32)
        {
            f = (d & b) | ((~d) & c);
            g = (5*i + 1)%16;
        }
        else if (i < 48)
        {
            f = b ^ c ^ d;
            g = (3*i + 5)%16;
        }
        else
        {
            f = c ^ (b | (~d));
            g = (7*i)%16;
        }

        unsigned int temp = d;
        d = c;
        c = b;
        b = b + raylib_digest_rotl((a + f + k[i] + w[g]), r[i]);
        a = temp;
    }

    // Add chunk's hash to result so far
    hash[0] += a;
    hash[1] += b;
    hash[2] += c;
    hash[3] += d;
}

static inline void raylib_sha1_block(unsigned int hash[5], const unsigned char block[64])
{
    // Break chunk into sixteen 32-bit words w[j], 0 <= j <= 15
    unsigned int w[80] = { 0 };
    for (int i = 0; i < 16; i++)
    {
        w[i] = ((unsigned int)block[(i*4) + 0] << 24) |
               ((unsigned int)block[(i*4) + 1] << 16) |
               ((unsigned int)block[(i*4) + 2] << 8) |
               ((unsigned int)block[(i*4) + 3]);
    }

    // Message schedule: extend the sixteen 32-bit words into eighty 32-bit words:
    for (int i = 16; i < 80; i++) w[i] = raylib_digest_rotl(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);

    // Initialize hash value for this chunk
    unsigned int a = hash[0];
    unsigned int b = hash[1];
    unsigned int c = hash[2];
    unsigned int d = hash[3];
    unsigned int e = hash[4];

    for (int i = 0; i < 80; i++)
    {
        unsigned int f = 0;
        unsigned int k = 0;

        if (i < 20)
        {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999;
        }
        else if (i < 40)
        {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1;
        }
        else if (i < 60)
        {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDC;
        }
        else
        {
            f = b ^ c ^ d;
            k = 0xCA62C1D6;
        }

        unsigned int temp = raylib_digest_rotl(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = raylib_digest_rotl(b, 30);
        b = a;
        a = temp;
    }

    // Add this chunk's hash to result so far
    hash[0] += a;
    hash[1] += b;
    hash[2] += c;
    hash[3] += d;
    hash[4] += e;
}

static inline void raylib_digest_words(const unsigned char *data, size_t size,
                                       unsigned int *hash, int sha1)
{
    hash[0] = 0x67452301;
    hash[1] = 0xefcdab89;
    hash[2] = 0x98badcfe;
    hash[3] = 0x10325476;
    if (sha1) hash[4] = 0xc3d2e1f0;

    void (*compress)(unsigned int *, const unsigned char *) =
        sha1 ? raylib_sha1_block : raylib_md5_block;
    uint64_t bits = (uint64_t)size * 8;
    while (size >= 64)
    {
        compress(hash, data);
        data += 64;
        size -= 64;
    }
    unsigned char tail[128] = { 0 };
    if (size) memcpy(tail, data, size);
    tail[size] = 0x80;
    size_t padded = size < 56 ? 64 : 128;
    if (sha1)
    {
        for (int i = 0; i < 8; i++) tail[padded - 1 - i] = (unsigned char)(bits >> (8*i));
    }
    else
    {
        // Iron: all 64 bits of the length. raylib stores the low 32, which
        // is another digest from 512 MiB on.
        for (int i = 0; i < 8; i++) tail[padded - 8 + i] = (unsigned char)(bits >> (8*i));
    }
    compress(hash, tail);
    if (padded == 128) compress(hash, tail + 64);
}

#endif
