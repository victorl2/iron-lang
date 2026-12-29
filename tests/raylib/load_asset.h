/* Loads bytes as an asset of one format through the shims of the binding, and
 * uses what it got: every byte an image, a wave or a glyph says it has is
 * read. Under AddressSanitizer or valgrind a decoder that trusts the bytes
 * is seen, whatever it does with them. Used by tests/unit/test_raylib_assets.c
 * and tests/fuzz/fuzz_raylib_assets.c (#1972).
 *
 * The caller has opened a window and the audio device. */
#ifndef IRON_TESTS_LOAD_ASSET_H
#define IRON_TESTS_LOAD_ASSET_H

#include "stdlib/iron_raylib.h"
#include "raylib/raylib.h"
#include "raylib/raymath.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile unsigned asset_sum; /* the reads are not optimised away */

static void read_bytes(const void *data, size_t size) {
    unsigned odd = 0;
    for (size_t i = 0; i < size; i++) odd += ((const uint8_t *)data)[i] & 1u;
    if (odd > size / 2) asset_sum++;    /* a branch on them: valgrind sees bytes nobody wrote */
}

static Iron_String asset_text(const char *s) { return iron_string_from_cstr(s, strlen(s)); }

static bool use_image(struct Iron_Image image, int frames) {
    bool valid = Iron_image_is_valid(image);
    if (valid) {
        int width = image.width, height = image.height;
        size_t size = 0;
        for (int i = 0; i < image.mipmaps; i++) {
            size += (size_t)GetPixelDataSize(width, height, image.format);
            if (width > 1) width /= 2;
            if (height > 1) height /= 2;
        }
        read_bytes(image._data, size * (size_t)frames);
        struct Iron_Image copy = Iron_image_copy(image);
        Iron_texture_unload(Iron_image_to_texture(copy));
        Iron_image_unload(copy);
    } else if (image._data || image.width || image.height) {
        fprintf(stderr, "an image that did not load is %dx%d, format %d, %d levels\n",
                image.width, image.height, image.format, image.mipmaps);
        abort();
    }
    Iron_image_unload(image);
    return valid;
}

static bool use_font(struct Iron_Font font) {
    bool valid = Iron_font_is_valid(font);
    if (valid) {
        Iron_String text = asset_text("ABC \"");
        if (!(Iron_font_measure_ex(font, text, 10, 1).x >= 0)) asset_sum++;
        Iron_font_draw_ex(font, text, (struct Iron_Vector2){1, 1}, 10, 1, (struct Iron_Color){255, 255, 255, 255});
        iron_string_release(&text);
    }
    Iron_font_unload(font);
    return valid;
}

static bool use_glyphs(Iron_List_Iron_GlyphInfo glyphs) {
    for (int64_t i = 0; i < glyphs.count; i++) {
        const struct Iron_Image *image = &glyphs.items[i].image;
        if (image->_data) read_bytes(image->_data, (size_t)image->width * (size_t)image->height);
    }
    bool some = glyphs.count > 0;
    Iron_font_unload_data((struct Iron_Font){0}, glyphs);
    free(glyphs.items);
    return some;
}

/* As a program plays it, a few buffers long. */
static bool use_music(struct Iron_Music music) {
    bool valid = Iron_music_is_valid(music);
    if (valid) {
        Iron_Result_void_AudioError played = Iron_music_play(music);
        if (played.tag == Iron_Result_void_AudioError_TAG_Ok) {
            for (int i = 0; i < 3; i++) {
                Iron_music_seek(music, (float)i / 100);
                Iron_music_update(music);
                if (Iron_music_get_time_played(music) < 0) asset_sum++;
            }
            Iron_music_stop(music);
        }
    }
    Iron_music_unload(music);
    return valid;
}

/* Draws the model, posed by each of the animations of its file. */
static bool use_model(Iron_String name) {
    struct Iron_Model model = Iron_model_load((struct Iron_Model){0}, name);
    /* Not is_valid(): it looks for buffers on the GPU, and the software renderer has none. */
    bool valid = model.meshCount > 0 && model._meshes;
    if (Iron_model_is_valid(model)) asset_sum++;
    const struct Iron_Color white = {255, 255, 255, 255};
    if (valid) {
        /* The software renderer turns positions into int without a look at them. */
        bool near = true;
        const Mesh *meshes = (const Mesh *)model._meshes;
        for (int i = 0; i < model.meshCount; i++) {
            Mesh mesh = meshes[i];
            size_t n = (size_t)mesh.vertexCount;
            for (size_t v = 0; mesh.vertices && v < n * 3; v++) near &= mesh.vertices[v] > -1000 && mesh.vertices[v] < 1000;
            if (mesh.vertices) read_bytes(mesh.vertices, n * 12);
            if (mesh.normals) read_bytes(mesh.normals, n * 12);
            if (mesh.texcoords) read_bytes(mesh.texcoords, n * 8);
            if (mesh.texcoords2) read_bytes(mesh.texcoords2, n * 8);
            if (mesh.tangents) read_bytes(mesh.tangents, n * 16);
            if (mesh.colors) read_bytes(mesh.colors, n * 4);
            /* It reads the corners of every triangle. */
            Ray ray = {{0.25f, 0.25f, 9}, {0, 0, -1}};
            if (GetRayCollisionMesh(ray, mesh, MatrixIdentity()).hit) asset_sum++;
        }
        if (Iron_model_bounding_box(model).max.x > 1) asset_sum++;
        if (near) Iron_model_draw(model, (struct Iron_Vector3){0, 0, 0}, 1, white);
    }
    Iron_List_Iron_ModelAnimation animations = Iron_modelanimation_load((struct Iron_ModelAnimation){0}, name);
    for (int64_t i = 0; i < animations.count; i++) {
        const struct Iron_ModelAnimation *animation = &animations.items[i];
        for (int f = 0; valid && f < 3 && f < animation->keyframeCount; f++)
            Iron_model_update_animation(model, animation, (float)f + 0.5f);
    }
    bool some = valid || animations.count > 0;
    Iron_modelanimation_unload_all((struct Iron_ModelAnimation){0}, animations);
    free(animations.items);
    Iron_model_unload(model);
    return some;
}

static bool use_materials(Iron_String name) {
    Iron_List_Iron_Material materials = Iron_material_load((struct Iron_Material){0}, name);
    for (int64_t i = 0; i < materials.count; i++) Iron_material_unload(materials.items[i]);
    bool some = materials.count > 0;
    free(materials.items);
    return some;
}

static bool is_one_of(const char *ext, const char *list) {
    const char *at = strstr(list, ext);
    return at && (at[strlen(ext)] == ' ' || at[strlen(ext)] == '\0');
}

/* Whether anything was loaded. `ext` is ".ttf" and so on; `scratch` is a path
 * without an extension, for the formats that are read from a file only. */
static bool load_asset(const char *ext, const uint8_t *data, size_t size, const char *scratch) {
    /* A block of its own size: the byte after the list is not ours. */
    uint8_t *own = malloc(size ? size : 1);
    if (size) memcpy(own, data, size);
    Iron_List_uint8_t list = {.items = own, .count = (int64_t)size, .capacity = (int64_t)size};
    Iron_String type = asset_text(ext);
    int32_t length = (int32_t)size;
    bool some = false;
    if (is_one_of(ext, ".png .bmp .gif .qoi .dds")) {
        some = use_image(Iron_image_load_from_memory((struct Iron_Image){0}, type, list, length), 1);
        Iron_Tuple_Image_Int32 frames = Iron_image_load_anim_from_memory((struct Iron_Image){0}, type, list, length);
        some |= use_image(frames.v0, frames.v1);
    } else if (is_one_of(ext, ".ttf .otf")) {
        Iron_List_int32_t any = {0};
        for (int32_t kind = 0; kind < 3; kind++)
            some |= use_glyphs(Iron_font_load_data((struct Iron_Font){0}, list, length, kind == 2 ? 12 : 20, any, kind));
        some |= use_font(Iron_font_from_memory((struct Iron_Font){0}, type, list, length, 20, any));
    } else if (is_one_of(ext, ".fnt .obj .mtl .gltf .glb .iqm .vox .m3d")) {
        char path[4096];
        snprintf(path, sizeof(path), "%s%s", scratch, ext);
        FILE *file = fopen(path, "wb");
        if (!file || fwrite(own, 1, size, file) != size || fclose(file) != 0) abort();
        Iron_String name = asset_text(path);
        if (is_one_of(ext, ".fnt")) some = use_font(Iron_font_load((struct Iron_Font){0}, name));
        else if (is_one_of(ext, ".mtl")) some = use_materials(name);
        else some = use_model(name);
        iron_string_release(&name);
        remove(path);
    } else {
        struct Iron_Wave wave = Iron_wave_load_from_memory((struct Iron_Wave){0}, type, list, length);
        some = Iron_wave_is_valid(wave);
        if (some) read_bytes(wave._data, (size_t)wave.frameCount * wave.channels * (wave.sampleSize / 8));
        Iron_wave_unload(wave);
        /* These cannot be moved forward: a second of them, in three parts. */
        bool tracker = is_one_of(ext, ".mod .xm");
        if (tracker) SetAudioStreamBufferSizeDefault(16000);
        some |= use_music(Iron_music_load_from_memory((struct Iron_Music){0}, type, list, length));
        if (tracker) SetAudioStreamBufferSizeDefault(0);
    }
    iron_string_release(&type);
    free(own);
    return some;
}

#endif
