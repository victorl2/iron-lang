/* The decoders of raylib behind the loaders of the binding (#1972): fonts,
 * pictures, sounds and models from bytes a program did not write. The first byte
 * chooses the format, the rest is the file.
 *
 * How to run it: docs/dev/fuzzing.md.
 *
 * With IRON_FUZZ_ASSET every input is a file of that format, without the
 * first byte: the files of tests/raylib/assets are seeds as they are. */
#include "../raylib/load_asset.h"
#include <unistd.h>

static const char *const formats[] = {
    ".ttf", ".otf", ".fnt", ".png", ".bmp", ".gif", ".qoi", ".dds", ".wav", ".qoa", ".mp3", ".ogg", ".mod", ".xm",
    ".obj", ".mtl", ".gltf", ".glb", ".iqm", ".vox", ".m3d",
};

/* A picture of 65535 by 65535 pixels is a file of a few bytes in these three
 * formats, and gigabytes when it is loaded. That is not what is looked for. */
static bool is_large_picture(const char *ext, const uint8_t *data, size_t size) {
    static const struct {
        const char *ext;
        int at, bytes;
        bool big_endian;
    } headers[] = {{".gif", 6, 2, false}, {".bmp", 18, 4, false}, {".png", 16, 4, true}};
    for (size_t h = 0; h < sizeof(headers) / sizeof(headers[0]); h++) {
        if (strcmp(ext, headers[h].ext) != 0) continue;
        int at = headers[h].at, bytes = headers[h].bytes;
        if (size < (size_t)(at + 2 * bytes)) return false;
        for (int side = 0; side < 2; side++) {
            uint32_t value = 0;
            for (int i = 0; i < bytes; i++)
                value |= (uint32_t)data[at + side * bytes + i] << 8 * (headers[h].big_endian ? bytes - 1 - i : i);
            if ((int32_t)value > 2048 || (int32_t)value < -2048) return true;
        }
    }
    return false;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static const char *only;
    static char scratch[64];
    if (!scratch[0]) {
        iron_runtime_init(0, NULL);
        SetTraceLogLevel(LOG_NONE);
        Iron_window__init(16, 16, asset_text("assets"));
        Iron_audio__init();
        only = getenv("IRON_FUZZ_ASSET");
        snprintf(scratch, sizeof(scratch), "/tmp/iron_fuzz_asset_%ld", (long)getpid());
    }
    const char *ext = only;
    if (!only) {
        if (size == 0) return 0;
        ext = formats[*data % (sizeof(formats) / sizeof(formats[0]))];
        data++;
        size--;
    }
    if (!is_large_picture(ext, data, size)) load_asset(ext, data, size, scratch);
    return 0;
}
