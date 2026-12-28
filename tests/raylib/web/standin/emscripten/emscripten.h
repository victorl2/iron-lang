/* The part of emscripten.h a web build of a program without assets uses, for
 * a run on this machine: like the browser, it calls the frame function only
 * after `main` has returned, until the function takes itself out. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*em_arg_callback_func)(void *);
static em_arg_callback_func standin_frame;
static void *standin_arg;

static void standin_run(void) {
    static char stack[1 << 16];
    memset(stack, 0x5a, sizeof(stack));
    while (standin_frame) standin_frame(standin_arg);
}
static void emscripten_set_main_loop_arg(em_arg_callback_func f, void *arg, int fps, int infinite) {
    if (fps != 0 || infinite != 0) { fprintf(stderr, "main loop: fps %d infinite %d\n", fps, infinite); exit(90); }
    standin_frame = f;
    standin_arg = arg;
    if (atexit(standin_run) != 0) exit(91);
}
static void emscripten_cancel_main_loop(void) { standin_frame = NULL; }
