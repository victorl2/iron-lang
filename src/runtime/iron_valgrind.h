/* iron_valgrind.h: a request to valgrind, as its own header makes it. It does
 * nothing and gives 0 outside valgrind. For x86-64 and arm64. */
#ifndef IRON_VALGRIND_H
#define IRON_VALGRIND_H

#include <stdint.h>

static inline uint64_t iron_valgrind_request(uint64_t request, uint64_t a, uint64_t b) {
    volatile uint64_t args[6] = { request, a, b, 0, 0, 0 };
    uint64_t result = 0;
#if defined(__x86_64__)
    __asm__ volatile("rolq $3, %%rdi; rolq $13, %%rdi\n\t"
                     "rolq $61, %%rdi; rolq $51, %%rdi\n\t"
                     "xchgq %%rbx, %%rbx"
                     : "=d"(result) : "a"(&args[0]), "0"(result) : "cc", "memory");
#else
    register uint64_t x3 __asm__("x3") = 0;
    register volatile uint64_t *x4 __asm__("x4") = args;
    __asm__ volatile("ror x12, x12, #3\n\tror x12, x12, #13\n\t"
                     "ror x12, x12, #51\n\tror x12, x12, #61\n\t"
                     "orr x10, x10, x10"
                     : "+r"(x3) : "r"(x4) : "cc", "memory");
    result = x3;
#endif
    return result;
}

#endif /* IRON_VALGRIND_H */
