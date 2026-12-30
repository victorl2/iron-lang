/* iron_tasks_switch.h: the switch between two stacks, for iron_tasks_impl.h.
 *
 * What differs between processors is here, and nothing of the system is
 * needed for it, so tests/unit/test_task_switch.c runs it on every platform
 * that has such code, also where tasks are still threads. */
#ifndef IRON_TASKS_SWITCH_H
#define IRON_TASKS_SWITCH_H

#include <stdint.h>

/* Where a debugger finds the registers. The compiler says so when it writes
 * such tables; the directives are an error when it does not. */
#ifdef __GCC_HAVE_DWARF2_CFI_ASM
#define VT_CFI(text) text "\n\t"
#else
#define VT_CFI(text) ""
#endif

#if defined(__x86_64__) && !defined(_WIN32)


/* Saves what a call keeps (the control words of the floating point units
 * too) on the stack that is left and its pointer in *from. A debugger
 * unwinds through it: both stacks look the same at each instruction. */
__attribute__((naked, noinline)) static void vt_switch(void **from, void *to) {
    __asm__(
        "pushq %rbp\n\t"
        VT_CFI(".cfi_adjust_cfa_offset 8") VT_CFI(".cfi_rel_offset %rbp, 0")
        "pushq %rbx\n\t"
        VT_CFI(".cfi_adjust_cfa_offset 8") VT_CFI(".cfi_rel_offset %rbx, 0")
        "pushq %r12\n\t"
        VT_CFI(".cfi_adjust_cfa_offset 8") VT_CFI(".cfi_rel_offset %r12, 0")
        "pushq %r13\n\t"
        VT_CFI(".cfi_adjust_cfa_offset 8") VT_CFI(".cfi_rel_offset %r13, 0")
        "pushq %r14\n\t"
        VT_CFI(".cfi_adjust_cfa_offset 8") VT_CFI(".cfi_rel_offset %r14, 0")
        "pushq %r15\n\t"
        VT_CFI(".cfi_adjust_cfa_offset 8") VT_CFI(".cfi_rel_offset %r15, 0")
        "subq $8, %rsp\n\t"
        VT_CFI(".cfi_adjust_cfa_offset 8")
        "stmxcsr (%rsp)\n\t"
        "fnstcw 4(%rsp)\n\t"
        "movq %rsp, (%rdi)\n\t"
        "movq %rsi, %rsp\n\t"
        "ldmxcsr (%rsp)\n\t"
        "fldcw 4(%rsp)\n\t"
        "addq $8, %rsp\n\t"
        VT_CFI(".cfi_adjust_cfa_offset -8")
        "popq %r15\n\t"
        VT_CFI(".cfi_adjust_cfa_offset -8") VT_CFI(".cfi_restore %r15")
        "popq %r14\n\t"
        VT_CFI(".cfi_adjust_cfa_offset -8") VT_CFI(".cfi_restore %r14")
        "popq %r13\n\t"
        VT_CFI(".cfi_adjust_cfa_offset -8") VT_CFI(".cfi_restore %r13")
        "popq %r12\n\t"
        VT_CFI(".cfi_adjust_cfa_offset -8") VT_CFI(".cfi_restore %r12")
        "popq %rbx\n\t"
        VT_CFI(".cfi_adjust_cfa_offset -8") VT_CFI(".cfi_restore %rbx")
        "popq %rbp\n\t"
        VT_CFI(".cfi_adjust_cfa_offset -8") VT_CFI(".cfi_restore %rbp")
        "retq\n\t");
}

/* The first frame of a task: nothing called it. */
__attribute__((naked, noinline)) static void vt_entry(void) {
    __asm__(VT_CFI(".cfi_undefined %rip")
            "movq %r12, %rdi\n\t"
            "callq *%r13\n\t"
            "ud2\n\t");
}

/* A stack that ends at `top`, a multiple of 16, on which vt_switch calls
 * fn(arg), which does not return, with the rounding of the caller. */
static void *vt_first_frame(void *top, void (*fn)(void *), void *arg) {
    uint64_t *sp = top;
    *--sp = 0;                      /* (vt_entry starts on a multiple of 16) */
    *--sp = 0;
    *--sp = (uint64_t)(uintptr_t)vt_entry;
    *--sp = 0;                                  /* rbp */
    *--sp = 0;                                  /* rbx */
    *--sp = (uint64_t)(uintptr_t)arg;           /* r12 */
    *--sp = (uint64_t)(uintptr_t)fn;            /* r13 */
    *--sp = 0;                                  /* r14 */
    *--sp = 0;                                  /* r15 */
    --sp;
    __asm__ volatile("stmxcsr (%0)\n\tfnstcw 4(%0)" : : "r"(sp) : "memory");
    return sp;
}

/* Where a stack that vt_switch has left goes on, for a debugger. */
static inline void vt_frame_at(void *const *sp, void **pc, void **frame, void **stack) {
    *pc = sp[7];
    *frame = sp[6];
    *stack = (void *)(uintptr_t)(sp + 8);
}

/* A clock for short times that costs next to nothing: some 3 to 4 a
 * nanosecond, the same on all processors of the machine. */
static inline uint64_t vt_ticks(void) { return __builtin_ia32_rdtsc(); }
/* For a loop that waits for another processor. */
static inline void vt_pause(void) { __builtin_ia32_pause(); }

#elif defined(__aarch64__) && !defined(_WIN32)

/* x19 to x28, the frame pointer and the return address, d8 to d15 (of the
 * vector registers a call keeps the lower halves), and the control word. */
__attribute__((naked, noinline)) static void vt_switch(void **from, void *to) {
    __asm__(
        "sub sp, sp, #176\n\t"
        VT_CFI(".cfi_adjust_cfa_offset 176")
        "stp x19, x20, [sp, #0]\n\t"
        VT_CFI(".cfi_rel_offset x19, 0") VT_CFI(".cfi_rel_offset x20, 8")
        "stp x21, x22, [sp, #16]\n\t"
        VT_CFI(".cfi_rel_offset x21, 16") VT_CFI(".cfi_rel_offset x22, 24")
        "stp x23, x24, [sp, #32]\n\t"
        VT_CFI(".cfi_rel_offset x23, 32") VT_CFI(".cfi_rel_offset x24, 40")
        "stp x25, x26, [sp, #48]\n\t"
        VT_CFI(".cfi_rel_offset x25, 48") VT_CFI(".cfi_rel_offset x26, 56")
        "stp x27, x28, [sp, #64]\n\t"
        VT_CFI(".cfi_rel_offset x27, 64") VT_CFI(".cfi_rel_offset x28, 72")
        "stp x29, x30, [sp, #80]\n\t"
        VT_CFI(".cfi_rel_offset x29, 80") VT_CFI(".cfi_rel_offset x30, 88")
        "stp d8, d9, [sp, #96]\n\t"
        "stp d10, d11, [sp, #112]\n\t"
        "stp d12, d13, [sp, #128]\n\t"
        "stp d14, d15, [sp, #144]\n\t"
        "mrs x9, fpcr\n\t"
        "str x9, [sp, #160]\n\t"
        "mov x10, sp\n\t"
        "str x10, [x0]\n\t"
        "mov sp, x1\n\t"
        "ldr x10, [sp, #160]\n\t"
        "cmp x9, x10\n\t"           /* (writing it is slow, and it is rarely another) */
        "b.eq 1f\n\t"
        "msr fpcr, x10\n"
        "1:\n\t"
        "ldp d14, d15, [sp, #144]\n\t"
        "ldp d12, d13, [sp, #128]\n\t"
        "ldp d10, d11, [sp, #112]\n\t"
        "ldp d8, d9, [sp, #96]\n\t"
        "ldp x29, x30, [sp, #80]\n\t"
        "ldp x27, x28, [sp, #64]\n\t"
        "ldp x25, x26, [sp, #48]\n\t"
        "ldp x23, x24, [sp, #32]\n\t"
        "ldp x21, x22, [sp, #16]\n\t"
        "ldp x19, x20, [sp, #0]\n\t"
        "add sp, sp, #176\n\t"
        VT_CFI(".cfi_adjust_cfa_offset -176")
        VT_CFI(".cfi_restore x19") VT_CFI(".cfi_restore x20") VT_CFI(".cfi_restore x21") VT_CFI(".cfi_restore x22")
        VT_CFI(".cfi_restore x23") VT_CFI(".cfi_restore x24") VT_CFI(".cfi_restore x25") VT_CFI(".cfi_restore x26")
        VT_CFI(".cfi_restore x27") VT_CFI(".cfi_restore x28") VT_CFI(".cfi_restore x29") VT_CFI(".cfi_restore x30")
        "ret\n\t");
}

__attribute__((naked, noinline)) static void vt_entry(void) {
    __asm__(VT_CFI(".cfi_undefined x30")
            "mov x0, x19\n\t"
            "blr x20\n\t"
            "brk #1\n\t");
}

static void *vt_first_frame(void *top, void (*fn)(void *), void *arg) {
    uint64_t *sp = (uint64_t *)top - 22;
    for (int i = 0; i < 22; i++) sp[i] = 0;
    sp[0] = (uint64_t)(uintptr_t)arg;           /* x19 */
    sp[1] = (uint64_t)(uintptr_t)fn;            /* x20 */
    sp[11] = (uint64_t)(uintptr_t)vt_entry;     /* x30 */
    uint64_t control;
    __asm__ volatile("mrs %0, fpcr" : "=r"(control));
    sp[20] = control;
    return sp;
}

static inline void vt_frame_at(void *const *sp, void **pc, void **frame, void **stack) {
    *pc = sp[11];
    *frame = sp[10];
    *stack = (void *)(uintptr_t)(sp + 22);
}

/* The counter of the system runs at 24 MHz to 1 GHz; made to look like the
 * one above, which the constants are written for. */
static inline uint64_t vt_ticks(void) {
    uint64_t now, each_second;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(each_second));
    return each_second ? now * (UINT64_C(3400000000) / each_second) : now;
}
/* (`yield` does nothing on most of these processors) */
static inline void vt_pause(void) { __asm__ volatile("isb"); }

#else
#error "no switch between stacks for this processor and system"
#endif

#endif /* IRON_TASKS_SWITCH_H */
