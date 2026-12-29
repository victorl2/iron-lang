/* iron_raylib.c — Phase 60+ raylib stdlib shim implementation.
 *
 * This file is the single C translation unit for every raylib wrapper
 * function exposed to Iron code. Every `func Texture.draw(t: Texture,
 * ...) {}` empty-body stub in src/stdlib/raylib.iron lowers to a call
 * to `Iron_texture_draw(...)` which is implemented here.
 *
 * Resource patch methods retain the generated self slot, including factories
 * called on the type (their self is unused). Explicit nocopy arguments are
 * lent as const pointers. Native raylib sees its own structs only during
 * the call.
 *
 * The file is populated incrementally:
 *   Phase 60: this scaffold (no wrappers, section markers only).
 *   Phase 61: Window & System wrappers (~35 functions).
 *   Phase 62: Input wrappers.
 *   ... through Phase 72.
 *
 * All wrappers forward to raylib's native functions declared in
 * src/vendor/raylib/raylib.h. Iron-side struct mirrors (Iron_Vector3
 * etc.) are layout-compatible with raylib's types, so pass-by-value
 * crosses the FFI boundary with zero marshalling — the shim simply
 * reinterpret-casts (or type-punned-copies) between the two layouts.
 *
 * Build integration:
 *   - src/cli/build.c compiles this file alongside iron_net.c and the
 *     other stdlib TUs when opts.use_raylib is true.
 *   - src/cli/build_web.c does the same for the emcc path.
 *   - src/stdlib/iron_raylib_layout.c is the sibling TU that proves
 *     byte-for-byte layout compatibility at build time via _Static_assert.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <direct.h>
/* As in rcore.c, avoid windows.h's conflicting raylib names. */
struct HINSTANCE__;
__declspec(dllimport) unsigned long __stdcall GetModuleFileNameA(struct HINSTANCE__ *, char *, unsigned long);
__declspec(dllimport) unsigned long __stdcall GetModuleFileNameW(struct HINSTANCE__ *, wchar_t *, unsigned long);
__declspec(dllimport) int __stdcall WideCharToMultiByte(unsigned int, unsigned long, const wchar_t *,
                                                       int, char *, int, const char *, int *);
#else
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__FreeBSD__)
#include <sys/types.h>
#include <sys/sysctl.h>
#endif
#endif
#include <string.h>
#include "iron_raylib.h"
#include "raylib.h"
#include "rlgl.h"
#include "iron_raylib_digest.h"
#include "iron_io.h"
/* raymath.h reuses raylib's Vector2/3/4/Matrix typedefs via the
 * RL_VECTOR2_TYPE guard family. raylib.h defines those guards BEFORE
 * declaring the typedefs (line 167), so raylib.h must be included
 * first; raymath.h then skips its duplicate typedefs cleanly.
 * RAYMATH_STATIC_INLINE picks the `static inline` RMAPI flavor so each
 * TU owns its own copies without link-time collision against rcore.c
 * (which owns RAYMATH_IMPLEMENTATION at its line 116). */
#define RAYMATH_STATIC_INLINE
#include "raymath.h"

/* ════════════════════════════════════════════════════════════════════
 * Section markers — wrapper functions land here in later phases.
 * ════════════════════════════════════════════════════════════════════ */

/* ── Window & System (Phase 61) ───────────────────────────────────── */

/* Window lifecycle (WIN-01) */

/* ── The resources a program holds (#3118) ────────────────────────────
 *
 * raylib frees memory in an unload, and in every call that gives a changed
 * image or wave back, and the program still has the value it called: the
 * borrow checker rejects a use after that, and a build without it has to
 * stop. The value has raylib's pointers, and the allocator gives the same
 * address again (OpenGL gives the same texture name again), so neither
 * tells whether the resource is still the one the value was made for.
 * `_held` does: it is the number of an entry of this table, made with the
 * resource and removed when raylib frees it. A number is never given twice.
 *
 * - A part has the number of its whole: the texture of a font, the stream
 *   of a sound, the colour texture of a render texture.
 * - A call that changes a resource in place gives back a value with the same
 *   number, so the value it was called on stays good for as long as the
 *   memory is. One that frees the old memory gives a new number.
 * - A call that refuses its arguments gives back the value it was given.
 * - The memory under a value may be shared or the shim's own: a sound and its
 *   aliases play the same samples, and a music has a decoder, which reads the
 *   file as the music plays. The entry has it in `backing` (#1973).
 * - 0 is a value that owns nothing: a load that failed, or a value the
 *   program made itself.
 *
 * Images and waves may be used in any task. A shim holds the entry while
 * raylib works on the memory, and an unload in another task waits for it. */

enum { material_maps = 12 };  /* MAX_MATERIAL_MAPS of raylib's config.h */

/* What lies under a sound or a music, freed with the last value that has it.
 * play_lock guards the count. */
typedef struct {
    int64_t owners;   /* the sounds that play the same samples; 1 for a music */
    Music   music;    /* a music's: its decoder goes with its stream */
    uint8_t bytes[];  /* the file, when a music was loaded from memory */
} Backing;

typedef struct {
    int64_t  number;    /* 0: a free slot */
    int64_t  users;     /* shims at work on the resource */
    int64_t *textures;  /* a material's: the number of the texture in each map */
    Backing *backing;   /* NULL: raylib's struct has all there is */
} Resource;

static iron_mutex_t resource_lock;
static iron_cond_t  resource_idle;  /* the last user of an entry has left */
static iron_once_t  resource_once = IRON_ONCE_INIT;
static Resource    *resources;      /* open addressing, a power of two slots */
static size_t       resource_slots, resource_count;
static int64_t      resource_last;

static void init_resources(void) {
    iron_mutex_init(&resource_lock);
    iron_cond_init(&resource_idle);
}

static void lock_resources(void) {
    iron_once(&resource_once, init_resources);
    iron_mutex_lock(&resource_lock);
}

/* The functions up to begin_use are called with the lock. */

/* The slot of `number`, or the free one where it belongs. */
static size_t resource_slot(int64_t number) {
    size_t i = (size_t)number & (resource_slots - 1);
    while (resources[i].number != 0 && resources[i].number != number) i = (i + 1) & (resource_slots - 1);
    return i;
}

static Resource *find_resource(int64_t number) {
    if (resource_count == 0) return NULL;
    Resource *entry = &resources[resource_slot(number)];
    return entry->number == number ? entry : NULL;
}

static void remove_resource(Resource *entry) {
    free(entry->textures);
    /* Move back the entries that a free slot here would cut off from
     * the slot their number starts at. */
    size_t mask = resource_slots - 1, hole = (size_t)(entry - resources);
    for (size_t i = (hole + 1) & mask; resources[i].number != 0; i = (i + 1) & mask) {
        size_t start = (size_t)resources[i].number & mask;
        if (((i - start) & mask) >= ((i - hole) & mask)) {
            resources[hole] = resources[i];
            hole = i;
        }
    }
    resources[hole] = (Resource){0};
    resource_count--;
}

/* The entry of `number` once no shim works on it, NULL when it had ended. */
static Resource *idle_resource(int64_t number) {
    Resource *entry;
    while ((entry = find_resource(number)) && entry->users > 0) iron_cond_wait(&resource_idle, &resource_lock);
    return entry;
}

/* Ends `number` once no shim works on it. False when it had ended. */
static bool end_locked(int64_t number) {
    Resource *entry = idle_resource(number);
    if (!entry) return false;
    remove_resource(entry);
    return true;
}

static int64_t new_resource(void) {
    lock_resources();
    if (resource_count * 2 >= resource_slots) {
        size_t old_slots = resource_slots;
        Resource *old = resources;
        size_t slots = old_slots ? old_slots * 2 : 64;
        Resource *grown = calloc(slots, sizeof(*grown));
        if (!grown) iron_oom_abort("the table of raylib resources");
        resources = grown;
        resource_slots = slots;
        for (size_t i = 0; i < old_slots; i++) {
            if (old[i].number != 0) resources[resource_slot(old[i].number)] = old[i];
        }
        free(old);
    }
    int64_t number = ++resource_last;
    resources[resource_slot(number)] = (Resource){.number = number};
    resource_count++;
    iron_mutex_unlock(&resource_lock);
    return number;
}

/* Starts work on the resource. When it was freed, stops the program, or
 * gives -1 if there is no `call` to name. */
static int64_t begin_use(int64_t number, const char *type, const char *call) {
    if (number == 0) return 0;
    lock_resources();
    Resource *entry = find_resource(number);
    if (entry) entry->users++;
    iron_mutex_unlock(&resource_lock);
    if (entry) return number;
    if (call) iron_panic_unloaded_resource(type, call);
    return -1;
}

static void end_use(const int64_t *number) {
    if (*number <= 0) return;
    lock_resources();
    if (--find_resource(*number)->users == 0) iron_cond_broadcast(&resource_idle);
    iron_mutex_unlock(&resource_lock);
}

/* For a call that leaves the resource alone. */
static void check_held(int64_t number, const char *type, const char *call) {
    int64_t used = begin_use(number, type, call);
    end_use(&used);
}

/* raylib's default font and default shader are its own: a program does not
 * unload them, and may ask for them in every frame. Each has one number,
 * which ends when the window closes and raylib frees them. */
static int64_t default_font_number, default_shader_number;

/* Takes the resource from the program before raylib frees it. raylib frees
 * nothing when it is told to unload one of its defaults. */
static void end_resource(int64_t number, const char *type, const char *call) {
    if (number == 0) return;
    lock_resources();
    bool was_held = number == default_font_number || number == default_shader_number || end_locked(number);
    iron_mutex_unlock(&resource_lock);
    if (!was_held) iron_panic_unloaded_resource(type, call);
}

static void set_backing(int64_t number, Backing *backing) {
    lock_resources();
    find_resource(number)->backing = backing;
    iron_mutex_unlock(&resource_lock);
}

/* end_resource for a sound, a music or a stream: gives what lies under it to
 * the caller. */
static Backing *end_backed(int64_t number, const char *type, const char *call) {
    if (number == 0) return NULL;
    lock_resources();
    Resource *entry = idle_resource(number);
    Backing *backing = entry ? entry->backing : NULL;
    if (entry) remove_resource(entry);
    iron_mutex_unlock(&resource_lock);
    if (!entry) iron_panic_unloaded_resource(type, call);
    return backing;
}

static int64_t default_resource(int64_t *number) {
    lock_resources();
    int64_t now = *number;
    iron_mutex_unlock(&resource_lock);
    if (now != 0) return now;
    int64_t made = new_resource();
    lock_resources();
    if (*number == 0) *number = made;
    else end_locked(made);
    now = *number;
    iron_mutex_unlock(&resource_lock);
    return now;
}

static void end_default_resources(void) {
    lock_resources();
    if (default_font_number != 0) end_locked(default_font_number);
    if (default_shader_number != 0) end_locked(default_shader_number);
    default_font_number = default_shader_number = 0;
    iron_mutex_unlock(&resource_lock);
}

/* The textures a material was given. The material deletes them, the program
 * may still have their values, and one texture may be in several materials:
 * the material remembers their numbers, so that it neither draws with a
 * texture that was deleted nor deletes one again. By then OpenGL may have
 * given its name to another. */

/* Stops the program when a texture of the material was deleted. */
static void need_material_textures(const struct Iron_Material *material, const char *call) {
    lock_resources();
    Resource *entry = find_resource(material->_held);
    bool gone = false;
    for (int i = 0; entry && entry->textures && i < material_maps; i++) {
        gone = gone || (entry->textures[i] != 0 && !find_resource(entry->textures[i]));
    }
    iron_mutex_unlock(&resource_lock);
    if (gone) iron_panic_unloaded_resource("Texture", call);
}

/* Puts `texture` in the record of a map. True when the texture that was
 * there is now the caller's to delete: it has not been deleted, and no
 * other map of the material has it. */
static bool replace_material_texture(int64_t material, int map, int64_t texture) {
    lock_resources();
    Resource *entry = find_resource(material);
    if (!entry) {
        iron_mutex_unlock(&resource_lock);
        return true;
    }
    if (!entry->textures) {
        entry->textures = calloc(material_maps, sizeof(*entry->textures));
        if (!entry->textures) iron_oom_abort("Material.set_texture");
    }
    int64_t previous = entry->textures[map];
    entry->textures[map] = texture;
    bool last = true;
    for (int i = 0; previous != 0 && i < material_maps; i++) last = last && entry->textures[i] != previous;
    if (last && previous != 0) last = end_locked(previous);
    iron_mutex_unlock(&resource_lock);
    return last;
}

/* Takes the material and its textures from the program. raylib deletes the
 * texture of every map that is not its default one, so a map whose texture
 * was deleted before gets that. */
static void end_material(int64_t material, MaterialMap *maps) {
    int64_t textures[material_maps] = {0};
    lock_resources();
    Resource *entry = find_resource(material);
    if (entry && entry->textures) memcpy(textures, entry->textures, sizeof(textures));
    bool was_held = material == 0 || end_locked(material);
    for (int i = 0; was_held && i < material_maps; i++) {
        if (textures[i] != 0 && !end_locked(textures[i])) maps[i].texture.id = rlGetTextureIdDefault();
    }
    iron_mutex_unlock(&resource_lock);
    if (!was_held) iron_panic_unloaded_resource("Material", "Material.unload");
}

/* raylib keeps the location table of the shader of Draw.begin_shader_mode
 * until end_shader_mode: a shader unloaded between the two ends the mode. */
static int64_t shader_mode_number;

static void leave_shader_mode(int64_t number) {
    if (number == 0 || number != shader_mode_number) return;
    shader_mode_number = 0;
    if (IsWindowReady()) EndShaderMode();
}

/* Between the two layouts. rl_x gives raylib's struct for a value of the
 * program and iron_x the value for raylib's struct with a number; hold_x
 * takes over what a load returned. iron_raylib_layout.c checks that the
 * fields before `_held` lie where raylib has them. */

static Image rl_image(const struct Iron_Image *v) {
    Image r;
    memcpy(&r, v, sizeof(r));
    return r;
}
static struct Iron_Image iron_image(Image r, int64_t held) {
    struct Iron_Image v = {0};
    memcpy(&v, &r, sizeof(r));
    v._held = held;
    return v;
}
static struct Iron_Image hold_image(Image r) { return iron_image(r, r.data ? new_resource() : 0); }

static Texture rl_texture(const struct Iron_Texture *v) {
    Texture r;
    memcpy(&r, v, sizeof(r));
    return r;
}
static struct Iron_Texture iron_texture(Texture r, int64_t held) {
    struct Iron_Texture v = {0};
    memcpy(&v, &r, sizeof(r));
    v._held = held;
    return v;
}
static struct Iron_Texture hold_texture(Texture r) { return iron_texture(r, r.id ? new_resource() : 0); }

static RenderTexture rl_rendertexture(const struct Iron_RenderTexture *v) {
    return (RenderTexture){.id = v->id, .texture = rl_texture(&v->texture), .depth = rl_texture(&v->depth)};
}
static struct Iron_RenderTexture hold_rendertexture(RenderTexture r) {
    int64_t held = r.id ? new_resource() : 0;
    return (struct Iron_RenderTexture){.id = r.id, .texture = iron_texture(r.texture, held),
                                       .depth = iron_texture(r.depth, held)};
}

static GlyphInfo rl_glyphinfo(const struct Iron_GlyphInfo *v) {
    return (GlyphInfo){.value = v->value, .offsetX = v->offsetX, .offsetY = v->offsetY,
                       .advanceX = v->advanceX, .image = rl_image(&v->image)};
}
static struct Iron_GlyphInfo hold_glyphinfo(GlyphInfo r) {
    return (struct Iron_GlyphInfo){.value = r.value, .offsetX = r.offsetX, .offsetY = r.offsetY,
                                   .advanceX = r.advanceX, .image = hold_image(r.image)};
}

static Font rl_font(const struct Iron_Font *v) {
    return (Font){.baseSize = v->baseSize, .glyphCount = v->glyphCount, .glyphPadding = v->glyphPadding,
                  .texture = rl_texture(&v->texture), .recs = v->_recs, .glyphs = v->_glyphs};
}
static struct Iron_Font hold_font(Font r) {
    int64_t held = 0;
    if (r.glyphs || r.texture.id) {
        held = r.glyphs && r.glyphs == GetFontDefault().glyphs ? default_resource(&default_font_number) : new_resource();
    }
    return (struct Iron_Font){.baseSize = r.baseSize, .glyphCount = r.glyphCount, .glyphPadding = r.glyphPadding,
                              .texture = iron_texture(r.texture, held), ._recs = r.recs, ._glyphs = r.glyphs};
}

static Mesh rl_mesh(const struct Iron_Mesh *v) {
    Mesh r;
    memcpy(&r, v, sizeof(r));
    return r;
}
static struct Iron_Mesh iron_mesh(Mesh r, int64_t held) {
    struct Iron_Mesh v = {0};
    memcpy(&v, &r, sizeof(r));
    v._held = held;
    return v;
}
static struct Iron_Mesh hold_mesh(Mesh r) {
    return iron_mesh(r, r.vertexCount || r.vertices || r.vboId || r.vaoId ? new_resource() : 0);
}

static Shader rl_shader(const struct Iron_Shader *v) { return (Shader){.id = v->id, .locs = v->_locs}; }
static struct Iron_Shader iron_shader(Shader r, int64_t held) {
    return (struct Iron_Shader){.id = r.id, ._locs = r.locs, ._held = held};
}
/* The address of raylib's table means nothing once the window is closed. */
static bool is_default_shader(Shader r) { return IsWindowReady() && r.locs == rlGetShaderLocsDefault(); }
static struct Iron_Shader hold_shader(Shader r) {
    if (!r.id && !r.locs) return iron_shader(r, 0);
    return iron_shader(r, is_default_shader(r) ? default_resource(&default_shader_number) : new_resource());
}

static Material rl_material(const struct Iron_Material *v) {
    Material r = {.shader = rl_shader(&v->shader), .maps = v->_maps};
    memcpy(r.params, v->params, sizeof(r.params));
    return r;
}
static struct Iron_Material iron_material(Material r, int64_t held) {
    struct Iron_Material v = {.shader = is_default_shader(r.shader) ? hold_shader(r.shader) : iron_shader(r.shader, held),
                              ._maps = r.maps, ._held = held};
    memcpy(v.params, r.params, sizeof(r.params));
    return v;
}
static struct Iron_Material hold_material(Material r) { return iron_material(r, r.maps ? new_resource() : 0); }

static Model rl_model(const struct Iron_Model *v) {
    Model r;
    memcpy(&r, v, sizeof(r));
    return r;
}
static struct Iron_Model iron_model(Model r, int64_t held) {
    struct Iron_Model v = {0};
    memcpy(&v, &r, sizeof(r));
    v._held = held;
    return v;
}
static struct Iron_Model hold_model(Model r) { return iron_model(r, r.meshes || r.materials ? new_resource() : 0); }

static ModelAnimation rl_modelanimation(const struct Iron_ModelAnimation *v) {
    ModelAnimation r;
    memcpy(&r, v, sizeof(r));
    return r;
}
static struct Iron_ModelAnimation hold_modelanimation(ModelAnimation r) {
    struct Iron_ModelAnimation v = {0};
    memcpy(&v, &r, sizeof(r));
    v._held = r.keyframePoses ? new_resource() : 0;
    return v;
}

static Wave rl_wave(const struct Iron_Wave *v) {
    Wave r;
    memcpy(&r, v, sizeof(r));
    return r;
}
static struct Iron_Wave hold_wave(Wave r) {
    struct Iron_Wave v = {0};
    memcpy(&v, &r, sizeof(r));
    v._held = r.data ? new_resource() : 0;
    return v;
}

static AudioStream rl_audiostream(const struct Iron_AudioStream *v) {
    AudioStream r;
    memcpy(&r, v, sizeof(r));
    return r;
}
static struct Iron_AudioStream iron_audiostream(AudioStream r, int64_t held) {
    struct Iron_AudioStream v = {0};
    memcpy(&v, &r, sizeof(r));
    v._held = held;
    return v;
}
static struct Iron_AudioStream hold_audiostream(AudioStream r) {
    return iron_audiostream(r, r.buffer ? new_resource() : 0);
}

static Sound rl_sound(const struct Iron_Sound *v) {
    return (Sound){.stream = rl_audiostream(&v->stream), .frameCount = v->frameCount};
}
static struct Iron_Sound hold_sound(Sound r) {
    return (struct Iron_Sound){.stream = hold_audiostream(r.stream), .frameCount = r.frameCount};
}

static Music rl_music(const struct Iron_Music *v) {
    return (Music){.stream = rl_audiostream(&v->stream), .frameCount = v->frameCount, .looping = v->looping,
                   .ctxType = v->ctxType, .ctxData = v->_ctxData};
}
static struct Iron_Music iron_music(Music r, int64_t held) {
    return (struct Iron_Music){.stream = iron_audiostream(r.stream, held), .frameCount = r.frameCount,
                               .looping = r.looping, .ctxType = r.ctxType, ._ctxData = r.ctxData};
}
static struct Iron_Music hold_music(Music r) {
    return iron_music(r, r.stream.buffer || r.ctxData ? new_resource() : 0);
}

/* The number of a value of each type. */
#define HELD_Image(v)          (v)->_held
#define HELD_Texture(v)        (v)->_held
#define HELD_RenderTexture(v)  (v)->texture._held
#define HELD_Font(v)           (v)->texture._held
#define HELD_Mesh(v)           (v)->_held
#define HELD_Shader(v)         (v)->_held
#define HELD_Material(v)       (v)->_held
#define HELD_Model(v)          (v)->_held
#define HELD_ModelAnimation(v) (v)->_held
#define HELD_Wave(v)           (v)->_held
#define HELD_AudioStream(v)    (v)->_held
#define HELD_Sound(v)          (v)->stream._held
#define HELD_Music(v)          (v)->stream._held

/* RL_USE(Image, image, src, img, "Image.copy"): declares `Image src`, the
 * struct of the value `img` points at, for the rest of the block, and stops
 * the program when it was freed. RL_TAKE is the same for a call that frees
 * it or gives it back changed under a new number; RL_TRY is for a question
 * whose answer about a freed resource is false. */
#define RL_USE(type, convert, name, value, call) \
    __attribute__((cleanup(end_use))) const int64_t name##_use = begin_use(HELD_##type(value), #type, call); \
    (void)name##_use; \
    type name = rl_##convert(value)
#define RL_TRY(type, convert, name, value) \
    __attribute__((cleanup(end_use))) const int64_t name##_use = begin_use(HELD_##type(value), #type, NULL); \
    if (name##_use < 0) return false; \
    type name = rl_##convert(value)
#define RL_TAKE(type, convert, name, value, call) \
    end_resource(HELD_##type(value), #type, call); \
    type name = rl_##convert(value)

/* A call that needs the window stops the program when none is open, with
 * a message naming the call (iron_panic_no_window). raylib keeps its OpenGL
 * state, the window handle and the default font only between InitWindow
 * and CloseWindow: outside it they are null (before) or freed (after), and
 * raylib does not check. Which shims carry the guard is not a matter of
 * taste: tests/raylib/check_window_guards.py derives it from the call
 * graph of the vendored raylib and fails when a shim that reaches that
 * state has no guard. A load into the GPU is one of them (#1938): raylib
 * only logs a warning and gives an invalid handle. Fonts, which also serve
 * the drawing into an Image, unloading and queries are left to raylib's
 * own handling (docs/raylib.md, "Without a window"). */
#define IRON_RL_NEED_WINDOW(call) \
    do { if (!IsWindowReady()) iron_panic_no_window(call); } while (0)

/* A count of items that comes next to a list: the program's number, never
 * more than the list holds, and 0 for a negative number or an empty list
 * (#1944). raylib is given the list's pointer and this count and reads
 * that many items. */
static int iron_rl_count_in_list(int64_t list_count, int64_t wanted) {
    if (list_count <= 0 || wanted <= 0) return 0;
    if (wanted > list_count) wanted = list_count;
    return wanted > INT32_MAX ? INT32_MAX : (int)wanted;
}

/* The same for the `data_size` of a list of bytes. */
static int iron_rl_bytes_in_list(int64_t list_count, int64_t wanted) {
    return iron_rl_count_in_list(list_count, wanted);
}

/* raylib takes the length of a buffer as int. A list longer than INT_MAX
 * cannot be described to it: cast, its length is negative or a small
 * number. The shims that pass a whole list refuse such a list. */
static bool iron_rl_list_fits_int(int64_t list_count) {
    return list_count >= 0 && list_count <= INT32_MAX;
}

/* ── Why a call failed (#1888) ────────────────────────────────────────
 *
 * raylib answers a failure with an empty struct, one of its defaults or
 * `false`, and says why in its log. A shim that can fail (`_load`,
 * `_export`, ...) leaves the reason here, one per thread, and the method of
 * raylib.iron that called it reads it at once and returns a RaylibError.
 * The reason comes from three places:
 *
 * - The file. raylib is given functions that read and write with the
 *   runtime (`Iron_io__read`, `Iron_io__write`), which know the cause; the
 *   first file that failed in a call is kept, whichever file it was.
 * - raylib's log: `iron_raylib_log` hears each message before the level the
 *   program set takes it out, and keeps the warnings of the call.
 * - What the shim itself refuses. */

enum {  /* RaylibFailure._error in raylib.iron has the same numbers */
    FAILED_NOTHING = 0,
    FAILED_FILE = 1,
    FAILED_UNSUPPORTED = 2,
    FAILED_DECODE = 3,
    FAILED_EMPTY = 4,
    FAILED_GPU = 5,
    FAILED_COMPILE = 6,
    FAILED_LINK = 7,
    FAILED_PLATFORM = 8,
    FAILED_REJECTED = 9,
    FAILED_AUDIO_NOT_READY = 10,
    FAILED_AUDIO_INIT = 11,
    FAILED_AUDIO_BUFFER = 12,
    FAILED_NO_SLOT = 13,
};

typedef struct {
    bool    listening;      /* a shim that can fail is at work */
    char   *heard;          /* the warnings of raylib, one a line */
    size_t  heard_length, heard_room;
    char   *file;           /* the first file that could not be read or written */
    int64_t file_code, file_errno, file_count;
    int64_t code, number;   /* the failure the program is told of */
    char   *path, *text, *detail;
} Failure;
static _Thread_local Failure failure;

static char *copy_text(const char *text) {
    size_t size = strlen(text) + 1;
    char *copy = malloc(size);
    if (!copy) iron_oom_abort("the reason of a raylib failure");
    memcpy(copy, text, size);
    return copy;
}

static void clear_failure(void) {
    free(failure.heard);
    free(failure.file);
    free(failure.path);
    free(failure.text);
    free(failure.detail);
    failure = (Failure){0};
}

/* Called by TraceLog of the vendored rcore.c. */
void iron_raylib_log(int level, const char *format, va_list args) {
    if (!failure.listening || level < LOG_WARNING || !format) return;
    /* What raylib does instead of the font, which the binding does not. */
    if (strstr(format, "Using default font")) return;
    va_list again;
    va_copy(again, args);
    int length = vsnprintf(NULL, 0, format, again);
    va_end(again);
    if (length < 0) return;
    size_t need = failure.heard_length + (size_t)length + 2;
    if (need > failure.heard_room) {
        size_t room = need < 256 ? 256 : need * 2;
        char *grown = realloc(failure.heard, room);
        if (!grown) iron_oom_abort("the reason of a raylib failure");
        failure.heard = grown;
        failure.heard_room = room;
    }
    if (failure.heard_length > 0) failure.heard[failure.heard_length++] = '\n';
    va_copy(again, args);
    vsnprintf(failure.heard + failure.heard_length, (size_t)length + 1, format, again);
    va_end(again);
    failure.heard_length += (size_t)length;
}

static const char *heard(void) { return failure.heard ? failure.heard : ""; }
static bool heard_text(const char *text) { return strstr(heard(), text) != NULL; }

/* What the last message with `mark` in it says after the mark, up to the end
 * of what was heard: a compiler's log has several lines. */
static const char *heard_after(const char *mark) {
    const char *found = NULL;
    for (const char *at = heard(); (at = strstr(at, mark)) != NULL; at += strlen(mark)) found = at + strlen(mark);
    return found;
}

static bool file_ok(const char *path) {
    int64_t code = Iron_filehandle__error_code();
    if (code == 0) return true;
    if (failure.listening && !failure.file) {
        failure.file = copy_text(path);
        failure.file_code = code;
        failure.file_errno = Iron_filehandle__error_errno();
        failure.file_count = Iron_filehandle__error_count();
    }
    return false;
}

/* raylib counts the bytes of a file in int. */
static bool read_whole_file(const char *path, Iron_String *bytes) {
    Iron_String name = iron_string_from_cstr(path, strlen(path));
    *bytes = Iron_io__read(name, INT32_MAX);
    bool ok = file_ok(path);
    iron_string_release(&name);
    if (!ok) {
        TraceLog(LOG_WARNING, "FILEIO: [%s] Failed to open file", path);
    } else if (iron_string_byte_len(bytes) == 0) {
        TraceLog(LOG_WARNING, "FILEIO: [%s] The file is empty", path);
    } else {
        TraceLog(LOG_INFO, "FILEIO: [%s] File loaded successfully", path);
        return true;
    }
    iron_string_release(bytes);
    return false;
}

static unsigned char *load_file_data(const char *path, int *size) {
    *size = 0;
    Iron_String bytes;
    if (!read_whole_file(path, &bytes)) return NULL;
    size_t length = iron_string_byte_len(&bytes);
    unsigned char *data = RL_MALLOC(length);
    if (!data) iron_oom_abort("reading a file for raylib");
    memcpy(data, iron_string_cstr(&bytes), length);
    *size = (int)length;
    iron_string_release(&bytes);
    return data;
}

static char *load_file_text(const char *path) {
    Iron_String bytes;
    if (!read_whole_file(path, &bytes)) return NULL;
    size_t length = iron_string_byte_len(&bytes), kept = 0;
    const char *from = iron_string_cstr(&bytes);
    char *text = RL_MALLOC(length + 1);
    if (!text) iron_oom_abort("reading a file for raylib");
    for (size_t i = 0; i < length; i++) {
#ifdef _WIN32  /* as a file opened as text */
        if (from[i] == '\r' && i + 1 < length && from[i + 1] == '\n') continue;
#endif
        text[kept++] = from[i];
    }
    text[kept] = '\0';
    iron_string_release(&bytes);
    return text;
}

static bool write_whole_file(const char *path, const void *data, size_t size) {
    Iron_String name = iron_string_from_cstr(path, strlen(path));
    Iron_String bytes = iron_string_from_cstr(size ? data : "", size);
    Iron_io__write(name, bytes);
    bool ok = file_ok(path);
    iron_string_release(&name);
    iron_string_release(&bytes);
    if (ok) TraceLog(LOG_INFO, "FILEIO: [%s] File saved successfully", path);
    else TraceLog(LOG_WARNING, "FILEIO: [%s] Failed to write file", path);
    return ok;
}

static bool save_file_data(const char *path, void *data, int size) {
    return size >= 0 && write_whole_file(path, data, (size_t)size);
}
static bool save_file_text(const char *path, const char *text) {
    return write_whole_file(path, text, strlen(text));
}

static iron_once_t files_once = IRON_ONCE_INIT;
static void give_raylib_files(void) {
    SetLoadFileDataCallback(load_file_data);
    SetLoadFileTextCallback(load_file_text);
    SetSaveFileDataCallback(save_file_data);
    SetSaveFileTextCallback(save_file_text);
}

/* Starts a call that can fail. It ends with one of the next functions: with
 * `succeed`, or with a `fail` that says why. */
static void attempt(void) {
    iron_once(&files_once, give_raylib_files);
    clear_failure();
    failure.listening = true;
}

static void succeed(void) { clear_failure(); }

/* `path`, `text` and `detail` may lie in what was heard. */
static void fail_with(int64_t code, const char *path, const char *text, const char *detail, int64_t number) {
    Failure said = {.code = code, .number = number, .path = path ? copy_text(path) : NULL,
                    .text = text ? copy_text(text) : NULL, .detail = detail ? copy_text(detail) : NULL};
    clear_failure();
    failure = said;
}
static void fail(int64_t code, const char *text) { fail_with(code, NULL, text, NULL, 0); }

/* A lookup: the method that asked returns null when nothing was found. */
static bool found(bool there) {
    if (there) clear_failure();
    else fail(FAILED_EMPTY, NULL);
    return there;
}
static int32_t found_int32(bool there, int64_t value) { return found(there) ? (int32_t)value : 0; }
/* A copy of raylib's text; none for NULL. */
static Iron_String found_text(const char *text) {
    return found(text != NULL) ? iron_string_from_cstr(text, strlen(text)) : iron_string_from_literal("", 0);
}

/* The programs' numbers that raylib indexes with, or does not check: one
 * outside its range stops the program, as the index of a list does (#1888). */
static void in_range(const char *call, const char *what, int64_t value, int64_t low, int64_t high) {
    if (value < low || value > high) iron_panic_argument_range(call, what, value, low, high);
}

static void fail_file(void) {
    int64_t code = failure.file_code, number = failure.file_errno, count = failure.file_count;
    fail_with(FAILED_FILE, failure.file, NULL, NULL, 0);
    iron_io_error_set(code, (int)number, count);  /* __io_error reads it */
}

static const char *extension_of(const char *path) {
    const char *dot = GetFileExtension(path);
    return dot ? dot : "";
}

static void fail_unsupported(const char *path, const char *extension) {
    fail_with(FAILED_UNSUPPORTED, path, extension, NULL, 0);
}

/* A file, or the bytes of one (`path` is then empty), gave nothing. */
static void fail_load(const char *path, const char *extension) {
    if (failure.file) fail_file();
    else if (heard_text("format not supported")) fail_unsupported(path, extension);
    else fail_with(FAILED_DECODE, path, failure.heard ? heard() : "raylib gives no reason", NULL, 0);
}

/* A file was written, or not. raylib answers true for some that were not. */
static bool end_write(bool written, const char *path) {
    if (failure.file) fail_file();
    else if (written) succeed();
    else if (heard_text("requested not supported")) fail_unsupported(path, extension_of(path));
    else fail(FAILED_REJECTED, failure.heard ? heard() : "there is nothing to write");
    return failure.code == FAILED_NOTHING;
}

/* For a loader of raylib that opens the file by itself. */
static bool can_read(const char *path) {
    Iron_String name = iron_string_from_cstr(path, strlen(path));
    Iron_String first = Iron_io__read_range(name, 0, 1);
    bool ok = file_ok(path);
    iron_string_release(&first);
    iron_string_release(&name);
    return ok;
}

/* raylib compares the type of data in memory letter by letter. */
static const char *lower_type(Iron_String type, char lower[16]) {
    const char *text = iron_string_cstr(&type);
    size_t i = 0;
    for (; text && text[i] && i < 15; i++) lower[i] = text[i] >= 'A' && text[i] <= 'Z' ? (char)(text[i] + 32) : text[i];
    lower[i] = '\0';
    return text && text[i] ? "" : lower;
}

static bool same_type(const char *type, const char *lower) {
    for (; *type && *lower; type++, lower++) {
        if ((*type >= 'A' && *type <= 'Z' ? *type + 32 : *type) != *lower) return false;
    }
    return *type == *lower;
}

/* The bytes of a list for a loader that counts them in int. */
static bool list_bytes(Iron_List_uint8_t list) {
    if (list.count > 0 && list.items && iron_rl_list_fits_int(list.count)) return true;
    if (list.count <= 0) fail_with(FAILED_DECODE, "", "there are no bytes", NULL, 0);
    else fail_with(FAILED_DECODE, "", "there are more bytes than raylib can count", NULL, 0);
    return false;
}

static Iron_String take_failure_text(char **text) {
    Iron_String taken = iron_string_from_cstr(*text ? *text : "", *text ? strlen(*text) : 0);
    free(*text);
    *text = NULL;
    return taken;
}

int64_t     Iron_raylibfailure__code(void)   { return failure.code; }
int64_t     Iron_raylibfailure__number(void) { return failure.number; }
Iron_String Iron_raylibfailure__path(void)   { return take_failure_text(&failure.path); }
Iron_String Iron_raylibfailure__text(void)   { return take_failure_text(&failure.text); }
Iron_String Iron_raylibfailure__detail(void) { return take_failure_text(&failure.detail); }

/* Unattended runs (docs/raylib.md, "Running without a person"). Two
 * environment variables, read once when the window opens, let a program
 * with an ordinary `while not Window.should_close()` loop be run by a
 * test: IRON_RAYLIB_EXIT_AFTER_FRAMES=N makes Window.should_close() true
 * once N frames have been drawn, and IRON_RAYLIB_SCREENSHOT=path writes
 * frame N to that PNG. The frame is read back in Draw.end() before the
 * buffers are swapped, so the picture is exactly what the program drew:
 * after the swap the back buffer is undefined. With neither variable set
 * nothing here runs. */
static int32_t s_iron_rl_exit_after = 0;      /* 0: not an unattended run */
static int32_t s_iron_rl_frames_drawn = 0;
static const char *s_iron_rl_screenshot = NULL;

static void iron_rl_unattended_init(void) {
    s_iron_rl_exit_after = 0;
    s_iron_rl_frames_drawn = 0;
    s_iron_rl_screenshot = NULL;
    const char *frames = getenv("IRON_RAYLIB_EXIT_AFTER_FRAMES");
    const char *shot = getenv("IRON_RAYLIB_SCREENSHOT");
    if (frames && *frames) {
        char *end = NULL;
        long n = strtol(frames, &end, 10);
        if (end && *end == '\0' && n > 0 && n <= INT32_MAX) {
            s_iron_rl_exit_after = (int32_t)n;
        } else {
            TraceLog(LOG_WARNING, "IRON: IRON_RAYLIB_EXIT_AFTER_FRAMES=%s is not a "
                                  "positive frame count and is ignored", frames);
        }
    }
    if (shot && *shot) {
        s_iron_rl_screenshot = shot;
        if (s_iron_rl_exit_after == 0) s_iron_rl_exit_after = 1;
    }
}

/* Called by Draw.end() with the frame complete and not yet swapped. */
static void iron_rl_unattended_frame(void) {
    if (s_iron_rl_exit_after == 0) return;
    if (s_iron_rl_frames_drawn < INT32_MAX) s_iron_rl_frames_drawn++;
    if (s_iron_rl_frames_drawn != s_iron_rl_exit_after || !s_iron_rl_screenshot) return;
    rlDrawRenderBatchActive();
    Image frame = LoadImageFromScreen();
    if (!frame.data || !ExportImage(frame, s_iron_rl_screenshot)) {
        TraceLog(LOG_WARNING, "IRON: could not write IRON_RAYLIB_SCREENSHOT=%s",
                 s_iron_rl_screenshot);
    }
    UnloadImage(frame);
}

bool Iron_window__init(int32_t w, int32_t h, Iron_String title) {
    /* iron_string_cstr yields a NUL-terminated const char * into the
     * Iron-owned string buffer. raylib copies the title into its own
     * storage via strdup internally, so we do not need to keep the
     * pointer alive past this call. */
    attempt();
    InitWindow((int)w, (int)h, iron_string_cstr(&title));
    if (IsWindowReady()) {
        succeed();
        iron_rl_unattended_init();
        return true;
    }
    /* The step is raylib's message before "Failed to initialize platform",
     * and the cause what GLFW told raylib's error callback, if it did. */
    char step[256] = "raylib could not open the window", cause[512] = "";
    int number = 0;
    const char *glfw = heard_after("GLFW: Error: ");
    if (glfw) {
        number = atoi(glfw);
        const char *text = strstr(glfw, "Description: ");
        if (text) snprintf(cause, sizeof(cause), "%.*s", (int)strcspn(text + 13, "\n"), text + 13);
    }
    for (const char *line = heard(); *line; line += strcspn(line, "\n"), line += *line == '\n') {
        size_t length = strcspn(line, "\n");
        if (strncmp(line, "GLFW: Error: ", 13) != 0 && strncmp(line, "SYSTEM: Failed to initialize platform", 37) != 0) {
            snprintf(step, sizeof(step), "%.*s", (int)length, line);
        }
    }
    fail_with(FAILED_PLATFORM, NULL, cause, step, number);
    return false;
}

void Iron_window_close(void) {
    /* With no window open there is nothing to close: raylib would free its
     * state a second time (after a close) or free what was never made
     * (before an init, or after one that failed). */
    if (!IsWindowReady()) return;
    end_default_resources();
    shader_mode_number = 0;
    CloseWindow();
}

bool Iron_window_should_close(void) {
    if (s_iron_rl_exit_after > 0 && s_iron_rl_frames_drawn >= s_iron_rl_exit_after) {
        return true;
    }
    return WindowShouldClose();
}

/* Window state queries (WIN-02) */

bool Iron_window_is_ready(void)      { return IsWindowReady();      }
bool Iron_window_is_fullscreen(void) { return IsWindowFullscreen(); }
bool Iron_window_is_hidden(void)     { return IsWindowHidden();     }
bool Iron_window_is_minimized(void)  { return IsWindowMinimized();  }
bool Iron_window_is_maximized(void)  { return IsWindowMaximized();  }
/* raylib keeps only "lost the focus", which nothing sets without a window. */
bool Iron_window_is_focused(void)    { return IsWindowReady() && IsWindowFocused(); }
bool Iron_window_is_resized(void)    { return IsWindowResized();    }

/* Window state toggles (WIN-03) */

void Iron_window_toggle_fullscreen(void)          { IRON_RL_NEED_WINDOW("Window.toggle_fullscreen"); ToggleFullscreen();         }
void Iron_window_toggle_borderless_windowed(void) { IRON_RL_NEED_WINDOW("Window.toggle_borderless_windowed"); ToggleBorderlessWindowed(); }
void Iron_window_maximize(void)                   { IRON_RL_NEED_WINDOW("Window.maximize"); MaximizeWindow();           }
void Iron_window_minimize(void)                   { IRON_RL_NEED_WINDOW("Window.minimize"); MinimizeWindow();           }
void Iron_window_restore(void)                    { IRON_RL_NEED_WINDOW("Window.restore"); RestoreWindow();            }

/* raylib takes a set of flags as one number, the binding as a list. */
static unsigned int combined_flags(const uint32_t *flags, int64_t count) {
    unsigned int all = 0;
    for (int64_t i = 0; i < count; i++) all |= flags[i];
    return all;
}

void Iron_window_set_state(Iron_List_Iron_ConfigFlags flags) {
    IRON_RL_NEED_WINDOW("Window.set_state");
    SetWindowState(combined_flags(flags.items, flags.count));
}

void Iron_window_clear_state(Iron_List_Iron_ConfigFlags flags) {
    IRON_RL_NEED_WINDOW("Window.clear_state");
    ClearWindowState(combined_flags(flags.items, flags.count));
}

bool Iron_window_is_state(uint32_t flag) {
    return IsWindowState((unsigned int)flag);
}

/* Window runtime properties (WIN-04) */

void Iron_window_set_icon(const struct Iron_Image *image) {
    IRON_RL_NEED_WINDOW("Window.set_icon");
    RL_USE(Image, image, icon, image, "Window.set_icon");
    SetWindowIcon(icon);
}

void Iron_window_set_icons(Iron_List_Iron_Image images) {
    IRON_RL_NEED_WINDOW("Window.set_icons");
    int count = images.items && images.count > 0 && images.count <= INT32_MAX ? (int)images.count : 0;
    Image *icons = count > 0 ? calloc((size_t)count, sizeof(Image)) : NULL;
    int64_t *uses = count > 0 ? calloc((size_t)count, sizeof(int64_t)) : NULL;
    if (count > 0 && (!icons || !uses)) iron_oom_abort("Window.set_icons");
    /* An image that did not load has no pixels; without one that has, the
     * window gets its default icon, as from set_icon. */
    int loaded = 0;
    for (int i = 0; i < count; i++) {
        uses[i] = begin_use(images.items[i]._held, "Image", "Window.set_icons");
        Image icon = rl_image(&images.items[i]);
        if (icon.data) icons[loaded++] = icon;
    }
    SetWindowIcons(icons, loaded);
    for (int i = 0; i < count; i++) end_use(&uses[i]);
    free(uses);
    free(icons);
}

void Iron_window_set_title(Iron_String title) {
    IRON_RL_NEED_WINDOW("Window.set_title");
    SetWindowTitle(iron_string_cstr(&title));
}

void Iron_window_set_position(int32_t x, int32_t y) {
    IRON_RL_NEED_WINDOW("Window.set_position");
    SetWindowPosition((int)x, (int)y);
}

void Iron_window_set_monitor(int32_t monitor) {
    IRON_RL_NEED_WINDOW("Window.set_monitor");
    in_range("Window.set_monitor", "monitor", monitor, 0, (int64_t)GetMonitorCount() - 1);
    SetWindowMonitor((int)monitor);
}

void Iron_window_set_min_size(int32_t w, int32_t h) {
    IRON_RL_NEED_WINDOW("Window.set_min_size");
    SetWindowMinSize((int)w, (int)h);
}

void Iron_window_set_max_size(int32_t w, int32_t h) {
    IRON_RL_NEED_WINDOW("Window.set_max_size");
    SetWindowMaxSize((int)w, (int)h);
}

void Iron_window_set_size(int32_t w, int32_t h) {
    IRON_RL_NEED_WINDOW("Window.set_size");
    SetWindowSize((int)w, (int)h);
}

void Iron_window_set_opacity(float opacity) {
    IRON_RL_NEED_WINDOW("Window.set_opacity");
    SetWindowOpacity(opacity);
}

void Iron_window_set_focused(void) {
    IRON_RL_NEED_WINDOW("Window.set_focused");
    SetWindowFocused();
}

/* Screen and window geometry (WIN-05) */

int32_t Iron_window_get_screen_width(void)  { return (int32_t)GetScreenWidth();  }
int32_t Iron_window_get_screen_height(void) { return (int32_t)GetScreenHeight(); }
int32_t Iron_window_get_render_width(void)  { return (int32_t)GetRenderWidth();  }
int32_t Iron_window_get_render_height(void) { return (int32_t)GetRenderHeight(); }

struct Iron_Vector2 Iron_window_get_window_position(void) {
    Vector2 rl = GetWindowPosition();
    struct Iron_Vector2 out;
    memcpy(&out, &rl, sizeof(out));
    return out;
}

struct Iron_Vector2 Iron_window_get_window_scale_dpi(void) {
    Vector2 rl = GetWindowScaleDPI();
    struct Iron_Vector2 out;
    memcpy(&out, &rl, sizeof(out));
    return out;
}

/* Monitor enumeration (WIN-06) */

int32_t Iron_window_get_monitor_count(void)   { return (int32_t)GetMonitorCount();   }
int32_t Iron_window_get_current_monitor(void) { return (int32_t)GetCurrentMonitor(); }

/* GLFW has no monitors before the window is opened, and raylib answers 0
 * for a monitor there is not and for a number the system does not know. */
static bool is_monitor(int32_t monitor) { return monitor >= 0 && monitor < GetMonitorCount(); }

struct Iron_Vector2 Iron_window__get_monitor_position(int32_t monitor) {
    struct Iron_Vector2 out = {0};
    if (!found(is_monitor(monitor))) return out;
    Vector2 rl = GetMonitorPosition((int)monitor);
    memcpy(&out, &rl, sizeof(out));
    return out;
}

int32_t Iron_window__get_monitor_width(int32_t monitor) {
    int value = is_monitor(monitor) ? GetMonitorWidth((int)monitor) : 0;
    return found_int32(value > 0, value);
}
int32_t Iron_window__get_monitor_height(int32_t monitor) {
    int value = is_monitor(monitor) ? GetMonitorHeight((int)monitor) : 0;
    return found_int32(value > 0, value);
}
int32_t Iron_window__get_monitor_physical_width(int32_t monitor) {
    int value = is_monitor(monitor) ? GetMonitorPhysicalWidth((int)monitor) : 0;
    return found_int32(value > 0, value);
}
int32_t Iron_window__get_monitor_physical_height(int32_t monitor) {
    int value = is_monitor(monitor) ? GetMonitorPhysicalHeight((int)monitor) : 0;
    return found_int32(value > 0, value);
}
int32_t Iron_window__get_monitor_refresh_rate(int32_t monitor) {
    int value = is_monitor(monitor) ? GetMonitorRefreshRate((int)monitor) : 0;
    return found_int32(value > 0, value);
}

/* GetMonitorName returns a GLFW-internal buffer pointer that may be
 * clobbered on subsequent calls. Copy into Iron-managed string via
 * iron_string_from_cstr for stable lifetime. */
Iron_String Iron_window__get_monitor_name(int32_t monitor) {
    return found_text(is_monitor(monitor) ? GetMonitorName((int)monitor) : NULL);
}

/* Clipboard (WIN-07) */

/* GetClipboardText returns a GLFW-internal pointer that may be
 * overwritten on the next clipboard call. Copy into Iron-managed
 * string. Same safety pattern as GetMonitorName. */
Iron_String Iron_window__get_clipboard_text(void) { return found_text(GetClipboardText()); }

void Iron_window_set_clipboard_text(Iron_String text) {
    IRON_RL_NEED_WINDOW("Window.set_clipboard_text");
    SetClipboardText(iron_string_cstr(&text));
}

/* GetClipboardImage — first >16-byte struct-by-value return in
 * Phase 61. Iron_Image is byte-compatible with raylib Image
 * (Plan 60-03 _Static_assert grid). memcpy into Iron_Image and
 * return by value. */
struct Iron_Image Iron_window__get_clipboard_image(void) {
    Image rl = GetClipboardImage();
    found(rl.data != NULL);
    return hold_image(rl);
}

/* Screenshot (WIN-09) */

bool Iron_window__take_screenshot(Iron_String filename) {
    IRON_RL_NEED_WINDOW("Window.take_screenshot");
    attempt();
    const char *file = iron_string_cstr(&filename);
    TakeScreenshot(file);
    /* raylib says that the file is there, not that it was written. */
    return end_write(!heard_text("Failed to export image") && !heard_text("malicious"), file);
}

/* An image read back from the GPU. */
static struct Iron_Image read_image(Image image) {
    if (image.data) succeed();
    else fail(FAILED_GPU, failure.heard ? heard() : "the pixels could not be read back");
    return image.data ? hold_image(image) : (struct Iron_Image){0};
}

static struct Iron_Image image_from_screen(void) {
    attempt();
    return read_image(LoadImageFromScreen());
}

/* Screen-to-Image (WIN-09 second clause) — captures the current
 * framebuffer into a CPU-side Image by value. Must be called
 * between Draw.begin() and Draw.end() in the frame loop once
 * Phase 63 lands those; Phase 61's FFI wrapper just proves the
 * binding works. Caller owns the returned Image and is responsible
 * for unloading it when done. */
struct Iron_Image Iron_window__load_image_from_screen(void) {
    IRON_RL_NEED_WINDOW("Window.load_image_from_screen");
    return image_from_screen();
}

/* Config flags + trace log + event waiting (WIN-08, WIN-10) */

void Iron_window_set_config_flags(Iron_List_Iron_ConfigFlags flags) {
    SetConfigFlags(combined_flags(flags.items, flags.count));
}

void Iron_window_set_trace_log_level(int32_t level) {
    SetTraceLogLevel((int)level);
}

void Iron_window_enable_event_waiting(void)  { EnableEventWaiting();  }
void Iron_window_disable_event_waiting(void) { DisableEventWaiting(); }

/* Cursor (WIN-11) */

void Iron_window_show_cursor(void)         { IRON_RL_NEED_WINDOW("Window.show_cursor"); ShowCursor();              }
void Iron_window_hide_cursor(void)         { IRON_RL_NEED_WINDOW("Window.hide_cursor"); HideCursor();              }
bool Iron_window_is_cursor_hidden(void)    { return IsCursorHidden();   }
void Iron_window_enable_cursor(void)       { IRON_RL_NEED_WINDOW("Window.enable_cursor"); EnableCursor();            }
void Iron_window_disable_cursor(void)      { IRON_RL_NEED_WINDOW("Window.disable_cursor"); DisableCursor();           }
bool Iron_window_is_cursor_on_screen(void) { return IsCursorOnScreen(); }

void Iron_window_set_mouse_cursor(int32_t cursor) {
    IRON_RL_NEED_WINDOW("Window.set_mouse_cursor");
    SetMouseCursor((int)cursor);
}

/* Frame loop (WIN-12) */

void Iron_window_set_target_fps(int32_t fps) {
    SetTargetFPS((int)fps);
}

int32_t Iron_window_get_fps(void) {
    return (int32_t)GetFPS();
}

float Iron_window_get_frame_time(void) {
    return GetFrameTime();
}

double Iron_window_get_time(void) {
    return GetTime();
}

/* URL (WIN-13) */
bool Iron_window__open_url(Iron_String url) {
    attempt();
    OpenURL(iron_string_cstr(&url));
    if (failure.heard) fail(FAILED_REJECTED, heard());
    else succeed();
    return failure.code == FAILED_NOTHING;
}

/* Wait (FILE-07) */
void Iron_window_wait_time(double seconds) {
    IRON_RL_NEED_WINDOW("Window.wait_time");
    WaitTime(seconds);
}

/* ── Input (Phase 62) ─────────────────────────────────────────────── */

/* Keyboard (INPUT-01, INPUT-02, INPUT-03) */

bool Iron_keyboard_is_pressed(int32_t key)        { return IsKeyPressed((int)key);        }
bool Iron_keyboard_is_pressed_repeat(int32_t key) { return IsKeyPressedRepeat((int)key);  }
bool Iron_keyboard_is_down(int32_t key)           { return IsKeyDown((int)key);           }
bool Iron_keyboard_is_released(int32_t key)       { return IsKeyReleased((int)key);       }
bool Iron_keyboard_is_up(int32_t key)             { return IsKeyUp((int)key);             }

/* GetKeyPressed returns 0 when the queue is empty, or a KEY_* ordinal
 * (32..348) otherwise. Iron's KeyboardKey enum defines NULL=0 and every
 * KEY_* in that range, so a direct (int32_t) cast at the FFI boundary
 * is safe — Iron-side, the user receives a typed KeyboardKey value
 * because the `func Keyboard.get_pressed() -> KeyboardKey` stub
 * declares the return type. This shim returns int32_t and Iron's
 * emit_c layer treats KeyboardKey as its underlying integer type. */
int32_t Iron_keyboard_get_pressed(void) {
    return (int32_t)GetKeyPressed();
}

/* GetCharPressed returns a Unicode codepoint (e.g. 'A' = 65, 'é' = 233)
 * or 0 when the queue is empty. NOT a KeyboardKey enum value — keep
 * as Int32 on the Iron side. */
int32_t Iron_keyboard_get_char_pressed(void) {
    return (int32_t)GetCharPressed();
}

/* NULL for a key that types nothing, and when no window is open. */
Iron_String Iron_keyboard__get_name(int32_t key) { return found_text(GetKeyName((int)key)); }

void Iron_keyboard_set_exit_key(int32_t key) {
    SetExitKey((int)key);
}

/* Mouse (INPUT-04, INPUT-05, INPUT-06, INPUT-07) */

bool Iron_mouse_is_button_pressed(int32_t button)  { return IsMouseButtonPressed((int)button);  }
bool Iron_mouse_is_button_down(int32_t button)     { return IsMouseButtonDown((int)button);     }
bool Iron_mouse_is_button_released(int32_t button) { return IsMouseButtonReleased((int)button); }
bool Iron_mouse_is_button_up(int32_t button)       { return IsMouseButtonUp((int)button);       }

int32_t Iron_mouse_get_x(void) { return (int32_t)GetMouseX(); }
int32_t Iron_mouse_get_y(void) { return (int32_t)GetMouseY(); }

/* Struct-by-value Vector2 returns — Phase 61 pattern. The
 * _Static_assert grid in iron_raylib_layout.c guarantees
 * Iron_Vector2 is byte-identical to raylib's Vector2, so the
 * field-copy is only a style convention. */
struct Iron_Vector2 Iron_mouse_get_position(void) {
    Vector2 v = GetMousePosition();
    struct Iron_Vector2 out;
    out.x = v.x;
    out.y = v.y;
    return out;
}

struct Iron_Vector2 Iron_mouse_get_delta(void) {
    Vector2 v = GetMouseDelta();
    struct Iron_Vector2 out;
    out.x = v.x;
    out.y = v.y;
    return out;
}

void Iron_mouse_set_position(int32_t x, int32_t y) {
    IRON_RL_NEED_WINDOW("Mouse.set_position");
    SetMousePosition((int)x, (int)y);
}

void Iron_mouse_set_offset(int32_t offset_x, int32_t offset_y) {
    SetMouseOffset((int)offset_x, (int)offset_y);
}

void Iron_mouse_set_scale(float scale_x, float scale_y) {
    SetMouseScale(scale_x, scale_y);
}

float Iron_mouse_get_wheel_move(void) {
    return GetMouseWheelMove();
}

struct Iron_Vector2 Iron_mouse_get_wheel_move_v(void) {
    Vector2 v = GetMouseWheelMoveV();
    struct Iron_Vector2 out;
    out.x = v.x;
    out.y = v.y;
    return out;
}

void Iron_mouse_set_cursor(int32_t cursor) {
    IRON_RL_NEED_WINDOW("Mouse.set_cursor");
    SetMouseCursor((int)cursor);
}

/* Gamepad (INPUT-08, INPUT-09, INPUT-10) */

/* raylib keeps one row per gamepad (MAX_GAMEPADS, 4), with
 * MAX_GAMEPAD_BUTTONS (32) buttons and MAX_GAMEPAD_AXES (8) axes in each,
 * and indexes them with the numbers it is given: GetGamepadAxisCount and
 * GetGamepadName with no check, the others with a check of the upper
 * bound only (#1944). A gamepad outside the table stops the program; one
 * of the table that is not connected has raylib's answers. */
enum { iron_rl_gamepads = 4, iron_rl_gamepad_buttons = 32, iron_rl_gamepad_axes = 8 };

static void gamepad_in_table(const char *call, int32_t gamepad) {
    in_range(call, "gamepad", gamepad, 0, iron_rl_gamepads - 1);
}

static bool gamepad_button_in_table(const char *call, int32_t gamepad, int32_t button) {
    gamepad_in_table(call, gamepad);
    return button >= 0 && button < iron_rl_gamepad_buttons;
}

bool Iron_gamepad_is_available(int32_t gamepad) {
    gamepad_in_table("Gamepad.is_available", gamepad);
    return IsGamepadAvailable((int)gamepad);
}

/* A copy of raylib's name for the gamepad, and the empty string where
 * raylib has none. GetGamepadName indexes raylib's table of MAX_GAMEPADS
 * (4) names with the number it is given, so a number outside it stops
 * here (#1923). */
Iron_String Iron_gamepad__get_name(int32_t gamepad) {
    gamepad_in_table("Gamepad.get_name", gamepad);
    return found_text(IsGamepadAvailable((int)gamepad) ? GetGamepadName((int)gamepad) : NULL);
}

bool Iron_gamepad_is_button_pressed(int32_t gamepad, int32_t button) {
    return gamepad_button_in_table("Gamepad.is_button_pressed", gamepad, button) &&
           IsGamepadButtonPressed((int)gamepad, (int)button);
}

bool Iron_gamepad_is_button_down(int32_t gamepad, int32_t button) {
    return gamepad_button_in_table("Gamepad.is_button_down", gamepad, button) &&
           IsGamepadButtonDown((int)gamepad, (int)button);
}

bool Iron_gamepad_is_button_released(int32_t gamepad, int32_t button) {
    return gamepad_button_in_table("Gamepad.is_button_released", gamepad, button) &&
           IsGamepadButtonReleased((int)gamepad, (int)button);
}

bool Iron_gamepad_is_button_up(int32_t gamepad, int32_t button) {
    return gamepad_button_in_table("Gamepad.is_button_up", gamepad, button) &&
           IsGamepadButtonUp((int)gamepad, (int)button);
}

/* GetGamepadButtonPressed returns 0 (UNKNOWN) when the queue is
 * empty, or a GamepadButton ordinal 1..17 otherwise. Every ordinal
 * in that range is defined in Iron's GamepadButton enum (Plan
 * 60-07). The Iron-side stub declares the return type as
 * GamepadButton; this shim returns int32_t and Iron's codegen
 * applies the typed cast at the call site. */
int32_t Iron_gamepad_get_button_pressed(void) {
    return (int32_t)GetGamepadButtonPressed();
}

int32_t Iron_gamepad_get_axis_count(int32_t gamepad) {
    gamepad_in_table("Gamepad.get_axis_count", gamepad);
    return (int32_t)GetGamepadAxisCount((int)gamepad);
}

float Iron_gamepad_get_axis_movement(int32_t gamepad, int32_t axis) {
    gamepad_in_table("Gamepad.get_axis_movement", gamepad);
    if (axis < 0 || axis >= iron_rl_gamepad_axes) {
        /* The resting value: a trigger rests at -1, a stick at 0. */
        return (axis == GAMEPAD_AXIS_LEFT_TRIGGER || axis == GAMEPAD_AXIS_RIGHT_TRIGGER) ? -1.0f : 0.0f;
    }
    return GetGamepadAxisMovement((int)gamepad, (int)axis);
}

bool Iron_gamepad__set_mappings(Iron_String mappings) {
    attempt();
    if (SetGamepadMappings(iron_string_cstr(&mappings)) != 0) {
        succeed();
        return true;
    }
    /* GLFW refuses nothing that is in the text; it has to be running. */
    fail(FAILED_REJECTED, IsWindowReady() ? "this platform takes no gamepad mappings"
                                          : "gamepad mappings are given once a window is open");
    return false;
}

void Iron_gamepad_set_vibration(int32_t gamepad, float left_motor, float right_motor, float duration) {
    gamepad_in_table("Gamepad.set_vibration", gamepad);
    SetGamepadVibration((int)gamepad, left_motor, right_motor, duration);
}

/* Touch (INPUT-11) */

int32_t Iron_touch_get_x(void) { return (int32_t)GetTouchX(); }
int32_t Iron_touch_get_y(void) { return (int32_t)GetTouchY(); }

/* raylib has MAX_TOUCH_POINTS (8) touch points and checks the index it is
 * given against that number only, so a negative one read before its
 * table (#1944). Outside 0..7 the program stops. */
enum { iron_rl_touch_points = 8 };

struct Iron_Vector2 Iron_touch_get_position(int32_t index) {
    in_range("Touch.get_position", "index", index, 0, iron_rl_touch_points - 1);
    struct Iron_Vector2 out;
    Vector2 v = GetTouchPosition((int)index);
    out.x = v.x;
    out.y = v.y;
    return out;
}

int32_t Iron_touch_get_point_id(int32_t index) {
    in_range("Touch.get_point_id", "index", index, 0, iron_rl_touch_points - 1);
    return (int32_t)GetTouchPointId((int)index);
}

int32_t Iron_touch_get_point_count(void) {
    return (int32_t)GetTouchPointCount();
}

/* Gestures (INPUT-12) */

/* The set of gestures raylib looks for from now on: an empty list is none. */
void Iron_gestures_set_enabled(Iron_List_Iron_Gesture kinds) {
    SetGesturesEnabled(combined_flags(kinds.items, kinds.count));
}

bool Iron_gestures_is_detected(int32_t gesture) {
    return IsGestureDetected((unsigned int)gesture);
}

/* GetGestureDetected returns NONE (0) or one power-of-two in [1, 512].
 * Iron's Gesture enum covers all 11 values; Iron-side stub declares
 * the return type as `Gesture` and Iron's codegen treats this int32_t
 * as the typed enum. */
int32_t Iron_gestures_get_detected(void) {
    return (int32_t)GetGestureDetected();
}

float Iron_gestures_get_hold_duration(void) {
    return GetGestureHoldDuration();
}

struct Iron_Vector2 Iron_gestures_get_drag_vector(void) {
    Vector2 v = GetGestureDragVector();
    struct Iron_Vector2 out;
    out.x = v.x;
    out.y = v.y;
    return out;
}

float Iron_gestures_get_drag_angle(void) {
    return GetGestureDragAngle();
}

struct Iron_Vector2 Iron_gestures_get_pinch_vector(void) {
    Vector2 v = GetGesturePinchVector();
    struct Iron_Vector2 out;
    out.x = v.x;
    out.y = v.y;
    return out;
}

float Iron_gestures_get_pinch_angle(void) {
    return GetGesturePinchAngle();
}

/* File drop (INPUT-13) */

bool Iron_files_is_dropped(void) {
    return IsFileDropped();
}

/* The lists of paths a program holds (#1945).
 *
 * raylib frees the paths in UnloadDirectoryFiles and UnloadDroppedFiles and
 * the program still has its FilePathList: the borrow checker rejects a use
 * after that, and a build without it has to stop. So `_paths` is not the
 * array but the number of an entry of this table, which the unload removes.
 * A number is never given twice, so a list that was unloaded is told from
 * one loaded since, whose array may lie at the same address. 0 is no list.
 *
 * Lists may be read and unloaded in any task: the table has a lock, and
 * `get` copies the text before it leaves it. */
typedef struct {
    uintptr_t    id;
    FilePathList files;
    char       **pending;  /* what raylib held when a dropped list was loaded */
} HeldPaths;

static iron_mutex_t held_lock;
static iron_once_t held_once = IRON_ONCE_INIT;
static HeldPaths *held;
static size_t held_count, held_capacity;
static uintptr_t held_last_id;

static void init_held_lock(void) { iron_mutex_init(&held_lock); }

static void lock_held(void) {
    iron_once(&held_once, init_held_lock);
    iron_mutex_lock(&held_lock);
}

/* The entry of `list`, or NULL. Call with the lock. The newest is looked at
 * first: a program holds few lists and uses the one it just loaded. */
static HeldPaths *find_held(const struct Iron_FilePathList *list) {
    for (size_t i = held_count; i > 0; i--) {
        if (held[i - 1].id == (uintptr_t)list->_paths) return &held[i - 1];
    }
    return NULL;
}

/* Takes over `files`. */
static struct Iron_FilePathList hold_paths(FilePathList files, char **pending) {
    lock_held();
    if (held_count == held_capacity) {
        size_t capacity = held_capacity ? held_capacity * 2 : 8;
        HeldPaths *grown = realloc(held, capacity * sizeof(*grown));
        if (!grown) iron_oom_abort("FilePathList");
        held = grown;
        held_capacity = capacity;
    }
    uintptr_t id = ++held_last_id;
    held[held_count++] = (HeldPaths){.id = id, .files = files, .pending = pending};
    iron_mutex_unlock(&held_lock);
    return (struct Iron_FilePathList){.count = files.count, ._paths = (void *)id};
}

/* Removes the entry of `list`; its paths are the caller's to free. */
static HeldPaths take_held(const struct Iron_FilePathList *list, const char *call) {
    lock_held();
    HeldPaths *entry = find_held(list);
    if (!entry) {
        iron_mutex_unlock(&held_lock);
        iron_panic_unloaded_list(call);
    }
    HeldPaths taken = *entry;
    *entry = held[--held_count];
    iron_mutex_unlock(&held_lock);
    return taken;
}

/* The dropped paths raylib returns are its own: the next drop frees them, and
 * two calls return the same array. The program gets a copy, so that a list
 * it holds is freed by its unload and by nothing else. */
struct Iron_FilePathList Iron_files_load_dropped(void) {
    FilePathList src = LoadDroppedFiles();
    FilePathList copy = {0};
    if (src.count > 0) {
        copy.paths = RL_CALLOC(src.count, sizeof(char *));
        if (!copy.paths) iron_oom_abort("Files.load_dropped");
        for (; copy.count < src.count; copy.count++) {
            size_t size = strlen(src.paths[copy.count]) + 1;
            char *path = RL_CALLOC(size, 1);
            if (!path) iron_oom_abort("Files.load_dropped");
            memcpy(path, src.paths[copy.count], size);
            copy.paths[copy.count] = path;
        }
    }
    return hold_paths(copy, src.paths);
}

/* Ends the drop too (`Files.is_dropped` is false after it), unless raylib
 * holds another one by now: that one is still to be loaded. The address
 * alone does not tell, since the array of a new drop can lie where the old
 * one was. */
void Iron_files_unload_dropped(const struct Iron_FilePathList *list) {
    HeldPaths taken = take_held(list, "Files.unload_dropped");
    FilePathList now = LoadDroppedFiles();
    bool same = now.count > 0 && now.paths == taken.pending && now.count == taken.files.count;
    for (unsigned int i = 0; same && i < now.count; i++) {
        same = strcmp(now.paths[i], taken.files.paths[i]) == 0;
    }
    if (same) UnloadDroppedFiles(now);
    UnloadDirectoryFiles(taken.files);
}

/* FilePathList accessors (INPUT-13 iteration clause).
 *
 * `count` is a plain field read — exposed as a method for API
 * symmetry with other namespaces.
 *
 * `get(i)` returns a copy of the i-th path, which stays valid after the
 * list is unloaded, and the empty string for an index outside the list. On
 * a list that was unloaded it stops the program. */
int32_t Iron_filepathlist_count(struct Iron_FilePathList list) {
    return (int32_t)list.count;
}

Iron_String Iron_filepathlist_get(struct Iron_FilePathList list, int32_t index) {
    lock_held();
    const HeldPaths *entry = find_held(&list);
    if (!entry) {
        iron_mutex_unlock(&held_lock);
        iron_panic_unloaded_list("FilePathList.get");
    }
    const char *path = "";
    if (index >= 0 && (uint32_t)index < entry->files.count && entry->files.paths[index]) {
        path = entry->files.paths[index];
    }
    Iron_String out = iron_string_from_cstr(path, strlen(path));
    iron_mutex_unlock(&held_lock);
    return out;
}

/* ── 2D Drawing (Phase 63) ────────────────────────────────────────── */

/* Frame (DRAW2D-01) — dense one-liner style matches iron_raylib.c:68-72. */

void Iron_draw_begin(void) { IRON_RL_NEED_WINDOW("Draw.begin"); BeginDrawing(); }
void Iron_draw_end(void)   { IRON_RL_NEED_WINDOW("Draw.end"); iron_rl_unattended_frame(); EndDrawing(); }

/* Clear (DRAW2D-02) — first Color struct-by-value input.
 * Iron_Color is byte-compatible with raylib Color (Phase 60-02
 * _Static_assert grid verified size + per-field offsets). memcpy
 * avoids any strict-aliasing warnings; the compiler elides it.
 * Pattern copied from iron_raylib.c:88-96 (Iron_window_set_icon). */
void Iron_draw_clear(struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.clear");
    Color rl;
    memcpy(&rl, &color, sizeof(Color));
    ClearBackground(rl);
}

/* Camera2D mode (DRAW2D-03) — first Camera2D struct-by-value input.
 * Iron type is named `Camera` (no 2D suffix); raylib C type is
 * `Camera2D`. Phase 60-04 `_Static_assert(sizeof(struct Iron_Camera)
 * == sizeof(Camera2D))` locks this mapping. */
void Iron_draw_begin_mode_2d(struct Iron_Camera camera) {
    IRON_RL_NEED_WINDOW("Draw.begin_mode_2d");
    Camera2D rl;
    memcpy(&rl, &camera, sizeof(Camera2D));
    BeginMode2D(rl);
}

void Iron_draw_end_mode_2d(void) { IRON_RL_NEED_WINDOW("Draw.end_mode_2d"); EndMode2D(); }

/* Texture mode (DRAW2D-04) — first RenderTexture struct-by-value
 * input. raylib's RenderTexture2D is a typedef alias for
 * RenderTexture; both names produce identical layout. */
void Iron_draw_begin_texture_mode(const struct Iron_RenderTexture *target) {
    IRON_RL_NEED_WINDOW("Draw.begin_texture_mode");
    RL_USE(RenderTexture, rendertexture, rl, target, "Draw.begin_texture_mode");
    BeginTextureMode(rl);
}

void Iron_draw_end_texture_mode(void) { IRON_RL_NEED_WINDOW("Draw.end_texture_mode"); EndTextureMode(); }

/* Shader mode (DRAW2D-05, part 1) — first Shader struct-by-value input.
 * Iron_Shader is 16 bytes (id:4 + 4 pad + _locs:8); raylib Shader is
 * 16 bytes (id:4 + 4 pad + int *locs:8). memcpy is safe. */
void Iron_draw_begin_shader_mode(const struct Iron_Shader *shader) {
    IRON_RL_NEED_WINDOW("Draw.begin_shader_mode");
    RL_USE(Shader, shader, rl, shader, "Draw.begin_shader_mode");
    BeginShaderMode(rl);
    shader_mode_number = shader->_held;
}

void Iron_draw_end_shader_mode(void) { IRON_RL_NEED_WINDOW("Draw.end_shader_mode"); shader_mode_number = 0; EndShaderMode(); }

/* Blend mode (DRAW2D-05, part 2) — typed BlendMode enum input.
 * Iron lowers BlendMode to int32_t at the FFI boundary (same as
 * every other enum in Phase 62). Cast to raylib's `int`. */
void Iron_draw_begin_blend_mode(int32_t mode) {
    IRON_RL_NEED_WINDOW("Draw.begin_blend_mode");
    BeginBlendMode((int)mode);
}

void Iron_draw_end_blend_mode(void) { IRON_RL_NEED_WINDOW("Draw.end_blend_mode"); EndBlendMode(); }

/* Scissor mode (DRAW2D-06) — four Int32 scalars. Pattern copied
 * from iron_raylib.c:102-104 (Iron_window_set_position). */
void Iron_draw_begin_scissor_mode(int32_t x, int32_t y, int32_t w, int32_t h) {
    IRON_RL_NEED_WINDOW("Draw.begin_scissor_mode");
    BeginScissorMode((int)x, (int)y, (int)w, (int)h);
}

void Iron_draw_end_scissor_mode(void) { IRON_RL_NEED_WINDOW("Draw.end_scissor_mode"); EndScissorMode(); }

/* Pixel primitives (DRAW2D-07) */

void Iron_draw_pixel(int32_t x, int32_t y, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.pixel");
    Color rl;
    memcpy(&rl, &color, sizeof(Color));
    DrawPixel((int)x, (int)y, rl);
}

void Iron_draw_pixel_v(struct Iron_Vector2 position, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.pixel_v");
    Vector2 p;
    Color c;
    memcpy(&p, &position, sizeof(Vector2));
    memcpy(&c, &color,    sizeof(Color));
    DrawPixelV(p, c);
}

/* Line primitives (DRAW2D-08) — DrawLineStrip deferred to Plan 63-04 */

void Iron_draw_line(int32_t x1, int32_t y1, int32_t x2, int32_t y2, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.line");
    Color rl;
    memcpy(&rl, &color, sizeof(Color));
    DrawLine((int)x1, (int)y1, (int)x2, (int)y2, rl);
}

void Iron_draw_line_v(struct Iron_Vector2 start, struct Iron_Vector2 end, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.line_v");
    Vector2 s, e;
    Color c;
    memcpy(&s, &start, sizeof(Vector2));
    memcpy(&e, &end,   sizeof(Vector2));
    memcpy(&c, &color, sizeof(Color));
    DrawLineV(s, e, c);
}

void Iron_draw_line_ex(struct Iron_Vector2 start, struct Iron_Vector2 end, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.line_ex");
    Vector2 s, e;
    Color c;
    memcpy(&s, &start, sizeof(Vector2));
    memcpy(&e, &end,   sizeof(Vector2));
    memcpy(&c, &color, sizeof(Color));
    DrawLineEx(s, e, thick, c);
}

void Iron_draw_line_dashed(struct Iron_Vector2 start, struct Iron_Vector2 end, int32_t dash_size, int32_t space_size,
                           struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.line_dashed");
    Vector2 s, e;
    Color c;
    memcpy(&s, &start, sizeof(Vector2));
    memcpy(&e, &end,   sizeof(Vector2));
    memcpy(&c, &color, sizeof(Color));
    if (space_size < 0) space_size = 0;
    /* raylib walks the line dash by dash in floats, and draws a solid one
     * when it is too short for a dash. A line of more than 2^20 dashes is
     * solid too: near 2^24 the step is lost in the sum and the walk does not
     * end, nor does it for a line without an end. */
    float step = (float)dash_size + (float)space_size;
    float length = hypotf(e.x - s.x, e.y - s.y);
    if (dash_size <= 0 || !(length / step <= (float)(1 << 20)) || step > (float)(1 << 30)) {
        DrawLineV(s, e, c);
        return;
    }
    DrawLineDashed(s, e, (int)dash_size, (int)space_size, c);
}

void Iron_draw_line_bezier(struct Iron_Vector2 start, struct Iron_Vector2 end, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.line_bezier");
    Vector2 s, e;
    Color c;
    memcpy(&s, &start, sizeof(Vector2));
    memcpy(&e, &end,   sizeof(Vector2));
    memcpy(&c, &color, sizeof(Color));
    DrawLineBezier(s, e, thick, c);
}

/* Circle primitives (DRAW2D-09) */

void Iron_draw_circle(int32_t cx, int32_t cy, float r, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.circle");
    Color rl;
    memcpy(&rl, &color, sizeof(Color));
    DrawCircle((int)cx, (int)cy, r, rl);
}

void Iron_draw_circle_sector(struct Iron_Vector2 center, float r, float start, float end, int32_t segments, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.circle_sector");
    Vector2 ct;
    Color cl;
    memcpy(&ct, &center, sizeof(Vector2));
    memcpy(&cl, &color,  sizeof(Color));
    DrawCircleSector(ct, r, start, end, (int)segments, cl);
}

void Iron_draw_circle_sector_lines(struct Iron_Vector2 center, float r, float start, float end, int32_t segments, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.circle_sector_lines");
    Vector2 ct;
    Color cl;
    memcpy(&ct, &center, sizeof(Vector2));
    memcpy(&cl, &color,  sizeof(Color));
    DrawCircleSectorLines(ct, r, start, end, (int)segments, cl);
}

/* raylib 6 takes the circle center as a Vector2. */
void Iron_draw_circle_gradient(struct Iron_Vector2 center, float r,
                               struct Iron_Color inner, struct Iron_Color outer) {
    IRON_RL_NEED_WINDOW("Draw.circle_gradient");
    Vector2 ct;
    Color i, o;
    memcpy(&ct, &center, sizeof(Vector2));
    memcpy(&i, &inner, sizeof(Color));
    memcpy(&o, &outer, sizeof(Color));
    DrawCircleGradient(ct, r, i, o);
}

void Iron_draw_circle_v(struct Iron_Vector2 center, float r, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.circle_v");
    Vector2 ct;
    Color cl;
    memcpy(&ct, &center, sizeof(Vector2));
    memcpy(&cl, &color,  sizeof(Color));
    DrawCircleV(ct, r, cl);
}

void Iron_draw_circle_lines(int32_t cx, int32_t cy, float r, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.circle_lines");
    Color rl;
    memcpy(&rl, &color, sizeof(Color));
    DrawCircleLines((int)cx, (int)cy, r, rl);
}

void Iron_draw_circle_lines_v(struct Iron_Vector2 center, float r, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.circle_lines_v");
    Vector2 ct;
    Color cl;
    memcpy(&ct, &center, sizeof(Vector2));
    memcpy(&cl, &color,  sizeof(Color));
    DrawCircleLinesV(ct, r, cl);
}

/* Ellipse primitives (DRAW2D-10) */

void Iron_draw_ellipse(int32_t cx, int32_t cy, float rh, float rv, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.ellipse");
    Color rl;
    memcpy(&rl, &color, sizeof(Color));
    DrawEllipse((int)cx, (int)cy, rh, rv, rl);
}

void Iron_draw_ellipse_lines(int32_t cx, int32_t cy, float rh, float rv, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.ellipse_lines");
    Color rl;
    memcpy(&rl, &color, sizeof(Color));
    DrawEllipseLines((int)cx, (int)cy, rh, rv, rl);
}

void Iron_draw_ellipse_v(struct Iron_Vector2 center, float rh, float rv, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.ellipse_v");
    Vector2 c;
    Color rl;
    memcpy(&c, &center, sizeof(Vector2));
    memcpy(&rl, &color, sizeof(Color));
    DrawEllipseV(c, rh, rv, rl);
}

void Iron_draw_ellipse_lines_v(struct Iron_Vector2 center, float rh, float rv, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.ellipse_lines_v");
    Vector2 c;
    Color rl;
    memcpy(&c, &center, sizeof(Vector2));
    memcpy(&rl, &color, sizeof(Color));
    DrawEllipseLinesV(c, rh, rv, rl);
}

/* Ring primitives (DRAW2D-11) */

void Iron_draw_ring(struct Iron_Vector2 center, float inner_r, float outer_r, float start, float end, int32_t segments, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.ring");
    Vector2 ct;
    Color cl;
    memcpy(&ct, &center, sizeof(Vector2));
    memcpy(&cl, &color,  sizeof(Color));
    DrawRing(ct, inner_r, outer_r, start, end, (int)segments, cl);
}

void Iron_draw_ring_lines(struct Iron_Vector2 center, float inner_r, float outer_r, float start, float end, int32_t segments, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.ring_lines");
    Vector2 ct;
    Color cl;
    memcpy(&ct, &center, sizeof(Vector2));
    memcpy(&cl, &color,  sizeof(Color));
    DrawRingLines(ct, inner_r, outer_r, start, end, (int)segments, cl);
}

/* Rectangle primitives (DRAW2D-12) */

void Iron_draw_rectangle(int32_t x, int32_t y, int32_t w, int32_t h, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.rectangle");
    Color rl;
    memcpy(&rl, &color, sizeof(Color));
    DrawRectangle((int)x, (int)y, (int)w, (int)h, rl);
}

void Iron_draw_rectangle_v(struct Iron_Vector2 position, struct Iron_Vector2 size, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.rectangle_v");
    Vector2 p, s;
    Color c;
    memcpy(&p, &position, sizeof(Vector2));
    memcpy(&s, &size,     sizeof(Vector2));
    memcpy(&c, &color,    sizeof(Color));
    DrawRectangleV(p, s, c);
}

/* Rectangle struct-by-value INPUT — first use of this type. Phase 60-02
 * _Static_assert(sizeof(struct Iron_Rectangle) == sizeof(Rectangle)) pins layout. */
void Iron_draw_rectangle_rec(struct Iron_Rectangle rec, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.rectangle_rec");
    Rectangle r;
    Color c;
    memcpy(&r, &rec,   sizeof(Rectangle));
    memcpy(&c, &color, sizeof(Color));
    DrawRectangleRec(r, c);
}

void Iron_draw_rectangle_pro(struct Iron_Rectangle rec, struct Iron_Vector2 origin, float rotation, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.rectangle_pro");
    Rectangle r;
    Vector2 o;
    Color c;
    memcpy(&r, &rec,    sizeof(Rectangle));
    memcpy(&o, &origin, sizeof(Vector2));
    memcpy(&c, &color,  sizeof(Color));
    DrawRectanglePro(r, o, rotation, c);
}

void Iron_draw_rectangle_gradient_v(int32_t x, int32_t y, int32_t w, int32_t h,
                                    struct Iron_Color top, struct Iron_Color bottom) {
    IRON_RL_NEED_WINDOW("Draw.rectangle_gradient_v");
    Color t, b;
    memcpy(&t, &top,    sizeof(Color));
    memcpy(&b, &bottom, sizeof(Color));
    DrawRectangleGradientV((int)x, (int)y, (int)w, (int)h, t, b);
}

void Iron_draw_rectangle_gradient_h(int32_t x, int32_t y, int32_t w, int32_t h,
                                    struct Iron_Color left, struct Iron_Color right) {
    IRON_RL_NEED_WINDOW("Draw.rectangle_gradient_h");
    Color l, r;
    memcpy(&l, &left,  sizeof(Color));
    memcpy(&r, &right, sizeof(Color));
    DrawRectangleGradientH((int)x, (int)y, (int)w, (int)h, l, r);
}

/* 4-color variant — quadruple memcpy. Argument order in raylib is
 * topLeft / bottomLeft / topRight / bottomRight (per raylib.h:104). */
void Iron_draw_rectangle_gradient_ex(struct Iron_Rectangle rec,
                                     struct Iron_Color tl, struct Iron_Color bl,
                                     struct Iron_Color tr, struct Iron_Color br) {
    IRON_RL_NEED_WINDOW("Draw.rectangle_gradient_ex");
    Rectangle r;
    Color a, b, c, d;
    memcpy(&r, &rec, sizeof(Rectangle));
    memcpy(&a, &tl,  sizeof(Color));
    memcpy(&b, &bl,  sizeof(Color));
    memcpy(&c, &tr,  sizeof(Color));
    memcpy(&d, &br,  sizeof(Color));
    DrawRectangleGradientEx(r, a, b, c, d);
}

void Iron_draw_rectangle_lines(int32_t x, int32_t y, int32_t w, int32_t h, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.rectangle_lines");
    Color rl;
    memcpy(&rl, &color, sizeof(Color));
    DrawRectangleLines((int)x, (int)y, (int)w, (int)h, rl);
}

void Iron_draw_rectangle_lines_ex(struct Iron_Rectangle rec, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.rectangle_lines_ex");
    Rectangle r;
    Color c;
    memcpy(&r, &rec,   sizeof(Rectangle));
    memcpy(&c, &color, sizeof(Color));
    DrawRectangleLinesEx(r, thick, c);
}

void Iron_draw_rectangle_rounded(struct Iron_Rectangle rec, float roundness, int32_t segments, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.rectangle_rounded");
    Rectangle r;
    Color c;
    memcpy(&r, &rec,   sizeof(Rectangle));
    memcpy(&c, &color, sizeof(Color));
    DrawRectangleRounded(r, roundness, (int)segments, c);
}

void Iron_draw_rectangle_rounded_lines(struct Iron_Rectangle rec, float roundness, int32_t segments, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.rectangle_rounded_lines");
    Rectangle r;
    Color c;
    memcpy(&r, &rec,   sizeof(Rectangle));
    memcpy(&c, &color, sizeof(Color));
    DrawRectangleRoundedLines(r, roundness, (int)segments, c);
}

void Iron_draw_rectangle_rounded_lines_ex(struct Iron_Rectangle rec, float roundness, int32_t segments, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.rectangle_rounded_lines_ex");
    Rectangle r;
    Color c;
    memcpy(&r, &rec,   sizeof(Rectangle));
    memcpy(&c, &color, sizeof(Color));
    DrawRectangleRoundedLinesEx(r, roundness, (int)segments, thick, c);
}

/* Triangle primitives (DRAW2D-13) — 2 fixed-point variants */

void Iron_draw_triangle(struct Iron_Vector2 v1, struct Iron_Vector2 v2, struct Iron_Vector2 v3, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.triangle");
    Vector2 a, b, c;
    Color col;
    memcpy(&a,   &v1,    sizeof(Vector2));
    memcpy(&b,   &v2,    sizeof(Vector2));
    memcpy(&c,   &v3,    sizeof(Vector2));
    memcpy(&col, &color, sizeof(Color));
    DrawTriangle(a, b, c, col);
}

void Iron_draw_triangle_lines(struct Iron_Vector2 v1, struct Iron_Vector2 v2, struct Iron_Vector2 v3, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.triangle_lines");
    Vector2 a, b, c;
    Color col;
    memcpy(&a,   &v1,    sizeof(Vector2));
    memcpy(&b,   &v2,    sizeof(Vector2));
    memcpy(&c,   &v3,    sizeof(Vector2));
    memcpy(&col, &color, sizeof(Color));
    DrawTriangleLines(a, b, c, col);
}

/* Polygon primitives (DRAW2D-14) */

void Iron_draw_poly(struct Iron_Vector2 center, int32_t sides, float r, float rotation, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.poly");
    Vector2 ct;
    Color c;
    memcpy(&ct, &center, sizeof(Vector2));
    memcpy(&c,  &color,  sizeof(Color));
    DrawPoly(ct, (int)sides, r, rotation, c);
}

void Iron_draw_poly_lines(struct Iron_Vector2 center, int32_t sides, float r, float rotation, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.poly_lines");
    Vector2 ct;
    Color c;
    memcpy(&ct, &center, sizeof(Vector2));
    memcpy(&c,  &color,  sizeof(Color));
    DrawPolyLines(ct, (int)sides, r, rotation, c);
}

void Iron_draw_poly_lines_ex(struct Iron_Vector2 center, int32_t sides, float r, float rotation, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.poly_lines_ex");
    Vector2 ct;
    Color c;
    memcpy(&ct, &center, sizeof(Vector2));
    memcpy(&c,  &color,  sizeof(Color));
    DrawPolyLinesEx(ct, (int)sides, r, rotation, thick, c);
}

/* Triangle array variants (DRAW2D-13 — array ABI confirmed by Task 1 probe).
 * ironc passes Iron_List_Iron_Vector2 BY VALUE (items/count/capacity wrapper,
 * 24 bytes). We forward points.items as `const Vector2 *` — Phase 60-02's
 * _Static_assert(sizeof(struct Iron_Vector2) == sizeof(Vector2)) pins the
 * element layout byte-identical, so the reinterpret is safe. The shim trusts
 * the caller-supplied `count` rather than points.count per the plan's
 * explicit-count convention (mirrors raylib's C signature). */
void Iron_draw_triangle_fan(Iron_List_Iron_Vector2 points, int32_t count, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.triangle_fan");
    Color c;
    memcpy(&c, &color, sizeof(Color));
    DrawTriangleFan((const Vector2 *)points.items, iron_rl_count_in_list(points.count, count), c);
}

void Iron_draw_triangle_strip(Iron_List_Iron_Vector2 points, int32_t count, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.triangle_strip");
    Color c;
    memcpy(&c, &color, sizeof(Color));
    DrawTriangleStrip((const Vector2 *)points.items, iron_rl_count_in_list(points.count, count), c);
}

/* Spline segment primitives (DRAW2D-15 — fixed-point-count variants) */

void Iron_draw_spline_segment_linear(struct Iron_Vector2 p1, struct Iron_Vector2 p2, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.spline_segment_linear");
    Vector2 a, b;
    Color c;
    memcpy(&a, &p1,    sizeof(Vector2));
    memcpy(&b, &p2,    sizeof(Vector2));
    memcpy(&c, &color, sizeof(Color));
    DrawSplineSegmentLinear(a, b, thick, c);
}

void Iron_draw_spline_segment_basis(struct Iron_Vector2 p1, struct Iron_Vector2 p2, struct Iron_Vector2 p3, struct Iron_Vector2 p4, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.spline_segment_basis");
    Vector2 a, b, cc, d;
    Color col;
    memcpy(&a,   &p1,    sizeof(Vector2));
    memcpy(&b,   &p2,    sizeof(Vector2));
    memcpy(&cc,  &p3,    sizeof(Vector2));
    memcpy(&d,   &p4,    sizeof(Vector2));
    memcpy(&col, &color, sizeof(Color));
    DrawSplineSegmentBasis(a, b, cc, d, thick, col);
}

void Iron_draw_spline_segment_catmull_rom(struct Iron_Vector2 p1, struct Iron_Vector2 p2, struct Iron_Vector2 p3, struct Iron_Vector2 p4, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.spline_segment_catmull_rom");
    Vector2 a, b, cc, d;
    Color col;
    memcpy(&a,   &p1,    sizeof(Vector2));
    memcpy(&b,   &p2,    sizeof(Vector2));
    memcpy(&cc,  &p3,    sizeof(Vector2));
    memcpy(&d,   &p4,    sizeof(Vector2));
    memcpy(&col, &color, sizeof(Color));
    DrawSplineSegmentCatmullRom(a, b, cc, d, thick, col);
}

void Iron_draw_spline_segment_bezier_quadratic(struct Iron_Vector2 p1, struct Iron_Vector2 c2, struct Iron_Vector2 p3, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.spline_segment_bezier_quadratic");
    Vector2 a, b, cc;
    Color col;
    memcpy(&a,   &p1,    sizeof(Vector2));
    memcpy(&b,   &c2,    sizeof(Vector2));
    memcpy(&cc,  &p3,    sizeof(Vector2));
    memcpy(&col, &color, sizeof(Color));
    DrawSplineSegmentBezierQuadratic(a, b, cc, thick, col);
}

void Iron_draw_spline_segment_bezier_cubic(struct Iron_Vector2 p1, struct Iron_Vector2 c2, struct Iron_Vector2 c3, struct Iron_Vector2 p4, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.spline_segment_bezier_cubic");
    Vector2 a, b, cc, d;
    Color col;
    memcpy(&a,   &p1,    sizeof(Vector2));
    memcpy(&b,   &c2,    sizeof(Vector2));
    memcpy(&cc,  &c3,    sizeof(Vector2));
    memcpy(&d,   &p4,    sizeof(Vector2));
    memcpy(&col, &color, sizeof(Color));
    DrawSplineSegmentBezierCubic(a, b, cc, d, thick, col);
}

/* Spline evaluators (DRAW2D-16) — Vector2 RETURN via memcpy-out.
 * Pattern matches iron_raylib.c:137-142 (Iron_window_get_window_position).
 * Iron-side method name normalizes raylib's `BezierQuad` to
 * `bezier_quadratic` for symmetry with the draw side. */

struct Iron_Vector2 Iron_draw_get_spline_point_linear(
        struct Iron_Vector2 start, struct Iron_Vector2 end, float t) {
    Vector2 s, e;
    memcpy(&s, &start, sizeof(Vector2));
    memcpy(&e, &end,   sizeof(Vector2));
    Vector2 rl = GetSplinePointLinear(s, e, t);
    struct Iron_Vector2 out;
    memcpy(&out, &rl, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_draw_get_spline_point_basis(
        struct Iron_Vector2 p1, struct Iron_Vector2 p2, struct Iron_Vector2 p3, struct Iron_Vector2 p4, float t) {
    Vector2 a, b, c, d;
    memcpy(&a, &p1, sizeof(Vector2));
    memcpy(&b, &p2, sizeof(Vector2));
    memcpy(&c, &p3, sizeof(Vector2));
    memcpy(&d, &p4, sizeof(Vector2));
    Vector2 rl = GetSplinePointBasis(a, b, c, d, t);
    struct Iron_Vector2 out;
    memcpy(&out, &rl, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_draw_get_spline_point_catmull_rom(
        struct Iron_Vector2 p1, struct Iron_Vector2 p2, struct Iron_Vector2 p3, struct Iron_Vector2 p4, float t) {
    Vector2 a, b, c, d;
    memcpy(&a, &p1, sizeof(Vector2));
    memcpy(&b, &p2, sizeof(Vector2));
    memcpy(&c, &p3, sizeof(Vector2));
    memcpy(&d, &p4, sizeof(Vector2));
    Vector2 rl = GetSplinePointCatmullRom(a, b, c, d, t);
    struct Iron_Vector2 out;
    memcpy(&out, &rl, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_draw_get_spline_point_bezier_quadratic(
        struct Iron_Vector2 p1, struct Iron_Vector2 c2, struct Iron_Vector2 p3, float t) {
    Vector2 a, b, c;
    memcpy(&a, &p1, sizeof(Vector2));
    memcpy(&b, &c2, sizeof(Vector2));
    memcpy(&c, &p3, sizeof(Vector2));
    /* raylib's C symbol is GetSplinePointBezierQuad (short name); Iron
     * normalizes the method to bezier_quadratic for symmetry. */
    Vector2 rl = GetSplinePointBezierQuad(a, b, c, t);
    struct Iron_Vector2 out;
    memcpy(&out, &rl, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_draw_get_spline_point_bezier_cubic(
        struct Iron_Vector2 p1, struct Iron_Vector2 c2, struct Iron_Vector2 c3, struct Iron_Vector2 p4, float t) {
    Vector2 a, b, c, d;
    memcpy(&a, &p1, sizeof(Vector2));
    memcpy(&b, &c2, sizeof(Vector2));
    memcpy(&c, &c3, sizeof(Vector2));
    memcpy(&d, &p4, sizeof(Vector2));
    Vector2 rl = GetSplinePointBezierCubic(a, b, c, d, t);
    struct Iron_Vector2 out;
    memcpy(&out, &rl, sizeof(Vector2));
    return out;
}

/* Deferred / whole-spline array shims (DRAW2D-08 last, DRAW2D-15 whole-spline)
 * — ARRAY ABI confirmed by Plan 63-03 Task 1 probe. ironc passes
 * Iron_List_Iron_Vector2 BY VALUE (items/count/capacity wrapper, 24
 * bytes). Forward points.items as `const Vector2 *`; the
 * _Static_assert grid in Phase 60-02 makes the reinterpret safe. The
 * shim trusts the caller-supplied `count` rather than points.count
 * per the plan's explicit-count convention (mirrors raylib's C
 * signature). */

void Iron_draw_line_strip(Iron_List_Iron_Vector2 points, int32_t count, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.line_strip");
    Color c;
    memcpy(&c, &color, sizeof(Color));
    DrawLineStrip((const Vector2 *)points.items, iron_rl_count_in_list(points.count, count), c);
}

void Iron_draw_spline_linear(Iron_List_Iron_Vector2 points, int32_t count, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.spline_linear");
    Color c;
    memcpy(&c, &color, sizeof(Color));
    DrawSplineLinear((const Vector2 *)points.items, iron_rl_count_in_list(points.count, count), thick, c);
}

void Iron_draw_spline_basis(Iron_List_Iron_Vector2 points, int32_t count, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.spline_basis");
    Color c;
    memcpy(&c, &color, sizeof(Color));
    DrawSplineBasis((const Vector2 *)points.items, iron_rl_count_in_list(points.count, count), thick, c);
}

void Iron_draw_spline_catmull_rom(Iron_List_Iron_Vector2 points, int32_t count, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.spline_catmull_rom");
    Color c;
    memcpy(&c, &color, sizeof(Color));
    DrawSplineCatmullRom((const Vector2 *)points.items, iron_rl_count_in_list(points.count, count), thick, c);
}

void Iron_draw_spline_bezier_quadratic(Iron_List_Iron_Vector2 points, int32_t count, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.spline_bezier_quadratic");
    Color c;
    memcpy(&c, &color, sizeof(Color));
    DrawSplineBezierQuadratic((const Vector2 *)points.items, iron_rl_count_in_list(points.count, count), thick, c);
}

void Iron_draw_spline_bezier_cubic(Iron_List_Iron_Vector2 points, int32_t count, float thick, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.spline_bezier_cubic");
    Color c;
    memcpy(&c, &color, sizeof(Color));
    DrawSplineBezierCubic((const Vector2 *)points.items, iron_rl_count_in_list(points.count, count), thick, c);
}

/* Phase 67 extension: default-font draws (TEXT-07, TEXT-08 default variant).
 *
 * Pitfall 1 (67-RESEARCH.md): both DrawFPS and DrawText read raylib's
 * embedded default font, which is populated by rtext.c:LoadFontDefault
 * during InitWindow. Calling either shim before Window.init() dereferences
 * a null atlas pointer. Flagged in raylib.iron above each method.
 *
 * Iron_String carries text as a length-prefixed payload;
 * iron_string_cstr() returns a NUL-terminated view (no allocation for
 * typical string literals).
 */

void Iron_draw_fps(int32_t pos_x, int32_t pos_y) {
    IRON_RL_NEED_WINDOW("Draw.fps");
    DrawFPS((int)pos_x, (int)pos_y);
}

void Iron_draw_text(Iron_String text, int32_t pos_x, int32_t pos_y,
                     int32_t font_size, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.text");
    Color c;
    memcpy(&c, &color, sizeof(Color));
    DrawText(iron_string_cstr(&text), (int)pos_x, (int)pos_y,
             (int)font_size, c);
}

/* ── Collision (Phase 64) ─────────────────────────────────────────── */
/* 2D collision (COLL-01) — 11 functions. */

bool Iron_rectangle_collides(struct Iron_Rectangle self, struct Iron_Rectangle other) {
    Rectangle a, b;
    memcpy(&a, &self,  sizeof(Rectangle));
    memcpy(&b, &other, sizeof(Rectangle));
    return CheckCollisionRecs(a, b);
}

struct Iron_Rectangle Iron_rectangle_intersection(struct Iron_Rectangle self, struct Iron_Rectangle other) {
    Rectangle a, b;
    memcpy(&a, &self,  sizeof(Rectangle));
    memcpy(&b, &other, sizeof(Rectangle));
    Rectangle rl = GetCollisionRec(a, b);
    struct Iron_Rectangle out;
    memcpy(&out, &rl, sizeof(Rectangle));
    return out;
}

bool Iron_rectangle_contains_point(struct Iron_Rectangle self, struct Iron_Vector2 point) {
    Rectangle r;
    Vector2 p;
    memcpy(&r, &self,  sizeof(Rectangle));
    memcpy(&p, &point, sizeof(Vector2));
    return CheckCollisionPointRec(p, r);
}

bool Iron_rectangle_collides_circle(struct Iron_Rectangle self, struct Iron_Vector2 center, float radius) {
    Rectangle r;
    Vector2 c;
    memcpy(&r, &self,   sizeof(Rectangle));
    memcpy(&c, &center, sizeof(Vector2));
    return CheckCollisionCircleRec(c, radius, r);
}

bool Iron_vector2_inside_triangle(struct Iron_Vector2 self, struct Iron_Vector2 p1, struct Iron_Vector2 p2, struct Iron_Vector2 p3) {
    Vector2 p, a, b, c;
    memcpy(&p, &self, sizeof(Vector2));
    memcpy(&a, &p1,   sizeof(Vector2));
    memcpy(&b, &p2,   sizeof(Vector2));
    memcpy(&c, &p3,   sizeof(Vector2));
    return CheckCollisionPointTriangle(p, a, b, c);
}

bool Iron_vector2_inside_polygon(struct Iron_Vector2 self, Iron_List_Iron_Vector2 points) {
    Vector2 p;
    memcpy(&p, &self, sizeof(Vector2));
    return CheckCollisionPointPoly(p, (const Vector2 *)points.items, (int)points.count);
}

bool Iron_vector2_on_line(struct Iron_Vector2 self, struct Iron_Vector2 p1, struct Iron_Vector2 p2, int32_t threshold) {
    Vector2 p, a, b;
    memcpy(&p, &self, sizeof(Vector2));
    memcpy(&a, &p1,   sizeof(Vector2));
    memcpy(&b, &p2,   sizeof(Vector2));
    return CheckCollisionPointLine(p, a, b, (int)threshold);
}

bool Iron_collision_circles(struct Iron_Vector2 c1, float r1, struct Iron_Vector2 c2, float r2) {
    Vector2 a, b;
    memcpy(&a, &c1, sizeof(Vector2));
    memcpy(&b, &c2, sizeof(Vector2));
    return CheckCollisionCircles(a, r1, b, r2);
}

bool Iron_collision_circle_line(struct Iron_Vector2 center, float radius, struct Iron_Vector2 p1, struct Iron_Vector2 p2) {
    Vector2 c, a, b;
    memcpy(&c, &center, sizeof(Vector2));
    memcpy(&a, &p1,     sizeof(Vector2));
    memcpy(&b, &p2,     sizeof(Vector2));
    return CheckCollisionCircleLine(c, radius, a, b);
}

bool Iron_collision_point_circle(struct Iron_Vector2 point, struct Iron_Vector2 center, float radius) {
    Vector2 p, c;
    memcpy(&p, &point,  sizeof(Vector2));
    memcpy(&c, &center, sizeof(Vector2));
    return CheckCollisionPointCircle(p, c, radius);
}

Iron_Tuple_Bool_Vector2 Iron_collision_lines(
        struct Iron_Vector2 start_a, struct Iron_Vector2 end_a,
        struct Iron_Vector2 start_b, struct Iron_Vector2 end_b) {
    Vector2 s1, e1, s2, e2, pt;
    memcpy(&s1, &start_a, sizeof(Vector2));
    memcpy(&e1, &end_a,   sizeof(Vector2));
    memcpy(&s2, &start_b, sizeof(Vector2));
    memcpy(&e2, &end_b,   sizeof(Vector2));
    bool hit = CheckCollisionLines(s1, e1, s2, e2, &pt);
    Iron_Tuple_Bool_Vector2 out;
    out.v0 = hit;
    memcpy(&out.v1, &pt, sizeof(Vector2));
    return out;
}

/* 3D collision (COLL-02) — 8 functions. */

bool Iron_boundingbox_collides(struct Iron_BoundingBox self, struct Iron_BoundingBox other) {
    BoundingBox a, b;
    memcpy(&a, &self,  sizeof(BoundingBox));
    memcpy(&b, &other, sizeof(BoundingBox));
    return CheckCollisionBoxes(a, b);
}

bool Iron_boundingbox_collides_sphere(struct Iron_BoundingBox self, struct Iron_Vector3 center, float radius) {
    BoundingBox b;
    Vector3 c;
    memcpy(&b, &self,   sizeof(BoundingBox));
    memcpy(&c, &center, sizeof(Vector3));
    return CheckCollisionBoxSphere(b, c, radius);
}

struct Iron_RayCollision Iron_ray_hit_sphere(struct Iron_Ray self, struct Iron_Vector3 center, float radius) {
    Ray r;
    Vector3 c;
    memcpy(&r, &self,   sizeof(Ray));
    memcpy(&c, &center, sizeof(Vector3));
    RayCollision rl = GetRayCollisionSphere(r, c, radius);
    struct Iron_RayCollision out;
    memcpy(&out, &rl, sizeof(RayCollision));  /* 32 bytes */
    return out;
}

struct Iron_RayCollision Iron_ray_hit_box(struct Iron_Ray self, struct Iron_BoundingBox box) {
    Ray r;
    BoundingBox bb;
    memcpy(&r,  &self, sizeof(Ray));
    memcpy(&bb, &box,  sizeof(BoundingBox));
    RayCollision rl = GetRayCollisionBox(r, bb);
    struct Iron_RayCollision out;
    memcpy(&out, &rl, sizeof(RayCollision));
    return out;
}

struct Iron_RayCollision Iron_ray_hit_mesh(struct Iron_Ray self, const struct Iron_Mesh *mesh, struct Iron_Matrix transform) {
    Ray r;
    Matrix tx;
    memcpy(&r, &self, sizeof(Ray));
    RL_USE(Mesh, mesh, m, mesh, "Ray.hit_mesh");      /* 120 bytes */
    memcpy(&tx, &transform, sizeof(Matrix));    /* 64 bytes */
    RayCollision rl = GetRayCollisionMesh(r, m, tx);
    struct Iron_RayCollision out;
    memcpy(&out, &rl, sizeof(RayCollision));
    return out;
}

struct Iron_RayCollision Iron_ray_hit_triangle(struct Iron_Ray self, struct Iron_Vector3 p1, struct Iron_Vector3 p2, struct Iron_Vector3 p3) {
    Ray r;
    Vector3 a, b, c;
    memcpy(&r, &self, sizeof(Ray));
    memcpy(&a, &p1,   sizeof(Vector3));
    memcpy(&b, &p2,   sizeof(Vector3));
    memcpy(&c, &p3,   sizeof(Vector3));
    RayCollision rl = GetRayCollisionTriangle(r, a, b, c);
    struct Iron_RayCollision out;
    memcpy(&out, &rl, sizeof(RayCollision));
    return out;
}

struct Iron_RayCollision Iron_ray_hit_quad(struct Iron_Ray self, struct Iron_Vector3 p1, struct Iron_Vector3 p2, struct Iron_Vector3 p3, struct Iron_Vector3 p4) {
    Ray r;
    Vector3 a, b, c, d;
    memcpy(&r, &self, sizeof(Ray));
    memcpy(&a, &p1,   sizeof(Vector3));
    memcpy(&b, &p2,   sizeof(Vector3));
    memcpy(&c, &p3,   sizeof(Vector3));
    memcpy(&d, &p4,   sizeof(Vector3));
    RayCollision rl = GetRayCollisionQuad(r, a, b, c, d);
    struct Iron_RayCollision out;
    memcpy(&out, &rl, sizeof(RayCollision));
    return out;
}

bool Iron_collision_spheres(struct Iron_Vector3 c1, float r1, struct Iron_Vector3 c2, float r2) {
    Vector3 a, b;
    memcpy(&a, &c1, sizeof(Vector3));
    memcpy(&b, &c2, sizeof(Vector3));
    return CheckCollisionSpheres(a, r1, b, r2);
}

/* ── raymath (Phase 65) ───────────────────────────────────────────── */

/* RMath namespace — scalar helpers (MATH-01, raymath.h lines 178-228).
 *
 * Each shim forwards to raymath's RMAPI function. With
 * RAYMATH_STATIC_INLINE defined above, the raymath symbols are
 * `static inline` — each TU owns its own copy; linker deduplicates.
 * FloatEquals returns int (1/0); we coerce to stdbool.h bool so the
 * Iron-side signature is a clean Bool.
 *
 * Symbol prefix is Iron_rmath_ (NOT Iron_math_) to avoid colliding
 * with iron_math.h / math.iron's existing Math namespace surface.
 * Iron stubs use `object RMath`. */

float Iron_rmath_clamp(float value, float min, float max) {
    return Clamp(value, min, max);
}

float Iron_rmath_lerp(float start, float end, float amount) {
    return Lerp(start, end, amount);
}

float Iron_rmath_normalize(float value, float start, float end) {
    return Normalize(value, start, end);
}

float Iron_rmath_wrap(float value, float min, float max) {
    return Wrap(value, min, max);
}

float Iron_rmath_remap(float value, float in_start, float in_end, float out_start, float out_end) {
    return Remap(value, in_start, in_end, out_start, out_end);
}

bool Iron_rmath_float_equals(float x, float y) {
    return (bool)(FloatEquals(x, y) != 0);
}

/* Vector2 methods — 30 functions (MATH-02, raymath.h lines 236-620).
 *
 * Each shim memcpys the Iron_Vector2 argument into a stack-local
 * raymath `Vector2`, invokes the raymath function, then memcpys the
 * result (when it's a Vector2) back into an Iron_Vector2 return
 * value. Vector2 is 8 bytes (two contiguous floats) — the Phase 60-02
 * _Static_assert grid pins this layout permanently.
 *
 * Vector2Equals returns int (1/0); coerced to stdbool.h bool.
 * Vector2Transform takes a raymath Matrix (64 B) as second arg —
 * passed by value; two separate memcpys marshal the Vector2 and
 * Matrix independently. */

struct Iron_Vector2 Iron_vector2_zero(void) {
    Vector2 r = Vector2Zero();
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_one(void) {
    Vector2 r = Vector2One();
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_add(struct Iron_Vector2 self, struct Iron_Vector2 other) {
    Vector2 a, b;
    memcpy(&a, &self,  sizeof(Vector2));
    memcpy(&b, &other, sizeof(Vector2));
    Vector2 r = Vector2Add(a, b);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_add_value(struct Iron_Vector2 self, float add) {
    Vector2 v;
    memcpy(&v, &self, sizeof(Vector2));
    Vector2 r = Vector2AddValue(v, add);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_subtract(struct Iron_Vector2 self, struct Iron_Vector2 other) {
    Vector2 a, b;
    memcpy(&a, &self,  sizeof(Vector2));
    memcpy(&b, &other, sizeof(Vector2));
    Vector2 r = Vector2Subtract(a, b);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_subtract_value(struct Iron_Vector2 self, float sub) {
    Vector2 v;
    memcpy(&v, &self, sizeof(Vector2));
    Vector2 r = Vector2SubtractValue(v, sub);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

float Iron_vector2_length(struct Iron_Vector2 self) {
    Vector2 v;
    memcpy(&v, &self, sizeof(Vector2));
    return Vector2Length(v);
}

float Iron_vector2_length_sqr(struct Iron_Vector2 self) {
    Vector2 v;
    memcpy(&v, &self, sizeof(Vector2));
    return Vector2LengthSqr(v);
}

float Iron_vector2_dot_product(struct Iron_Vector2 self, struct Iron_Vector2 other) {
    Vector2 a, b;
    memcpy(&a, &self,  sizeof(Vector2));
    memcpy(&b, &other, sizeof(Vector2));
    return Vector2DotProduct(a, b);
}

float Iron_vector2_distance(struct Iron_Vector2 self, struct Iron_Vector2 other) {
    Vector2 a, b;
    memcpy(&a, &self,  sizeof(Vector2));
    memcpy(&b, &other, sizeof(Vector2));
    return Vector2Distance(a, b);
}

float Iron_vector2_distance_sqr(struct Iron_Vector2 self, struct Iron_Vector2 other) {
    Vector2 a, b;
    memcpy(&a, &self,  sizeof(Vector2));
    memcpy(&b, &other, sizeof(Vector2));
    return Vector2DistanceSqr(a, b);
}

float Iron_vector2_angle(struct Iron_Vector2 self, struct Iron_Vector2 other) {
    Vector2 a, b;
    memcpy(&a, &self,  sizeof(Vector2));
    memcpy(&b, &other, sizeof(Vector2));
    return Vector2Angle(a, b);
}

float Iron_vector2_line_angle(struct Iron_Vector2 start, struct Iron_Vector2 end) {
    Vector2 a, b;
    memcpy(&a, &start, sizeof(Vector2));
    memcpy(&b, &end,   sizeof(Vector2));
    return Vector2LineAngle(a, b);
}

struct Iron_Vector2 Iron_vector2_scale(struct Iron_Vector2 self, float scale) {
    Vector2 v;
    memcpy(&v, &self, sizeof(Vector2));
    Vector2 r = Vector2Scale(v, scale);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_multiply(struct Iron_Vector2 self, struct Iron_Vector2 other) {
    Vector2 a, b;
    memcpy(&a, &self,  sizeof(Vector2));
    memcpy(&b, &other, sizeof(Vector2));
    Vector2 r = Vector2Multiply(a, b);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_negate(struct Iron_Vector2 self) {
    Vector2 v;
    memcpy(&v, &self, sizeof(Vector2));
    Vector2 r = Vector2Negate(v);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_divide(struct Iron_Vector2 self, struct Iron_Vector2 other) {
    Vector2 a, b;
    memcpy(&a, &self,  sizeof(Vector2));
    memcpy(&b, &other, sizeof(Vector2));
    Vector2 r = Vector2Divide(a, b);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_normalize(struct Iron_Vector2 self) {
    Vector2 v;
    memcpy(&v, &self, sizeof(Vector2));
    Vector2 r = Vector2Normalize(v);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_transform(struct Iron_Vector2 self, struct Iron_Matrix mat) {
    Vector2 v;
    Matrix  m;
    memcpy(&v, &self, sizeof(Vector2));
    memcpy(&m, &mat,  sizeof(Matrix));
    Vector2 r = Vector2Transform(v, m);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_lerp(struct Iron_Vector2 self, struct Iron_Vector2 other, float amount) {
    Vector2 a, b;
    memcpy(&a, &self,  sizeof(Vector2));
    memcpy(&b, &other, sizeof(Vector2));
    Vector2 r = Vector2Lerp(a, b, amount);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_reflect(struct Iron_Vector2 self, struct Iron_Vector2 normal) {
    Vector2 v, n;
    memcpy(&v, &self,   sizeof(Vector2));
    memcpy(&n, &normal, sizeof(Vector2));
    Vector2 r = Vector2Reflect(v, n);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_min(struct Iron_Vector2 self, struct Iron_Vector2 other) {
    Vector2 a, b;
    memcpy(&a, &self,  sizeof(Vector2));
    memcpy(&b, &other, sizeof(Vector2));
    Vector2 r = Vector2Min(a, b);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_max(struct Iron_Vector2 self, struct Iron_Vector2 other) {
    Vector2 a, b;
    memcpy(&a, &self,  sizeof(Vector2));
    memcpy(&b, &other, sizeof(Vector2));
    Vector2 r = Vector2Max(a, b);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_rotate(struct Iron_Vector2 self, float angle) {
    Vector2 v;
    memcpy(&v, &self, sizeof(Vector2));
    Vector2 r = Vector2Rotate(v, angle);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_move_towards(struct Iron_Vector2 self, struct Iron_Vector2 target, float max_distance) {
    Vector2 v, t;
    memcpy(&v, &self,   sizeof(Vector2));
    memcpy(&t, &target, sizeof(Vector2));
    Vector2 r = Vector2MoveTowards(v, t, max_distance);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_invert(struct Iron_Vector2 self) {
    Vector2 v;
    memcpy(&v, &self, sizeof(Vector2));
    Vector2 r = Vector2Invert(v);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_clamp(struct Iron_Vector2 self, struct Iron_Vector2 min, struct Iron_Vector2 max) {
    Vector2 v, lo, hi;
    memcpy(&v,  &self, sizeof(Vector2));
    memcpy(&lo, &min,  sizeof(Vector2));
    memcpy(&hi, &max,  sizeof(Vector2));
    Vector2 r = Vector2Clamp(v, lo, hi);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_vector2_clamp_value(struct Iron_Vector2 self, float min, float max) {
    Vector2 v;
    memcpy(&v, &self, sizeof(Vector2));
    Vector2 r = Vector2ClampValue(v, min, max);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

bool Iron_vector2_equals(struct Iron_Vector2 self, struct Iron_Vector2 other) {
    Vector2 a, b;
    memcpy(&a, &self,  sizeof(Vector2));
    memcpy(&b, &other, sizeof(Vector2));
    return (bool)(Vector2Equals(a, b) != 0);
}

struct Iron_Vector2 Iron_vector2_refract(struct Iron_Vector2 self, struct Iron_Vector2 n, float r) {
    Vector2 v, nrm;
    memcpy(&v,   &self, sizeof(Vector2));
    memcpy(&nrm, &n,    sizeof(Vector2));
    Vector2 out_v = Vector2Refract(v, nrm, r);
    struct Iron_Vector2 out;
    memcpy(&out, &out_v, sizeof(Vector2));
    return out;
}

/* Vector3 methods — 38 functions (MATH-03, raymath.h lines 621-1140).
 * Each shim memcpys struct-by-value Iron_Vector3 (12 B) into a raymath
 * Vector3, invokes the raymath function, then memcpys the result back
 * into Iron_Vector3 for return. Cross-type args (Quaternion 16 B,
 * Matrix 64 B) use one independent memcpy per struct-kind arg per the
 * Iron_ray_hit_mesh precedent (Phase 64-02). Matrix-64 B pass-by-value
 * is exactly at the -Wlarge-by-value-copy threshold (fires at strictly
 * > 64), so unproject/transform pass clean under -Wall -Wextra.
 *
 * 2 functions deferred to later plans:
 *   - Iron_vector3_to_float_v → Plan 65-03 (Float3 return type)
 *   - Iron_vector3_ortho_normalize → Plan 65-04 (tuple return) */

struct Iron_Vector3 Iron_vector3_zero(void) {
    Vector3 r = Vector3Zero();
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_one(void) {
    Vector3 r = Vector3One();
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_add(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    Vector3 r = Vector3Add(a, b);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_add_value(struct Iron_Vector3 self, float add) {
    Vector3 v;
    memcpy(&v, &self, sizeof(Vector3));
    Vector3 r = Vector3AddValue(v, add);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_subtract(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    Vector3 r = Vector3Subtract(a, b);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_subtract_value(struct Iron_Vector3 self, float sub) {
    Vector3 v;
    memcpy(&v, &self, sizeof(Vector3));
    Vector3 r = Vector3SubtractValue(v, sub);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_scale(struct Iron_Vector3 self, float scalar) {
    Vector3 v;
    memcpy(&v, &self, sizeof(Vector3));
    Vector3 r = Vector3Scale(v, scalar);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_multiply(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    Vector3 r = Vector3Multiply(a, b);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_cross_product(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    Vector3 r = Vector3CrossProduct(a, b);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_perpendicular(struct Iron_Vector3 self) {
    Vector3 v;
    memcpy(&v, &self, sizeof(Vector3));
    Vector3 r = Vector3Perpendicular(v);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

float Iron_vector3_length(struct Iron_Vector3 self) {
    Vector3 v;
    memcpy(&v, &self, sizeof(Vector3));
    return Vector3Length(v);
}

float Iron_vector3_length_sqr(struct Iron_Vector3 self) {
    Vector3 v;
    memcpy(&v, &self, sizeof(Vector3));
    return Vector3LengthSqr(v);
}

float Iron_vector3_dot_product(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    return Vector3DotProduct(a, b);
}

float Iron_vector3_distance(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    return Vector3Distance(a, b);
}

float Iron_vector3_distance_sqr(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    return Vector3DistanceSqr(a, b);
}

float Iron_vector3_angle(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    return Vector3Angle(a, b);
}

struct Iron_Vector3 Iron_vector3_negate(struct Iron_Vector3 self) {
    Vector3 v;
    memcpy(&v, &self, sizeof(Vector3));
    Vector3 r = Vector3Negate(v);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_divide(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    Vector3 r = Vector3Divide(a, b);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_normalize(struct Iron_Vector3 self) {
    Vector3 v;
    memcpy(&v, &self, sizeof(Vector3));
    Vector3 r = Vector3Normalize(v);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_project(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    Vector3 r = Vector3Project(a, b);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_reject(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    Vector3 r = Vector3Reject(a, b);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_transform(struct Iron_Vector3 self, struct Iron_Matrix mat) {
    Vector3 v;
    Matrix  m;
    memcpy(&v, &self, sizeof(Vector3));
    memcpy(&m, &mat,  sizeof(Matrix));
    Vector3 r = Vector3Transform(v, m);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_rotate_by_quaternion(struct Iron_Vector3 self, struct Iron_Quaternion q) {
    Vector3    v;
    Quaternion quat;
    memcpy(&v,    &self, sizeof(Vector3));
    memcpy(&quat, &q,    sizeof(Quaternion));
    Vector3 r = Vector3RotateByQuaternion(v, quat);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_rotate_by_axis_angle(struct Iron_Vector3 self, struct Iron_Vector3 axis, float angle) {
    Vector3 v, ax;
    memcpy(&v,  &self, sizeof(Vector3));
    memcpy(&ax, &axis, sizeof(Vector3));
    Vector3 r = Vector3RotateByAxisAngle(v, ax, angle);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_move_towards(struct Iron_Vector3 self, struct Iron_Vector3 target, float max_distance) {
    Vector3 v, t;
    memcpy(&v, &self,   sizeof(Vector3));
    memcpy(&t, &target, sizeof(Vector3));
    Vector3 r = Vector3MoveTowards(v, t, max_distance);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_lerp(struct Iron_Vector3 self, struct Iron_Vector3 other, float amount) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    Vector3 r = Vector3Lerp(a, b, amount);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_cubic_hermite(struct Iron_Vector3 self, struct Iron_Vector3 tangent1, struct Iron_Vector3 v2, struct Iron_Vector3 tangent2, float amount) {
    Vector3 v1, t1, vv2, t2;
    memcpy(&v1,  &self,     sizeof(Vector3));
    memcpy(&t1,  &tangent1, sizeof(Vector3));
    memcpy(&vv2, &v2,       sizeof(Vector3));
    memcpy(&t2,  &tangent2, sizeof(Vector3));
    Vector3 r = Vector3CubicHermite(v1, t1, vv2, t2, amount);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_reflect(struct Iron_Vector3 self, struct Iron_Vector3 normal) {
    Vector3 v, n;
    memcpy(&v, &self,   sizeof(Vector3));
    memcpy(&n, &normal, sizeof(Vector3));
    Vector3 r = Vector3Reflect(v, n);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_min(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    Vector3 r = Vector3Min(a, b);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_max(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    Vector3 r = Vector3Max(a, b);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_barycenter(struct Iron_Vector3 self, struct Iron_Vector3 a, struct Iron_Vector3 b, struct Iron_Vector3 c) {
    Vector3 pp, aa, bb, cc;
    memcpy(&pp, &self, sizeof(Vector3));
    memcpy(&aa, &a,    sizeof(Vector3));
    memcpy(&bb, &b,    sizeof(Vector3));
    memcpy(&cc, &c,    sizeof(Vector3));
    Vector3 r = Vector3Barycenter(pp, aa, bb, cc);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_unproject(struct Iron_Vector3 self, struct Iron_Matrix projection, struct Iron_Matrix view) {
    Vector3 src;
    Matrix  proj, vw;
    memcpy(&src,  &self,       sizeof(Vector3));
    memcpy(&proj, &projection, sizeof(Matrix));
    memcpy(&vw,   &view,       sizeof(Matrix));
    Vector3 r = Vector3Unproject(src, proj, vw);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_invert(struct Iron_Vector3 self) {
    Vector3 v;
    memcpy(&v, &self, sizeof(Vector3));
    Vector3 r = Vector3Invert(v);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_clamp(struct Iron_Vector3 self, struct Iron_Vector3 min, struct Iron_Vector3 max) {
    Vector3 v, mn, mx;
    memcpy(&v,  &self, sizeof(Vector3));
    memcpy(&mn, &min,  sizeof(Vector3));
    memcpy(&mx, &max,  sizeof(Vector3));
    Vector3 r = Vector3Clamp(v, mn, mx);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Vector3 Iron_vector3_clamp_value(struct Iron_Vector3 self, float min, float max) {
    Vector3 v;
    memcpy(&v, &self, sizeof(Vector3));
    Vector3 r = Vector3ClampValue(v, min, max);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

bool Iron_vector3_equals(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 a, b;
    memcpy(&a, &self,  sizeof(Vector3));
    memcpy(&b, &other, sizeof(Vector3));
    return (bool)(Vector3Equals(a, b) != 0);
}

struct Iron_Vector3 Iron_vector3_refract(struct Iron_Vector3 self, struct Iron_Vector3 n, float r) {
    Vector3 v, nrm;
    memcpy(&v,   &self, sizeof(Vector3));
    memcpy(&nrm, &n,    sizeof(Vector3));
    Vector3 out_v = Vector3Refract(v, nrm, r);
    struct Iron_Vector3 out;
    memcpy(&out, &out_v, sizeof(Vector3));
    return out;
}

/* Vector3.to_float_v (Plan 65-03, MATH-03 carried) — first Float3
 * (12 B) struct-by-value RETURN shim. Byte-copy from raymath's
 * `float3 { float v[3]; }` into `struct Iron_Float3 { float x, y, z; }` —
 * layout-identical by C contiguous-float guarantee + per-field
 * _Static_assert offsetof pins (iron_raylib_layout.c Phase 65 Plan 03). */
struct Iron_Float3 Iron_vector3_to_float_v(struct Iron_Vector3 self) {
    Vector3 v;
    memcpy(&v, &self, sizeof(Vector3));
    float3 r = Vector3ToFloatV(v);
    struct Iron_Float3 out;
    memcpy(&out, &r, sizeof(float3));
    return out;
}

/* ── Vector4 methods (Phase 65 Plan 03, MATH-04) ───────────────────
 * 22 shims mirroring raymath Vector4* (lines 1232-1440). 16 B struct
 * pass-by-value in/out reuses the Rectangle template from Phase 63.
 * Vector4Equals returns int → explicit (bool)(... != 0) coercion. */

struct Iron_Vector4 Iron_vector4_zero(void) {
    Vector4 r = Vector4Zero();
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_one(void) {
    Vector4 r = Vector4One();
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_add(struct Iron_Vector4 self, struct Iron_Vector4 other) {
    Vector4 a, b;
    memcpy(&a, &self,  sizeof(Vector4));
    memcpy(&b, &other, sizeof(Vector4));
    Vector4 r = Vector4Add(a, b);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_add_value(struct Iron_Vector4 self, float add) {
    Vector4 v;
    memcpy(&v, &self, sizeof(Vector4));
    Vector4 r = Vector4AddValue(v, add);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_subtract(struct Iron_Vector4 self, struct Iron_Vector4 other) {
    Vector4 a, b;
    memcpy(&a, &self,  sizeof(Vector4));
    memcpy(&b, &other, sizeof(Vector4));
    Vector4 r = Vector4Subtract(a, b);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_subtract_value(struct Iron_Vector4 self, float sub) {
    Vector4 v;
    memcpy(&v, &self, sizeof(Vector4));
    Vector4 r = Vector4SubtractValue(v, sub);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

float Iron_vector4_length(struct Iron_Vector4 self) {
    Vector4 v;
    memcpy(&v, &self, sizeof(Vector4));
    return Vector4Length(v);
}

float Iron_vector4_length_sqr(struct Iron_Vector4 self) {
    Vector4 v;
    memcpy(&v, &self, sizeof(Vector4));
    return Vector4LengthSqr(v);
}

float Iron_vector4_dot_product(struct Iron_Vector4 self, struct Iron_Vector4 other) {
    Vector4 a, b;
    memcpy(&a, &self,  sizeof(Vector4));
    memcpy(&b, &other, sizeof(Vector4));
    return Vector4DotProduct(a, b);
}

float Iron_vector4_distance(struct Iron_Vector4 self, struct Iron_Vector4 other) {
    Vector4 a, b;
    memcpy(&a, &self,  sizeof(Vector4));
    memcpy(&b, &other, sizeof(Vector4));
    return Vector4Distance(a, b);
}

float Iron_vector4_distance_sqr(struct Iron_Vector4 self, struct Iron_Vector4 other) {
    Vector4 a, b;
    memcpy(&a, &self,  sizeof(Vector4));
    memcpy(&b, &other, sizeof(Vector4));
    return Vector4DistanceSqr(a, b);
}

struct Iron_Vector4 Iron_vector4_scale(struct Iron_Vector4 self, float scale) {
    Vector4 v;
    memcpy(&v, &self, sizeof(Vector4));
    Vector4 r = Vector4Scale(v, scale);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_multiply(struct Iron_Vector4 self, struct Iron_Vector4 other) {
    Vector4 a, b;
    memcpy(&a, &self,  sizeof(Vector4));
    memcpy(&b, &other, sizeof(Vector4));
    Vector4 r = Vector4Multiply(a, b);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_negate(struct Iron_Vector4 self) {
    Vector4 v;
    memcpy(&v, &self, sizeof(Vector4));
    Vector4 r = Vector4Negate(v);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_divide(struct Iron_Vector4 self, struct Iron_Vector4 other) {
    Vector4 a, b;
    memcpy(&a, &self,  sizeof(Vector4));
    memcpy(&b, &other, sizeof(Vector4));
    Vector4 r = Vector4Divide(a, b);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_normalize(struct Iron_Vector4 self) {
    Vector4 v;
    memcpy(&v, &self, sizeof(Vector4));
    Vector4 r = Vector4Normalize(v);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_min(struct Iron_Vector4 self, struct Iron_Vector4 other) {
    Vector4 a, b;
    memcpy(&a, &self,  sizeof(Vector4));
    memcpy(&b, &other, sizeof(Vector4));
    Vector4 r = Vector4Min(a, b);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_max(struct Iron_Vector4 self, struct Iron_Vector4 other) {
    Vector4 a, b;
    memcpy(&a, &self,  sizeof(Vector4));
    memcpy(&b, &other, sizeof(Vector4));
    Vector4 r = Vector4Max(a, b);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_lerp(struct Iron_Vector4 self, struct Iron_Vector4 other, float amount) {
    Vector4 a, b;
    memcpy(&a, &self,  sizeof(Vector4));
    memcpy(&b, &other, sizeof(Vector4));
    Vector4 r = Vector4Lerp(a, b, amount);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_move_towards(struct Iron_Vector4 self, struct Iron_Vector4 target, float max_distance) {
    Vector4 v, t;
    memcpy(&v, &self,   sizeof(Vector4));
    memcpy(&t, &target, sizeof(Vector4));
    Vector4 r = Vector4MoveTowards(v, t, max_distance);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

struct Iron_Vector4 Iron_vector4_invert(struct Iron_Vector4 self) {
    Vector4 v;
    memcpy(&v, &self, sizeof(Vector4));
    Vector4 r = Vector4Invert(v);
    struct Iron_Vector4 out;
    memcpy(&out, &r, sizeof(Vector4));
    return out;
}

bool Iron_vector4_equals(struct Iron_Vector4 self, struct Iron_Vector4 other) {
    Vector4 a, b;
    memcpy(&a, &self,  sizeof(Vector4));
    memcpy(&b, &other, sizeof(Vector4));
    return (bool)(Vector4Equals(a, b) != 0);
}

/* ── Matrix methods (Phase 65 Plan 03, MATH-05) ────────────────────
 * 21 of 22 shims. Decompose deferred to Plan 65-04 (3-tuple out-param).
 * First 64 B struct-by-value RETURN surface in the codebase — validated
 * zero-warning under -Wall -Wextra (clang threshold fires at strictly
 * >64, not >=64). Frustum/Perspective/Ortho widen Iron Float32 to
 * raymath double via (double) casts. */

float Iron_matrix_determinant(struct Iron_Matrix self) {
    Matrix m;
    memcpy(&m, &self, sizeof(Matrix));
    return MatrixDeterminant(m);
}

float Iron_matrix_trace(struct Iron_Matrix self) {
    Matrix m;
    memcpy(&m, &self, sizeof(Matrix));
    return MatrixTrace(m);
}

struct Iron_Matrix Iron_matrix_transpose(struct Iron_Matrix self) {
    Matrix m;
    memcpy(&m, &self, sizeof(Matrix));
    Matrix r = MatrixTranspose(m);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_invert(struct Iron_Matrix self) {
    Matrix m;
    memcpy(&m, &self, sizeof(Matrix));
    Matrix r = MatrixInvert(m);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_identity(void) {
    Matrix r = MatrixIdentity();
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_add(struct Iron_Matrix self, struct Iron_Matrix other) {
    Matrix a, b;
    memcpy(&a, &self,  sizeof(Matrix));
    memcpy(&b, &other, sizeof(Matrix));
    Matrix r = MatrixAdd(a, b);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_subtract(struct Iron_Matrix self, struct Iron_Matrix other) {
    Matrix a, b;
    memcpy(&a, &self,  sizeof(Matrix));
    memcpy(&b, &other, sizeof(Matrix));
    Matrix r = MatrixSubtract(a, b);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_multiply(struct Iron_Matrix self, struct Iron_Matrix other) {
    Matrix a, b;
    memcpy(&a, &self,  sizeof(Matrix));
    memcpy(&b, &other, sizeof(Matrix));
    Matrix r = MatrixMultiply(a, b);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_translate(float x, float y, float z) {
    Matrix r = MatrixTranslate(x, y, z);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_rotate(struct Iron_Vector3 axis, float angle) {
    Vector3 a;
    memcpy(&a, &axis, sizeof(Vector3));
    Matrix r = MatrixRotate(a, angle);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_rotate_x(float angle) {
    Matrix r = MatrixRotateX(angle);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_rotate_y(float angle) {
    Matrix r = MatrixRotateY(angle);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_rotate_z(float angle) {
    Matrix r = MatrixRotateZ(angle);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_rotate_xyz(struct Iron_Vector3 angle) {
    Vector3 a;
    memcpy(&a, &angle, sizeof(Vector3));
    Matrix r = MatrixRotateXYZ(a);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_rotate_zyx(struct Iron_Vector3 angle) {
    Vector3 a;
    memcpy(&a, &angle, sizeof(Vector3));
    Matrix r = MatrixRotateZYX(a);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_scale(float x, float y, float z) {
    Matrix r = MatrixScale(x, y, z);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_frustum(float left, float right, float bottom, float top, float near_plane, float far_plane) {
    /* raymath widens to double; Iron-side is Float32. */
    Matrix r = MatrixFrustum((double)left, (double)right, (double)bottom, (double)top, (double)near_plane, (double)far_plane);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_perspective(float fovy, float aspect, float near_plane, float far_plane) {
    Matrix r = MatrixPerspective((double)fovy, (double)aspect, (double)near_plane, (double)far_plane);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_ortho(float left, float right, float bottom, float top, float near_plane, float far_plane) {
    Matrix r = MatrixOrtho((double)left, (double)right, (double)bottom, (double)top, (double)near_plane, (double)far_plane);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_matrix_look_at(struct Iron_Vector3 eye, struct Iron_Vector3 target, struct Iron_Vector3 up) {
    Vector3 e, t, u;
    memcpy(&e, &eye,    sizeof(Vector3));
    memcpy(&t, &target, sizeof(Vector3));
    memcpy(&u, &up,     sizeof(Vector3));
    Matrix r = MatrixLookAt(e, t, u);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Float16 Iron_matrix_to_float_v(struct Iron_Matrix self) {
    Matrix m;
    memcpy(&m, &self, sizeof(Matrix));
    float16 r = MatrixToFloatV(m);
    struct Iron_Float16 out;
    memcpy(&out, &r, sizeof(float16));
    return out;
}

/* ── Phase 65 Plan 04 — out-param tuple shims ──────────────────────
 * Three shims packaging raymath out-parameter results into tuple
 * returns: MatrixDecompose (3-tuple), Vector3OrthoNormalize (2-tuple
 * mutating both args), QuaternionToAxisAngle (2-tuple). Tuple
 * typedefs (Iron_Tuple_Vector3_Quaternion_Vector3, _Vector3_Vector3,
 * _Vector3_Float32) are guarded in iron_raylib.h and auto-emitted
 * by ironc into consumer C TUs via emit_helpers.c:260-294.
 *
 * MatrixDecompose: first 3-tuple return surface in the codebase.
 * Task 1 probe confirmed the auto-emit path is arity-agnostic. */
Iron_Tuple_Vector3_Quaternion_Vector3 Iron_matrix_decompose(struct Iron_Matrix self) {
    Matrix m;
    memcpy(&m, &self, sizeof(Matrix));
    Vector3    translation, scale;
    Quaternion rotation;
    MatrixDecompose(m, &translation, &rotation, &scale);
    Iron_Tuple_Vector3_Quaternion_Vector3 out;
    memcpy(&out.v0, &translation, sizeof(Vector3));
    memcpy(&out.v1, &rotation,    sizeof(Quaternion));
    memcpy(&out.v2, &scale,       sizeof(Vector3));
    return out;
}

Iron_Tuple_Vector3_Vector3 Iron_vector3_ortho_normalize(struct Iron_Vector3 self, struct Iron_Vector3 other) {
    Vector3 c1, c2;
    memcpy(&c1, &self,  sizeof(Vector3));
    memcpy(&c2, &other, sizeof(Vector3));
    Vector3OrthoNormalize(&c1, &c2);    /* mutates both locals */
    Iron_Tuple_Vector3_Vector3 out;
    memcpy(&out.v0, &c1, sizeof(Vector3));
    memcpy(&out.v1, &c2, sizeof(Vector3));
    return out;
}

/* ── Phase 65 Plan 04 — Quaternion methods (MATH-06, 24 shims) ─────
 * 24 of 24 raymath Quaternion RMAPI functions. Same 16 B struct-by-
 * value in/out template as Vector4. Cross-type shims (from_matrix /
 * to_matrix / transform / from_vector3_to_vector3 / to_euler /
 * from_axis_angle) use one memcpy per struct-kind arg per Phase 64
 * Iron_ray_hit_mesh precedent. QuaternionEquals returns int → shim
 * coerces to bool. */
struct Iron_Quaternion Iron_quaternion_add(struct Iron_Quaternion self, struct Iron_Quaternion other) {
    Quaternion a, b;
    memcpy(&a, &self,  sizeof(Quaternion));
    memcpy(&b, &other, sizeof(Quaternion));
    Quaternion r = QuaternionAdd(a, b);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_add_value(struct Iron_Quaternion self, float add) {
    Quaternion q;
    memcpy(&q, &self, sizeof(Quaternion));
    Quaternion r = QuaternionAddValue(q, add);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_subtract(struct Iron_Quaternion self, struct Iron_Quaternion other) {
    Quaternion a, b;
    memcpy(&a, &self,  sizeof(Quaternion));
    memcpy(&b, &other, sizeof(Quaternion));
    Quaternion r = QuaternionSubtract(a, b);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_subtract_value(struct Iron_Quaternion self, float sub) {
    Quaternion q;
    memcpy(&q, &self, sizeof(Quaternion));
    Quaternion r = QuaternionSubtractValue(q, sub);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_identity(void) {
    Quaternion r = QuaternionIdentity();
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

float Iron_quaternion_length(struct Iron_Quaternion self) {
    Quaternion q;
    memcpy(&q, &self, sizeof(Quaternion));
    return QuaternionLength(q);
}

struct Iron_Quaternion Iron_quaternion_normalize(struct Iron_Quaternion self) {
    Quaternion q;
    memcpy(&q, &self, sizeof(Quaternion));
    Quaternion r = QuaternionNormalize(q);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_invert(struct Iron_Quaternion self) {
    Quaternion q;
    memcpy(&q, &self, sizeof(Quaternion));
    Quaternion r = QuaternionInvert(q);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_multiply(struct Iron_Quaternion self, struct Iron_Quaternion other) {
    Quaternion a, b;
    memcpy(&a, &self,  sizeof(Quaternion));
    memcpy(&b, &other, sizeof(Quaternion));
    Quaternion r = QuaternionMultiply(a, b);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_scale(struct Iron_Quaternion self, float mul) {
    Quaternion q;
    memcpy(&q, &self, sizeof(Quaternion));
    Quaternion r = QuaternionScale(q, mul);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_divide(struct Iron_Quaternion self, struct Iron_Quaternion other) {
    Quaternion a, b;
    memcpy(&a, &self,  sizeof(Quaternion));
    memcpy(&b, &other, sizeof(Quaternion));
    Quaternion r = QuaternionDivide(a, b);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_lerp(struct Iron_Quaternion self, struct Iron_Quaternion other, float amount) {
    Quaternion a, b;
    memcpy(&a, &self,  sizeof(Quaternion));
    memcpy(&b, &other, sizeof(Quaternion));
    Quaternion r = QuaternionLerp(a, b, amount);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_nlerp(struct Iron_Quaternion self, struct Iron_Quaternion other, float amount) {
    Quaternion a, b;
    memcpy(&a, &self,  sizeof(Quaternion));
    memcpy(&b, &other, sizeof(Quaternion));
    Quaternion r = QuaternionNlerp(a, b, amount);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_slerp(struct Iron_Quaternion self, struct Iron_Quaternion other, float amount) {
    Quaternion a, b;
    memcpy(&a, &self,  sizeof(Quaternion));
    memcpy(&b, &other, sizeof(Quaternion));
    Quaternion r = QuaternionSlerp(a, b, amount);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_cubic_hermite_spline(struct Iron_Quaternion self, struct Iron_Quaternion out_tangent1, struct Iron_Quaternion q2, struct Iron_Quaternion in_tangent2, float t) {
    Quaternion a, ot, b, it;
    memcpy(&a,  &self,         sizeof(Quaternion));
    memcpy(&ot, &out_tangent1, sizeof(Quaternion));
    memcpy(&b,  &q2,           sizeof(Quaternion));
    memcpy(&it, &in_tangent2,  sizeof(Quaternion));
    Quaternion r = QuaternionCubicHermiteSpline(a, ot, b, it, t);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_from_vector3_to_vector3(struct Iron_Vector3 from, struct Iron_Vector3 to) {
    Vector3 f, t;
    memcpy(&f, &from, sizeof(Vector3));
    memcpy(&t, &to,   sizeof(Vector3));
    Quaternion r = QuaternionFromVector3ToVector3(f, t);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Quaternion Iron_quaternion_from_matrix(struct Iron_Matrix mat) {
    Matrix m;
    memcpy(&m, &mat, sizeof(Matrix));
    Quaternion r = QuaternionFromMatrix(m);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Matrix Iron_quaternion_to_matrix(struct Iron_Quaternion self) {
    Quaternion q;
    memcpy(&q, &self, sizeof(Quaternion));
    Matrix r = QuaternionToMatrix(q);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Quaternion Iron_quaternion_from_axis_angle(struct Iron_Vector3 axis, float angle) {
    Vector3 a;
    memcpy(&a, &axis, sizeof(Vector3));
    Quaternion r = QuaternionFromAxisAngle(a, angle);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

Iron_Tuple_Vector3_Float32 Iron_quaternion_to_axis_angle(struct Iron_Quaternion self) {
    Quaternion q;
    memcpy(&q, &self, sizeof(Quaternion));
    Vector3 axis = { 0 };
    float   angle = 0.0f;
    QuaternionToAxisAngle(q, &axis, &angle);
    Iron_Tuple_Vector3_Float32 out;
    memcpy(&out.v0, &axis, sizeof(Vector3));
    out.v1 = angle;
    return out;
}

struct Iron_Quaternion Iron_quaternion_from_euler(float pitch, float yaw, float roll) {
    Quaternion r = QuaternionFromEuler(pitch, yaw, roll);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

struct Iron_Vector3 Iron_quaternion_to_euler(struct Iron_Quaternion self) {
    Quaternion q;
    memcpy(&q, &self, sizeof(Quaternion));
    Vector3 r = QuaternionToEuler(q);
    struct Iron_Vector3 out;
    memcpy(&out, &r, sizeof(Vector3));
    return out;
}

struct Iron_Quaternion Iron_quaternion_transform(struct Iron_Quaternion self, struct Iron_Matrix mat) {
    Quaternion q;
    Matrix     m;
    memcpy(&q, &self, sizeof(Quaternion));
    memcpy(&m, &mat,  sizeof(Matrix));
    Quaternion r = QuaternionTransform(q, m);
    struct Iron_Quaternion out;
    memcpy(&out, &r, sizeof(Quaternion));
    return out;
}

bool Iron_quaternion_equals(struct Iron_Quaternion self, struct Iron_Quaternion other) {
    Quaternion a, b;
    memcpy(&a, &self,  sizeof(Quaternion));
    memcpy(&b, &other, sizeof(Quaternion));
    return (bool)(QuaternionEquals(a, b) != 0);
}

/* ── Textures & Images (Phase 66) ─────────────────────────────────── */

/* Color math — TEX-13 (Plan 66-01).
 *
 * Template for every Color-in / Color-out shim:
 *   1. memcpy Iron_Color args into local raylib Color values,
 *   2. call the corresponding raylib function,
 *   3. memcpy the returned raylib struct back into an Iron_Color out,
 *   4. return the out struct by value.
 *
 * ColorIsEqual returns a raylib C `bool` (int under the hood on some
 * toolchains) — coerced to Iron Bool via `(bool)(... != 0)` per the
 * Phase 62 precedent used for Vector2Equals/Vector3Equals/Vector4Equals.
 *
 * GetPixelColor / SetPixelColor read and write through a `void *` and
 * are not bound (#1942): Image.get_color and Image.draw_pixel do the same
 * inside an image's bounds.
 */

bool Iron_color_is_equal(struct Iron_Color c1, struct Iron_Color c2) {
    Color a, b;
    memcpy(&a, &c1, sizeof(Color));
    memcpy(&b, &c2, sizeof(Color));
    return (bool)(ColorIsEqual(a, b) != 0);
}

struct Iron_Color Iron_color_fade(struct Iron_Color c, float alpha) {
    Color col;
    memcpy(&col, &c, sizeof(Color));
    Color r = Fade(col, alpha);
    struct Iron_Color out;
    memcpy(&out, &r, sizeof(struct Iron_Color));
    return out;
}

int32_t Iron_color_to_int(struct Iron_Color c) {
    Color col;
    memcpy(&col, &c, sizeof(Color));
    return (int32_t)ColorToInt(col);
}

struct Iron_Vector4 Iron_color_normalize(struct Iron_Color c) {
    Color col;
    memcpy(&col, &c, sizeof(Color));
    Vector4 v = ColorNormalize(col);
    struct Iron_Vector4 out;
    memcpy(&out, &v, sizeof(struct Iron_Vector4));
    return out;
}

struct Iron_Color Iron_color_from_normalized(struct Iron_Vector4 v) {
    Vector4 rv;
    memcpy(&rv, &v, sizeof(Vector4));
    Color r = ColorFromNormalized(rv);
    struct Iron_Color out;
    memcpy(&out, &r, sizeof(struct Iron_Color));
    return out;
}

struct Iron_Vector3 Iron_color_to_hsv(struct Iron_Color c) {
    Color col;
    memcpy(&col, &c, sizeof(Color));
    Vector3 v = ColorToHSV(col);
    struct Iron_Vector3 out;
    memcpy(&out, &v, sizeof(struct Iron_Vector3));
    return out;
}

struct Iron_Color Iron_color_from_hsv(float hue, float saturation, float value) {
    Color r = ColorFromHSV(hue, saturation, value);
    struct Iron_Color out;
    memcpy(&out, &r, sizeof(struct Iron_Color));
    return out;
}

struct Iron_Color Iron_color_tint(struct Iron_Color c, struct Iron_Color tint) {
    Color col, tn;
    memcpy(&col, &c,    sizeof(Color));
    memcpy(&tn,  &tint, sizeof(Color));
    Color r = ColorTint(col, tn);
    struct Iron_Color out;
    memcpy(&out, &r, sizeof(struct Iron_Color));
    return out;
}

struct Iron_Color Iron_color_brightness(struct Iron_Color c, float factor) {
    Color col;
    memcpy(&col, &c, sizeof(Color));
    Color r = ColorBrightness(col, factor);
    struct Iron_Color out;
    memcpy(&out, &r, sizeof(struct Iron_Color));
    return out;
}

struct Iron_Color Iron_color_contrast(struct Iron_Color c, float contrast) {
    Color col;
    memcpy(&col, &c, sizeof(Color));
    Color r = ColorContrast(col, contrast);
    struct Iron_Color out;
    memcpy(&out, &r, sizeof(struct Iron_Color));
    return out;
}

struct Iron_Color Iron_color_alpha(struct Iron_Color c, float alpha) {
    Color col;
    memcpy(&col, &c, sizeof(Color));
    Color r = ColorAlpha(col, alpha);
    struct Iron_Color out;
    memcpy(&out, &r, sizeof(struct Iron_Color));
    return out;
}

struct Iron_Color Iron_color_alpha_blend(struct Iron_Color dst, struct Iron_Color src, struct Iron_Color tint) {
    Color d, s, t;
    memcpy(&d, &dst,  sizeof(Color));
    memcpy(&s, &src,  sizeof(Color));
    memcpy(&t, &tint, sizeof(Color));
    Color r = ColorAlphaBlend(d, s, t);
    struct Iron_Color out;
    memcpy(&out, &r, sizeof(struct Iron_Color));
    return out;
}

struct Iron_Color Iron_color_lerp(struct Iron_Color c1, struct Iron_Color c2, float factor) {
    Color a, b;
    memcpy(&a, &c1, sizeof(Color));
    memcpy(&b, &c2, sizeof(Color));
    Color r = ColorLerp(a, b, factor);
    struct Iron_Color out;
    memcpy(&out, &r, sizeof(struct Iron_Color));
    return out;
}

struct Iron_Color Iron_color_from_int(uint32_t hex_value) {
    Color r = GetColor(hex_value);
    struct Iron_Color out;
    memcpy(&out, &r, sizeof(struct Iron_Color));
    return out;
}

int32_t Iron_color_pixel_data_size(int32_t width, int32_t height, int32_t format) {
    return (int32_t)GetPixelDataSize((int)width, (int)height, (int)format);
}

/* ════════════════════════════════════════════════════════════════════
 * Image I/O + Generation + Extraction (Plan 66-02 — TEX-01, narrowed
 * TEX-02, TEX-03, narrowed TEX-04, TEX-06).
 *
 * DEFERRED to a later phase per RESEARCH Pitfall 7 ([UInt8] FFI gap):
 *   LoadImageRaw, LoadImageFromMemory, LoadImageAnimFromMemory,
 *   ExportImageToMemory — all four take or return a raw unsigned-char
 *   buffer that Iron cannot yet express as a function parameter.
 *
 * Shim template (every Image-out function follows this shape):
 *   1. memcpy Iron args (Image / Color / Rectangle) into raylib locals,
 *   2. call the raylib function,
 *   3. memcpy the returned raylib struct back into an Iron mirror out,
 *   4. return by value.
 *
 * String arguments cross the FFI via iron_string_cstr(&s) (Phase 61
 * precedent used ~10 times in this file).
 * ════════════════════════════════════════════════════════════════════ */

/* TEX-01 + narrowed TEX-02 (file-path load + screen/texture sources) */
static struct Iron_Image loaded_image(Image image, const char *path, const char *extension) {
    if (image.data) succeed();
    else fail_load(path, extension);
    return hold_image(image);
}

struct Iron_Image Iron_image__load(Iron_String path) {
    const char *file = iron_string_cstr(&path);
    attempt();
    return loaded_image(LoadImage(file), file, extension_of(file));
}

void Iron_image_unload(struct Iron_Image img) {
    RL_TAKE(Image, image, src, &img, "Image.unload");
    UnloadImage(src);
}

bool Iron_image_is_valid(struct Iron_Image img) {
    RL_TRY(Image, image, src, &img);
    return (bool)(IsImageValid(src) != 0);
}

/* The image has the frames one under the other. */
Iron_Tuple_Image_Int32 Iron_image__load_anim(Iron_String path) {
    const char *file = iron_string_cstr(&path);
    int frames = 0;
    attempt();
    Image image = LoadImageAnim(file, &frames);
    return (Iron_Tuple_Image_Int32){.v0 = loaded_image(image, file, extension_of(file)), .v1 = frames};
}

struct Iron_Image Iron_image__from_texture(const struct Iron_Texture *tex) {
    IRON_RL_NEED_WINDOW("Image.from_texture");
    RL_USE(Texture, texture, t, tex, "Image.from_texture");
    attempt();
    if (t.id == 0) {
        fail(FAILED_EMPTY, NULL);
        return (struct Iron_Image){0};
    }
    return read_image(LoadImageFromTexture(t));
}

struct Iron_Image Iron_image__from_screen(void) {
    IRON_RL_NEED_WINDOW("Image.from_screen");
    return image_from_screen();
}

/* TEX-03 procedural generators (9 functions) */
/* The image generators allocate width*height pixels, counted in int and
 * unchecked: a product that wraps gives a buffer smaller than the size
 * the image then claims, and a negative one gives none. An image has at
 * least one pixel, and its four bytes a pixel fit int; for any other size
 * the generators give the empty image, as a load that failed (#1944). */
static bool iron_rl_image_size(int32_t width, int32_t height) {
    return width >= 1 && height >= 1 && (int64_t)width * (int64_t)height <= INT32_MAX / 4;
}

/* The other half of the check (#1971): what the image itself is. raylib
 * trusts its format and its mipmap count. An operation on pixels works on
 * an image that has data, a size counted in int and one of the thirteen
 * uncompressed formats; any other image comes back as it was (or the
 * answer is the empty one). */
static bool iron_rl_image_pixels(const struct Iron_Image *img, const char *call) {
    if (!img->_data || img->width < 1 || img->height < 1 || img->mipmaps < 1) return false;
    if (img->format < PIXELFORMAT_UNCOMPRESSED_GRAYSCALE || img->format > PIXELFORMAT_UNCOMPRESSED_R16G16B16A16) {
        TraceLog(LOG_WARNING, "IMAGE: %s does not work on a compressed format", call);
        return false;
    }
    int64_t pixel = GetPixelDataSize(1, 1, img->format);
    return (int64_t)img->width * (int64_t)img->height <= INT32_MAX / (pixel > 4 ? pixel : 4);
}

/* Stops the program: a rectangle that lies beside its image (#1888). */
static void no_pixel_on(const char *call, Rectangle r, Image image) {
    iron_panic_rectangle_beside(call, r.x, r.y, r.width, r.height, image.width, image.height);
}

/* Bytes of all mipmap levels of an image down to 1x1. */
static int64_t iron_rl_mipmap_bytes(int64_t width, int64_t height, int64_t pixel) {
    int64_t bytes = width * height * pixel;
    while (width > 1 || height > 1) {
        width = width > 1 ? width / 2 : 1;
        height = height > 1 ? height / 2 : 1;
        bytes += width * height * pixel;
    }
    return bytes;
}

/* RL_EDIT(src, img, "Image.crop"): RL_TAKE for an operation that replaces
 * the pixels. raylib gives the image a new buffer for its first level only
 * and leaves the count of levels as it was, so that a copy or an upload
 * then reads past it: the count is 1 before raylib sees the image. */
#define RL_EDIT(name, value, call) \
    if (!iron_rl_image_pixels(&(value), call)) { \
        check_held((value)._held, "Image", call); \
        return value; \
    } \
    RL_TAKE(Image, image, name, &(value), call); \
    name.mipmaps = 1

/* RL_PAINT: RL_USE for an operation that writes into the pixels. */
#define RL_PAINT(name, value, call) \
    RL_USE(Image, image, name, &(value), call); \
    if (!iron_rl_image_pixels(&(value), call)) return value

struct Iron_Image Iron_image_color(struct Iron_Image self, int32_t width, int32_t height, struct Iron_Color color) {
    (void)self;
    Color col;
    memcpy(&col, &color, sizeof(Color));
    Image src = { 0 };
    if (iron_rl_image_size(width, height)) src = GenImageColor((int)width, (int)height, col);
    return hold_image(src);
}

struct Iron_Image Iron_image_gradient_linear(struct Iron_Image self, int32_t width, int32_t height, int32_t direction,
                                              struct Iron_Color start, struct Iron_Color finish) {
    (void)self;
    Color a, b;
    memcpy(&a, &start,  sizeof(Color));
    memcpy(&b, &finish, sizeof(Color));
    Image src = { 0 };
    if (iron_rl_image_size(width, height)) {
        src = GenImageGradientLinear((int)width, (int)height, (int)direction, a, b);
    }
    return hold_image(src);
}

struct Iron_Image Iron_image_gradient_radial(struct Iron_Image self, int32_t width, int32_t height, float density,
                                              struct Iron_Color inner, struct Iron_Color outer) {
    (void)self;
    Color i, o;
    memcpy(&i, &inner, sizeof(Color));
    memcpy(&o, &outer, sizeof(Color));
    Image src = { 0 };
    if (iron_rl_image_size(width, height)) src = GenImageGradientRadial((int)width, (int)height, density, i, o);
    return hold_image(src);
}

struct Iron_Image Iron_image_gradient_square(struct Iron_Image self, int32_t width, int32_t height, float density,
                                              struct Iron_Color inner, struct Iron_Color outer) {
    (void)self;
    Color i, o;
    memcpy(&i, &inner, sizeof(Color));
    memcpy(&o, &outer, sizeof(Color));
    Image src = { 0 };
    if (iron_rl_image_size(width, height)) src = GenImageGradientSquare((int)width, (int)height, density, i, o);
    return hold_image(src);
}

struct Iron_Image Iron_image_checked(struct Iron_Image self, int32_t width, int32_t height, int32_t checks_x, int32_t checks_y,
                                      struct Iron_Color c1, struct Iron_Color c2) {
    (void)self;
    Color a, b;
    memcpy(&a, &c1, sizeof(Color));
    memcpy(&b, &c2, sizeof(Color));
    /* The size of a check divides each coordinate. */
    Image src = { 0 };
    if (iron_rl_image_size(width, height) && checks_x >= 1 && checks_y >= 1) {
        src = GenImageChecked((int)width, (int)height, (int)checks_x, (int)checks_y, a, b);
    }
    return hold_image(src);
}

struct Iron_Image Iron_image_white_noise(struct Iron_Image self, int32_t width, int32_t height, float factor) {
    (void)self;
    Image src = { 0 };
    if (iron_rl_image_size(width, height)) src = GenImageWhiteNoise((int)width, (int)height, factor);
    return hold_image(src);
}

struct Iron_Image Iron_image_perlin_noise(struct Iron_Image self, int32_t width, int32_t height, int32_t offset_x,
                                           int32_t offset_y, float scale) {
    (void)self;
    Image src = { 0 };
    if (iron_rl_image_size(width, height)) {
        src = GenImagePerlinNoise((int)width, (int)height, (int)offset_x, (int)offset_y, scale);
    }
    return hold_image(src);
}

struct Iron_Image Iron_image_cellular(struct Iron_Image self, int32_t width, int32_t height, int32_t tile_size) {
    (void)self;
    /* The tile size divides the width and the height. */
    Image src = { 0 };
    if (iron_rl_image_size(width, height) && tile_size >= 1) {
        src = GenImageCellular((int)width, (int)height, (int)tile_size);
    }
    return hold_image(src);
}

/* GenImageText(width, height, text) — grayscale bitmap from text using
 * the default font. Requires Window.init() first (default font isn't
 * loaded until the raylib context is up; RESEARCH Pitfall 4). */
struct Iron_Image Iron_image_text(struct Iron_Image self, int32_t width, int32_t height, Iron_String text) {
    (void)self;
    const char *ctext = iron_string_cstr(&text);
    Image src = { 0 };
    if (iron_rl_image_size(width, height)) src = GenImageText((int)width, (int)height, ctext ? ctext : "");
    return hold_image(src);
}

/* narrowed TEX-04 (file export — ExportImageToMemory deferred) */
bool Iron_image__export(struct Iron_Image img, Iron_String path) {
    RL_USE(Image, image, src, &img, "Image.export");
    const char *cpath = iron_string_cstr(&path);
    if (!cpath) cpath = "";
    /* The bytes of a compressed image go into a .ktx or a .raw file as they
     * are; the other formats need its pixels. */
    attempt();
    if (!src.data) {
        fail(FAILED_EMPTY, NULL);
        return false;
    }
    if (!IsFileExtension(cpath, ".ktx;.raw") && !iron_rl_image_pixels(&img, "Image.export")) return end_write(false, cpath);
    return end_write(ExportImage(src, cpath), cpath);
}

/* Match GetFileNameWithoutExt: truncate the basename to 255 bytes before
 * looking for the last dot. A leading dot belongs to the stem. */
static void file_stem(const char *path, char stem[256]) {
    snprintf(stem, 256, "%s", GetFileName(path));
    char *dot = strrchr(stem, '.');
    if (dot && dot != stem) *dot = 0;
}

/* The four AsCode exporters share a header and array layout. Append to a
 * private growing buffer, including for meshes larger than raylib's 64 MiB
 * estimate. SaveFileText preserves raylib's configured file writer. */
static void code_printf(Iron_SBRT *out, const char *fmt, ...) {
    iron_sb_reserve(out, 64);
    size_t space = (size_t)(out->capacity - out->length) + 1;
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf((char *)(uintptr_t)out->data + out->length, space, fmt, args);
    va_end(args);
    if (n < 0) iron_oom_abort("raylib code exporter: formatting failed");
    if ((size_t)n >= space) {
        iron_sb_reserve(out, n);
        va_start(args, fmt);
        vsnprintf((char *)(uintptr_t)out->data + out->length, (size_t)n + 1, fmt, args);
        va_end(args);
    }
    out->length += n;
}

static void code_header(Iron_SBRT *out, const char *path, char name[256],
                        const char *description, const char *years, bool wave, bool data) {
    file_stem(path, name);
    for (char *p = name; *p; p++) {
        if (*p >= 'a' && *p <= 'z') *p -= 32;
        else if (data && strchr(".-?!+", *p)) *p = '_';
    }
    const char *rule = "////////////////////////////////////////////////////////////////////////////////////////";
    int width = wave ? 82 : 88;
    if (wave) iron_sb_push_byte(out, '\n');
    code_printf(out, "%.*s\n", width, rule);
    char copyright[80];
    snprintf(copyright, sizeof(copyright), "Copyright (c) %s Ramon Santamaria (@raysan5)", years);
    const char *lines[] = {"", description, "", "more info and bugs-report:  github.com/raysan5/raylib",
                           "feedback and support:       ray[at]raylib.com", "", copyright, ""};
    for (size_t i = 0; i < sizeof(lines)/sizeof(lines[0]); i++)
        code_printf(out, "// %-*s //\n", width - 6, lines[i]);
    code_printf(out, "%.*s\n\n", width, rule);
}

static bool code_save(Iron_SBRT *out, const char *path) {
    Iron_String text = iron_sb_finish(out);
    bool ok = SaveFileText(path, iron_string_cstr(&text));
    iron_string_release(&text);
    return end_write(ok, path);
}

static void code_bytes(Iron_SBRT *out, const uint8_t *bytes, size_t count, bool wave) {
    for (size_t i = 0; i < count; i++) {
        code_printf(out, "0x%x", (unsigned)bytes[i]);
        if (i + 1 < count) {
            const char *sep = ", ";
            if (wave && (i+1)%20 == 0) sep = ",\n    ";
            if (!wave && i%20 == 0) sep = ",\n";
            code_printf(out, "%s", sep);
        }
    }
    code_printf(out, " };\n");
}

bool Iron_image__export_as_code(struct Iron_Image img, Iron_String path) {
    RL_USE(Image, image, src, &img, "Image.export_as_code");
    const char *file = iron_string_cstr(&path);
    int bytes = GetPixelDataSize(src.width, src.height, src.format);
    attempt();
    if (bytes <= 0 || !src.data) {
        fail(FAILED_EMPTY, NULL);
        return false;
    }
    char name[256];
    Iron_SBRT out = {0};
    code_header(&out, file, name, "ImageAsCode exporter v1.0 - Image pixel data exported as an array of bytes",
                "2018-2026", false, false);
    code_printf(&out, "// Image data information\n#define %s_WIDTH    %i\n#define %s_HEIGHT   %i\n",
                name, src.width, name, src.height);
    code_printf(&out, "#define %s_FORMAT   %i          // raylib internal pixel format\n\n", name, src.format);
    code_printf(&out, "static unsigned char %s_DATA[%i] = { ", name, bytes);
    code_bytes(&out, src.data, (size_t)bytes, false);
    return code_save(&out, file);
}

/* TEX-06 data extraction — `-> [Color]` reverse-direction Iron_List.
 *
 * Task 1 probe GREEN path: emit_structs.c:309-312 auto-emits the
 * Iron_List_Iron_Color typedef + IRON_LIST_DECL + IRON_LIST_IMPL into
 * the consumer TU via the foreign-method-stub return scan. These shims
 * malloc their own items buffer (direct calloc, same pattern as
 * iron_net.c:build_address_list_from_addrinfo) so standalone
 * `clang -c iron_raylib.c` compiles without depending on the
 * compiler-emitted _create_with_capacity helper. raylib's
 * LoadImageColors / LoadImagePalette allocate the returned Color*; we
 * memcpy-own the data then call UnloadImageColors / UnloadImagePalette
 * so Iron holds the single authoritative copy. */
Iron_List_Iron_Color Iron_image__load_colors(struct Iron_Image img) {
    RL_USE(Image, image, src, &img, "Image.load_colors");
    attempt();
    bool pixels = iron_rl_image_pixels(&img, "Image.load_colors");
    Color *colors = pixels ? LoadImageColors(src) : NULL;
    int64_t count = pixels ? (int64_t)src.width * src.height : 0;
    Iron_List_Iron_Color out = {0};
    out.items    = NULL;
    out.count    = 0;
    out.capacity = 0;
    if (count > 0) {
        out.items    = (struct Iron_Color *)calloc((size_t)count, sizeof(struct Iron_Color));
        out.capacity = count;
        if (colors && out.items) {
            memcpy(out.items, colors, (size_t)count * sizeof(struct Iron_Color));
            out.count = count;
        }
    }
    UnloadImageColors(colors);
    if (out.count > 0) succeed();
    else if (!src.data) fail(FAILED_EMPTY, NULL);
    else fail(FAILED_REJECTED, failure.heard ? heard() : "the image has no size raylib can count");
    return out;
}

Iron_List_Iron_Color Iron_image__load_palette(struct Iron_Image img, int32_t max_palette_size) {
    RL_USE(Image, image, src, &img, "Image.load_palette");
    int color_count = 0;
    /* The palette is a table of max_palette_size colours, allocated
     * unchecked and written from entry 0: no table for a size below 1, and
     * no more entries than the image has pixels (#1944). */
    Color *colors = NULL;
    attempt();
    if (max_palette_size >= 1 && iron_rl_image_pixels(&img, "Image.load_palette")) {
        int64_t pixels = (int64_t)src.width * (int64_t)src.height;
        int size = (int64_t)max_palette_size > pixels ? (int)pixels : (int)max_palette_size;
        colors = LoadImagePalette(src, size, &color_count);
    }
    Iron_List_Iron_Color out = {0};
    out.items    = NULL;
    out.count    = 0;
    out.capacity = 0;
    if (color_count > 0) {
        out.items    = (struct Iron_Color *)calloc((size_t)color_count, sizeof(struct Iron_Color));
        out.capacity = color_count;
        if (colors && out.items) {
            memcpy(out.items, colors, (size_t)color_count * sizeof(struct Iron_Color));
            out.count = color_count;
        }
    }
    UnloadImagePalette(colors);
    if (out.count > 0) succeed();
    else if (!src.data) fail(FAILED_EMPTY, NULL);
    else if (max_palette_size < 1) fail(FAILED_REJECTED, "a palette has at least one colour");
    /* Pixels without any opacity are in no palette of raylib. */
    else if (colors) succeed();
    else fail(FAILED_REJECTED, failure.heard ? heard() : "the image has no size raylib can count");
    return out;
}

/* A threshold is a share of the full alpha, 0 to 1: raylib casts it to a
 * byte, which is undefined for a value outside. */
static float iron_rl_share(float value) { return value > 0.0f ? (value < 1.0f ? value : 1.0f) : 0.0f; }

struct Iron_Rectangle Iron_image_get_alpha_border(struct Iron_Image img, float threshold) {
    RL_USE(Image, image, src, &img, "Image.get_alpha_border");
    Rectangle r = { 0 };
    if (iron_rl_image_pixels(&img, "Image.get_alpha_border")) r = GetImageAlphaBorder(src, iron_rl_share(threshold));
    struct Iron_Rectangle out;
    memcpy(&out, &r, sizeof(struct Iron_Rectangle));
    return out;
}

struct Iron_Color Iron_image_get_color(struct Iron_Image img, int32_t x, int32_t y) {
    RL_USE(Image, image, src, &img, "Image.get_color");
    in_range("Image.get_color", "x", x, 0, (int64_t)src.width - 1);
    in_range("Image.get_color", "y", y, 0, (int64_t)src.height - 1);
    Color c = GetImageColor(src, (int)x, (int)y);
    struct Iron_Color out;
    memcpy(&out, &c, sizeof(struct Iron_Color));
    return out;
}

/*
 * TEX-05 Image transforms (Plan 66-03 Task 1 — 27 shims).
 *
 * Pattern 2 (mutating transform, return by value): memcpy Iron_Image in,
 * call ImageFoo(&src, ...) so raylib mutates in place, memcpy mutated src
 * out as fresh Iron_Image return. Pattern 1 (copy/from_rectangle/from_channel):
 * raylib returns Image by value from ImageCopy / ImageFromImage /
 * ImageFromChannel — memcpy input, capture return, memcpy out.
 *
 * ImageKernelConvolution DEFERRED: takes `const float *kernel`, requires
 * [Float32] FFI runtime support (Iron_List_float / Iron_List_double are
 * not in iron_runtime.h:824-830 pre-declared primitive list types).
 * Rebind in the phase that lands the Float list primitive alongside
 * [UInt8] (same Pitfall 7 variant as the 4 memory-buffer Image functions
 * deferred in Plan 66-02).
 */

/* Group A — 3 by-value-return functions (Pattern 1). */

struct Iron_Image Iron_image_copy(struct Iron_Image img) {
    RL_USE(Image, image, src, &img, "Image.copy");
    Image dup = ImageCopy(src);
    return hold_image(dup);
}

struct Iron_Image Iron_image_from_rectangle(struct Iron_Image img, struct Iron_Rectangle rec) {
    Rectangle r;
    RL_USE(Image, image, src, &img, "Image.from_rectangle");
    memcpy(&r,   &rec, sizeof(Rectangle));
    Image dup = { 0 };
    if (iron_rl_image_pixels(&img, "Image.from_rectangle")) {
        dup = ImageFromImage(src, r);
        if (!dup.data) no_pixel_on("Image.from_rectangle", r, src);
    }
    return hold_image(dup);
}

struct Iron_Image Iron_image_from_channel(struct Iron_Image img, int32_t selected_channel) {
    RL_USE(Image, image, src, &img, "Image.from_channel");
    Image dup = { 0 };
    if (iron_rl_image_pixels(&img, "Image.from_channel")) dup = ImageFromChannel(src, (int)selected_channel);
    return hold_image(dup);
}

/* Group B — 24 mutating transforms (Pattern 2). */

/* raylib converts between the uncompressed formats and makes the mipmaps
 * again when the image had them. The pixels go through 16 bytes each. */
static struct Iron_Image image_to_format(struct Iron_Image img, int32_t new_format, const char *call) {
    bool known = new_format >= PIXELFORMAT_UNCOMPRESSED_GRAYSCALE && new_format <= PIXELFORMAT_UNCOMPRESSED_R16G16B16A16;
    int64_t pixel = known ? GetPixelDataSize(1, 1, new_format) : 0;
    if (known && new_format != img.format && iron_rl_image_pixels(&img, call) &&
        (img.mipmaps > 1 ? iron_rl_mipmap_bytes(img.width, img.height, pixel)
                         : (int64_t)img.width * (int64_t)img.height * pixel) <= INT32_MAX) {
        RL_TAKE(Image, image, src, &img, call);
        ImageFormat(&src, (int)new_format);
        return hold_image(src);
    }
    check_held(img._held, "Image", call);
    return img;
}

struct Iron_Image Iron_image_format(struct Iron_Image img, int32_t new_format) {
    return image_to_format(img, new_format, "Image.format");
}

struct Iron_Image Iron_image_to_pot(struct Iron_Image img, struct Iron_Color fill) {
    Color col;
    RL_EDIT(src, img, "Image.to_pot");
    memcpy(&col, &fill, sizeof(Color));
    ImageToPOT(&src, col);
    return hold_image(src);
}

struct Iron_Image Iron_image_crop(struct Iron_Image img, struct Iron_Rectangle crop) {
    Rectangle r;
    RL_EDIT(src, img, "Image.crop");
    memcpy(&r,   &crop, sizeof(Rectangle));
    Image part = ImageFromImage(src, r);
    if (!part.data) no_pixel_on("Image.crop", r, src);
    UnloadImage(src);
    return hold_image(part);
}

struct Iron_Image Iron_image_alpha_crop(struct Iron_Image img, float threshold) {
    RL_EDIT(src, img, "Image.alpha_crop");
    ImageAlphaCrop(&src, iron_rl_share(threshold));
    return hold_image(src);
}

struct Iron_Image Iron_image_alpha_clear(struct Iron_Image img, struct Iron_Color color, float threshold) {
    Color col;
    RL_PAINT(src, img, "Image.alpha_clear");
    memcpy(&col, &color, sizeof(Color));
    ImageAlphaClear(&src, col, iron_rl_share(threshold));
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_alpha_mask(struct Iron_Image img, const struct Iron_Image *mask) {
    /* An image may be its own mask: raylib copies the mask first. */
    bool own = mask->_held == img._held && mask->_data == img._data;
    if (!own) check_held(mask->_held, "Image", "Image.alpha_mask");
    if (!iron_rl_image_pixels(mask, "Image.alpha_mask")) {
        check_held(img._held, "Image", "Image.alpha_mask");
        return img;
    }
    RL_EDIT(src, img, "Image.alpha_mask");
    if (own) {
        ImageAlphaMask(&src, src);
        return hold_image(src);
    }
    RL_USE(Image, image, mk, mask, "Image.alpha_mask");
    mk.mipmaps = 1;
    ImageAlphaMask(&src, mk);
    return hold_image(src);
}

struct Iron_Image Iron_image_alpha_premultiply(struct Iron_Image img) {
    RL_EDIT(src, img, "Image.alpha_premultiply");
    ImageAlphaPremultiply(&src);
    return hold_image(src);
}

struct Iron_Image Iron_image_blur_gaussian(struct Iron_Image img, int32_t blur_size) {
    /* raylib sums blur_size pixels from the start of each row and each
     * column and reads blur_size before and after each pixel: a negative
     * size reads outside the image, and so does one larger than a row or
     * a column, which is held to the shorter of the two (#1944). */
    if (img._data && img.width >= 1 && img.height >= 1 && blur_size >= 0) {
        RL_EDIT(src, img, "Image.blur_gaussian");
        int most = src.width < src.height ? src.width : src.height;
        ImageBlurGaussian(&src, blur_size > most ? most : (int)blur_size);
        return hold_image(src);
    }
    check_held(img._held, "Image", "Image.blur_gaussian");
    return img;
}

struct Iron_Image Iron_image_resize(struct Iron_Image img, int32_t new_width, int32_t new_height) {
    /* The new size as for a generated image: its byte count is computed
     * in int (#1944). */
    if (iron_rl_image_size(new_width, new_height) &&
        (int64_t)new_width * (int64_t)new_height <= INT32_MAX / 16) {
        RL_EDIT(src, img, "Image.resize");
        ImageResize(&src, (int)new_width, (int)new_height);
        return hold_image(src);
    }
    check_held(img._held, "Image", "Image.resize");
    return img;
}

struct Iron_Image Iron_image_resize_nn(struct Iron_Image img, int32_t new_width, int32_t new_height) {
    if (iron_rl_image_size(new_width, new_height)) {
        RL_EDIT(src, img, "Image.resize_nn");
        ImageResizeNN(&src, (int)new_width, (int)new_height);
        return hold_image(src);
    }
    check_held(img._held, "Image", "Image.resize_nn");
    return img;
}

struct Iron_Image Iron_image_resize_canvas(struct Iron_Image img, int32_t new_width, int32_t new_height,
                                            int32_t offset_x, int32_t offset_y, struct Iron_Color fill) {
    Color col;
    memcpy(&col, &fill, sizeof(Color));
    /* The canvas has a size an image can have, and the image, placed at
     * the offset, has at least one pixel on it: raylib computes the part
     * to copy as a width and a height that go negative when it has none,
     * and copies that many bytes (#1944). */
    if (img._data && img.width >= 1 && img.height >= 1 &&
        iron_rl_image_size(new_width, new_height) &&
        (int64_t)new_width * (int64_t)new_height <= INT32_MAX / 16 &&
        (int64_t)offset_x > -(int64_t)img.width && offset_x < new_width &&
        (int64_t)offset_y > -(int64_t)img.height && offset_y < new_height) {
        RL_EDIT(src, img, "Image.resize_canvas");
        ImageResizeCanvas(&src, (int)new_width, (int)new_height, (int)offset_x, (int)offset_y, col);
        return hold_image(src);
    }
    check_held(img._held, "Image", "Image.resize_canvas");
    return img;
}

struct Iron_Image Iron_image_mipmaps(struct Iron_Image img) {
    if (iron_rl_image_pixels(&img, "Image.mipmaps") &&
        iron_rl_mipmap_bytes(img.width, img.height, GetPixelDataSize(1, 1, img.format)) <= INT32_MAX) {
        RL_TAKE(Image, image, src, &img, "Image.mipmaps");
        ImageMipmaps(&src);
        return hold_image(src);
    }
    check_held(img._held, "Image", "Image.mipmaps");
    return img;
}

struct Iron_Image Iron_image_dither(struct Iron_Image img, int32_t r_bpp, int32_t g_bpp,
                                     int32_t b_bpp, int32_t a_bpp) {
    /* Bits for each channel of a 16-bit pixel. raylib refuses a total
     * above 16, and marks the image with no format for a split it does
     * not know after converting it; a negative count shifts by it. Only
     * the three splits raylib has a format for are passed on (#1944). */
    if (r_bpp >= 0 && g_bpp >= 0 && b_bpp >= 0 && a_bpp >= 0 &&
        ((r_bpp == 5 && g_bpp == 6 && b_bpp == 5 && a_bpp == 0) ||
         (r_bpp == 5 && g_bpp == 5 && b_bpp == 5 && a_bpp == 1) ||
         (r_bpp == 4 && g_bpp == 4 && b_bpp == 4 && a_bpp == 4))) {
        RL_EDIT(src, img, "Image.dither");
        ImageDither(&src, (int)r_bpp, (int)g_bpp, (int)b_bpp, (int)a_bpp);
        return hold_image(src);
    }
    check_held(img._held, "Image", "Image.dither");
    return img;
}

struct Iron_Image Iron_image_flip_vertical(struct Iron_Image img) {
    RL_EDIT(src, img, "Image.flip_vertical");
    ImageFlipVertical(&src);
    return hold_image(src);
}

struct Iron_Image Iron_image_flip_horizontal(struct Iron_Image img) {
    RL_EDIT(src, img, "Image.flip_horizontal");
    ImageFlipHorizontal(&src);
    return hold_image(src);
}

struct Iron_Image Iron_image_rotate(struct Iron_Image img, int32_t degrees) {
    RL_EDIT(src, img, "Image.rotate");
    ImageRotate(&src, (int)degrees);
    return hold_image(src);
}

struct Iron_Image Iron_image_rotate_cw(struct Iron_Image img) {
    RL_EDIT(src, img, "Image.rotate_cw");
    ImageRotateCW(&src);
    return hold_image(src);
}

struct Iron_Image Iron_image_rotate_ccw(struct Iron_Image img) {
    RL_EDIT(src, img, "Image.rotate_ccw");
    ImageRotateCCW(&src);
    return hold_image(src);
}

struct Iron_Image Iron_image_color_tint(struct Iron_Image img, struct Iron_Color color) {
    Color col;
    RL_EDIT(src, img, "Image.color_tint");
    memcpy(&col, &color, sizeof(Color));
    ImageColorTint(&src, col);
    return hold_image(src);
}

struct Iron_Image Iron_image_color_invert(struct Iron_Image img) {
    RL_EDIT(src, img, "Image.color_invert");
    ImageColorInvert(&src);
    return hold_image(src);
}

struct Iron_Image Iron_image_color_grayscale(struct Iron_Image img) {
    return image_to_format(img, PIXELFORMAT_UNCOMPRESSED_GRAYSCALE, "Image.color_grayscale");
}

struct Iron_Image Iron_image_color_contrast(struct Iron_Image img, float contrast) {
    RL_EDIT(src, img, "Image.color_contrast");
    ImageColorContrast(&src, contrast);
    return hold_image(src);
}

struct Iron_Image Iron_image_color_brightness(struct Iron_Image img, int32_t brightness) {
    RL_EDIT(src, img, "Image.color_brightness");
    ImageColorBrightness(&src, (int)brightness);
    return hold_image(src);
}

struct Iron_Image Iron_image_color_replace(struct Iron_Image img, struct Iron_Color color,
                                            struct Iron_Color replace) {
    Color a, b;
    RL_EDIT(src, img, "Image.color_replace");
    memcpy(&a,   &color,   sizeof(Color));
    memcpy(&b,   &replace, sizeof(Color));
    ImageColorReplace(&src, a, b);
    return hold_image(src);
}

/*
 * TEX-07 Image CPU draw (Plan 66-03 Task 2 — 21 shims).
 *
 * Every shim uses Pattern 2: memcpy Iron_Image in, call
 * ImageDrawFoo(&dst, ...) so raylib mutates dst in place, memcpy
 * mutated dst back out. Vector2/Rectangle/Color parameters memcpy'd
 * alongside the Image. Array draws (triangle_fan/triangle_strip)
 * reuse the Iron_List_Iron_Vector2 by-value ABI from Phase 63-03.
 *
 * ImageDrawTextEx: Phase 66 deferral closed in Phase 67 Plan 01 Task 2
 * (see the Iron_image_text_ex / Iron_image_draw_text_ex shims below,
 * placed after the Pattern 2 mutating-transforms run).
 *
 * ImageDrawText uses the raylib default font — Pitfall 4 requires
 * Window.init() to have loaded the default font before the call.
 */

struct Iron_Image Iron_image_clear_background(struct Iron_Image img, struct Iron_Color color) {
    Color col;
    RL_PAINT(src, img, "Image.clear_background");
    memcpy(&col, &color, sizeof(Color));
    ImageClearBackground(&src, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_pixel(struct Iron_Image img, int32_t pos_x, int32_t pos_y,
                                         struct Iron_Color color) {
    Color col;
    RL_PAINT(src, img, "Image.draw_pixel");
    memcpy(&col, &color, sizeof(Color));
    ImageDrawPixel(&src, (int)pos_x, (int)pos_y, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_pixel_v(struct Iron_Image img, struct Iron_Vector2 position,
                                           struct Iron_Color color) {
    Vector2 p;
    Color col;
    RL_PAINT(src, img, "Image.draw_pixel_v");
    memcpy(&p,   &position, sizeof(Vector2));
    memcpy(&col, &color,    sizeof(Color));
    ImageDrawPixelV(&src, p, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_line(struct Iron_Image img, int32_t start_x, int32_t start_y,
                                        int32_t end_x, int32_t end_y, struct Iron_Color color) {
    Color col;
    RL_PAINT(src, img, "Image.draw_line");
    memcpy(&col, &color, sizeof(Color));
    ImageDrawLine(&src, (int)start_x, (int)start_y, (int)end_x, (int)end_y, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_line_v(struct Iron_Image img, struct Iron_Vector2 start,
                                          struct Iron_Vector2 finish, struct Iron_Color color) {
    Vector2 a, b;
    Color col;
    RL_PAINT(src, img, "Image.draw_line_v");
    memcpy(&a,   &start,  sizeof(Vector2));
    memcpy(&b,   &finish, sizeof(Vector2));
    memcpy(&col, &color,  sizeof(Color));
    ImageDrawLineV(&src, a, b, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_line_ex(struct Iron_Image img, struct Iron_Vector2 start,
                                           struct Iron_Vector2 finish, int32_t thick,
                                           struct Iron_Color color) {
    Vector2 a, b;
    Color col;
    RL_PAINT(src, img, "Image.draw_line_ex");
    memcpy(&a,   &start,  sizeof(Vector2));
    memcpy(&b,   &finish, sizeof(Vector2));
    memcpy(&col, &color,  sizeof(Color));
    ImageDrawLineEx(&src, a, b, (int)thick, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_circle(struct Iron_Image img, int32_t center_x, int32_t center_y,
                                          int32_t radius, struct Iron_Color color) {
    Color col;
    RL_PAINT(src, img, "Image.draw_circle");
    memcpy(&col, &color, sizeof(Color));
    ImageDrawCircle(&src, (int)center_x, (int)center_y, (int)radius, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_circle_v(struct Iron_Image img, struct Iron_Vector2 center,
                                            int32_t radius, struct Iron_Color color) {
    Vector2 p;
    Color col;
    RL_PAINT(src, img, "Image.draw_circle_v");
    memcpy(&p,   &center, sizeof(Vector2));
    memcpy(&col, &color,  sizeof(Color));
    ImageDrawCircleV(&src, p, (int)radius, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_circle_lines(struct Iron_Image img, int32_t center_x, int32_t center_y,
                                                int32_t radius, struct Iron_Color color) {
    Color col;
    RL_PAINT(src, img, "Image.draw_circle_lines");
    memcpy(&col, &color, sizeof(Color));
    ImageDrawCircleLines(&src, (int)center_x, (int)center_y, (int)radius, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_circle_lines_v(struct Iron_Image img, struct Iron_Vector2 center,
                                                  int32_t radius, struct Iron_Color color) {
    Vector2 p;
    Color col;
    RL_PAINT(src, img, "Image.draw_circle_lines_v");
    memcpy(&p,   &center, sizeof(Vector2));
    memcpy(&col, &color,  sizeof(Color));
    ImageDrawCircleLinesV(&src, p, (int)radius, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_rectangle(struct Iron_Image img, int32_t pos_x, int32_t pos_y,
                                             int32_t width, int32_t height, struct Iron_Color color) {
    Color col;
    RL_PAINT(src, img, "Image.draw_rectangle");
    memcpy(&col, &color, sizeof(Color));
    ImageDrawRectangle(&src, (int)pos_x, (int)pos_y, (int)width, (int)height, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_rectangle_v(struct Iron_Image img, struct Iron_Vector2 position,
                                               struct Iron_Vector2 size, struct Iron_Color color) {
    Vector2 p, s;
    Color col;
    RL_PAINT(src, img, "Image.draw_rectangle_v");
    memcpy(&p,   &position, sizeof(Vector2));
    memcpy(&s,   &size,     sizeof(Vector2));
    memcpy(&col, &color,    sizeof(Color));
    ImageDrawRectangleV(&src, p, s, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_rectangle_rec(struct Iron_Image img, struct Iron_Rectangle rec,
                                                 struct Iron_Color color) {
    Rectangle r;
    Color col;
    RL_PAINT(src, img, "Image.draw_rectangle_rec");
    memcpy(&r,   &rec,   sizeof(Rectangle));
    memcpy(&col, &color, sizeof(Color));
    ImageDrawRectangleRec(&src, r, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_rectangle_lines(struct Iron_Image img, struct Iron_Rectangle rec,
                                                   int32_t thick, struct Iron_Color color) {
    Rectangle r;
    Color col;
    RL_PAINT(src, img, "Image.draw_rectangle_lines");
    memcpy(&r,   &rec,   sizeof(Rectangle));
    memcpy(&col, &color, sizeof(Color));
    ImageDrawRectangleLines(&src, r, (int)thick, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_triangle(struct Iron_Image img, struct Iron_Vector2 v1,
                                            struct Iron_Vector2 v2, struct Iron_Vector2 v3,
                                            struct Iron_Color color) {
    Vector2 a, b, c;
    Color col;
    RL_PAINT(src, img, "Image.draw_triangle");
    memcpy(&a,   &v1,    sizeof(Vector2));
    memcpy(&b,   &v2,    sizeof(Vector2));
    memcpy(&c,   &v3,    sizeof(Vector2));
    memcpy(&col, &color, sizeof(Color));
    ImageDrawTriangle(&src, a, b, c, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_triangle_ex(struct Iron_Image img, struct Iron_Vector2 v1,
                                               struct Iron_Vector2 v2, struct Iron_Vector2 v3,
                                               struct Iron_Color c1, struct Iron_Color c2,
                                               struct Iron_Color c3) {
    Vector2 a, b, c;
    Color ca, cb, cc;
    RL_PAINT(src, img, "Image.draw_triangle_ex");
    memcpy(&a,   &v1,  sizeof(Vector2));
    memcpy(&b,   &v2,  sizeof(Vector2));
    memcpy(&c,   &v3,  sizeof(Vector2));
    memcpy(&ca,  &c1,  sizeof(Color));
    memcpy(&cb,  &c2,  sizeof(Color));
    memcpy(&cc,  &c3,  sizeof(Color));
    ImageDrawTriangleEx(&src, a, b, c, ca, cb, cc);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_triangle_lines(struct Iron_Image img, struct Iron_Vector2 v1,
                                                  struct Iron_Vector2 v2, struct Iron_Vector2 v3,
                                                  struct Iron_Color color) {
    Vector2 a, b, c;
    Color col;
    RL_PAINT(src, img, "Image.draw_triangle_lines");
    memcpy(&a,   &v1,    sizeof(Vector2));
    memcpy(&b,   &v2,    sizeof(Vector2));
    memcpy(&c,   &v3,    sizeof(Vector2));
    memcpy(&col, &color, sizeof(Color));
    ImageDrawTriangleLines(&src, a, b, c, col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_triangle_fan(struct Iron_Image img, Iron_List_Iron_Vector2 points,
                                                int32_t point_count, struct Iron_Color color) {
    Color col;
    RL_PAINT(src, img, "Image.draw_triangle_fan");
    memcpy(&col, &color, sizeof(Color));
    ImageDrawTriangleFan(&src, (Vector2 *)points.items, iron_rl_count_in_list(points.count, point_count), col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_triangle_strip(struct Iron_Image img, Iron_List_Iron_Vector2 points,
                                                  int32_t point_count, struct Iron_Color color) {
    Color col;
    RL_PAINT(src, img, "Image.draw_triangle_strip");
    memcpy(&col, &color, sizeof(Color));
    ImageDrawTriangleStrip(&src, (Vector2 *)points.items, iron_rl_count_in_list(points.count, point_count), col);
    return iron_image(src, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw(struct Iron_Image img, const struct Iron_Image *src_img,
                                   struct Iron_Rectangle src_rec, struct Iron_Rectangle dst_rec,
                                   struct Iron_Color tint) {
    Rectangle sr, dr;
    Color col;
    RL_USE(Image, image, sc, src_img, "Image.draw");
    RL_PAINT(dst, img, "Image.draw");
    if (!iron_rl_image_pixels(src_img, "Image.draw")) return img;
    memcpy(&sr,  &src_rec, sizeof(Rectangle));
    memcpy(&dr,  &dst_rec, sizeof(Rectangle));
    memcpy(&col, &tint,    sizeof(Color));
    ImageDraw(&dst, sc, sr, dr, col);
    return iron_image(dst, HELD_Image(&img));
}

struct Iron_Image Iron_image_draw_text(struct Iron_Image img, Iron_String text, int32_t pos_x,
                                        int32_t pos_y, int32_t font_size, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Image.draw_text");
    Color col;
    RL_PAINT(src, img, "Image.draw_text");
    memcpy(&col, &color, sizeof(Color));
    const char *ctext = iron_string_cstr(&text);
    /* Pitfall 4: default font requires Window.init() before this runs. */
    ImageDrawText(&src, ctext ? ctext : "", (int)pos_x, (int)pos_y, (int)font_size, col);
    return iron_image(src, HELD_Image(&img));
}

/*
 * TEX-05 + TEX-07 Phase 66 deferrals closed in Phase 67 Plan 01 Task 2.
 * Font type now exists — ImageTextEx (allocates fresh Image) and
 * ImageDrawTextEx (mutating-return-by-value per Pattern 2) land here,
 * placed alongside the other Image draw shims. Font lifetime must
 * outlive both calls (Pitfall 6 — raylib reads Font._recs / _glyphs
 * internally to look up glyphs).
 */

/* ImageTextEx reads the glyph images of the font it is given and does not
 * check that there are any: a font whose load failed has none. raylib's
 * own text drawing falls back to the default font for such a font
 * (DrawTextEx), and so do these two; with no window there is no default
 * font either, and the text is empty. */
static bool iron_rl_font_for_image_text(Font *f) {
    if (f->glyphs && f->recs && f->glyphCount > 0) return true;
    if (!IsWindowReady()) return false;
    *f = GetFontDefault();
    return f->glyphs && f->recs && f->glyphCount > 0;
}

struct Iron_Image Iron_image_text_ex(struct Iron_Image self, const struct Iron_Font *font, Iron_String text,
                                      float font_size, float spacing,
                                      struct Iron_Color tint) {
    (void)self;
    Color c;
    RL_USE(Font, font, f, font, "Image.text_ex");
    memcpy(&c, &tint, sizeof(Color));
    const char *ctext = iron_string_cstr(&text);
    Image rl = { 0 };
    if (iron_rl_font_for_image_text(&f)) {
        rl = ImageTextEx(f, ctext ? ctext : "", font_size, spacing, c);
    }
    return hold_image(rl);
}

struct Iron_Image Iron_image_draw_text_ex(struct Iron_Image img, const struct Iron_Font *font,
                                           Iron_String text, struct Iron_Vector2 position,
                                           float font_size, float spacing,
                                           struct Iron_Color tint) {
    Vector2 p;
    Color c;
    RL_PAINT(src, img, "Image.draw_text_ex");
    RL_USE(Font, font, f, font, "Image.draw_text_ex");
    memcpy(&p,   &position, sizeof(Vector2));
    memcpy(&c,   &tint,     sizeof(Color));
    const char *ctext = iron_string_cstr(&text);
    if (iron_rl_font_for_image_text(&f)) {
        ImageDrawTextEx(&src, f, ctext ? ctext : "", p, font_size, spacing, c);
    }
    return iron_image(src, HELD_Image(&img));
}

/* ════════════════════════════════════════════════════════════════════
 * TEX-08/09/10/11 Texture + RenderTexture (Plan 66-04 Task 1 — 12 shims).
 *
 * First RenderTexture-by-value RETURN (44 B, under -Wlarge-by-value-copy
 * 64 B threshold). Texture updates take the pixels as a list of bytes.
 * TextureCubemap / RenderTexture2D are plain typedef aliases of
 * Texture / RenderTexture in raylib.h (Pitfall 8) — the memcpy shares
 * the same Iron mirror structs.
 * ════════════════════════════════════════════════════════════════════ */

/* TEX-08: Texture load/unload/valid (4 shims). */

/* A texture that raylib made of an image, or did not. Without a name of
 * OpenGL the size and the format it has are those of the image. */
static struct Iron_Texture made_texture(Texture texture) {
    if (texture.id) {
        succeed();
        return hold_texture(texture);
    }
    fail(FAILED_GPU, failure.heard ? heard() : "the texture could not be made");
    return (struct Iron_Texture){0};
}

struct Iron_Texture Iron_texture__load(Iron_String path) {
    IRON_RL_NEED_WINDOW("Texture.load");
    const char *file = iron_string_cstr(&path);
    attempt();
    Image image = LoadImage(file);
    if (!image.data) {
        fail_load(file, extension_of(file));
        return (struct Iron_Texture){0};
    }
    Texture texture = LoadTextureFromImage(image);
    UnloadImage(image);
    return made_texture(texture);
}

struct Iron_Texture Iron_image__to_texture(struct Iron_Image img) {
    IRON_RL_NEED_WINDOW("Image.to_texture");
    RL_USE(Image, image, src, &img, "Image.to_texture");
    attempt();
    if (!src.data) {
        fail(FAILED_EMPTY, NULL);
        return (struct Iron_Texture){0};
    }
    return made_texture(LoadTextureFromImage(src));
}

void Iron_texture_unload(struct Iron_Texture tex) {
    RL_TAKE(Texture, texture, t, &tex, "Texture.unload");
    UnloadTexture(t);
}

bool Iron_texture_is_valid(struct Iron_Texture tex) {
    RL_TRY(Texture, texture, t, &tex);
    return (bool)(IsTextureValid(t) != 0);
}

/* TEX-09: Cubemap + RenderTexture load/unload/valid (4 shims).
 * First RenderTexture-by-value RETURN at 44 B. */

struct Iron_Texture Iron_texture__load_cubemap(const struct Iron_Image *img, int32_t layout) {
    IRON_RL_NEED_WINDOW("Texture.load_cubemap");
    RL_USE(Image, image, src, img, "Texture.load_cubemap");
    attempt();
    if (!src.data) {
        fail(FAILED_EMPTY, NULL);
        return (struct Iron_Texture){0};
    }
    Texture cubemap = LoadTextureCubemap(src, (int)layout);
    if (cubemap.id == 0 && (heard_text("cubemap layout") || heard_text("cubemap image layout"))) {
        fail(FAILED_REJECTED, "the image does not have the layout of a cubemap");
        return (struct Iron_Texture){0};
    }
    return made_texture(cubemap);
}

struct Iron_RenderTexture Iron_rendertexture__load(int32_t width, int32_t height) {
    IRON_RL_NEED_WINDOW("RenderTexture.load");
    attempt();
    if (width < 1 || height < 1) {
        fail(FAILED_REJECTED, "a render texture has at least one pixel");
        return (struct Iron_RenderTexture){0};
    }
    RenderTexture target = LoadRenderTexture((int)width, (int)height);
    if (target.id && target.texture.id && rlFramebufferComplete(target.id)) {
        succeed();
        return hold_rendertexture(target);
    }
    fail(FAILED_GPU, failure.heard ? heard() : "the framebuffer is not complete");
    if (target.id) UnloadRenderTexture(target);
    return (struct Iron_RenderTexture){0};
}

void Iron_rendertexture_unload(struct Iron_RenderTexture rt) {
    RL_TAKE(RenderTexture, rendertexture, t, &rt, "RenderTexture.unload");
    UnloadRenderTexture(t);
}

bool Iron_rendertexture_is_valid(struct Iron_RenderTexture rt) {
    RL_TRY(RenderTexture, rendertexture, t, &rt);
    return (bool)(IsRenderTextureValid(t) != 0);
}

/* TEX-10: Texture update from a list of bytes (#1942). raylib takes a
 * pointer and has OpenGL read width x height pixels of the texture's
 * format from it, so the list is compared with that size first and a
 * shorter one stops the program (the bounds case of
 * docs/failure-convention.md). Rows are not padded: rlLoadTexture sets
 * GL_UNPACK_ALIGNMENT to 1, and Window.init loads raylib's default
 * texture through it before any program texture exists. */

/* Bytes of one pixel of an uncompressed format; 0 for a compressed format
 * or a number that is no format, which raylib does not update. */
static int64_t iron_rl_pixel_bytes(int format) {
    switch (format) {
        case PIXELFORMAT_UNCOMPRESSED_GRAYSCALE:    return 1;
        case PIXELFORMAT_UNCOMPRESSED_GRAY_ALPHA:
        case PIXELFORMAT_UNCOMPRESSED_R5G6B5:
        case PIXELFORMAT_UNCOMPRESSED_R5G5B5A1:
        case PIXELFORMAT_UNCOMPRESSED_R4G4B4A4:
        case PIXELFORMAT_UNCOMPRESSED_R16:          return 2;
        case PIXELFORMAT_UNCOMPRESSED_R8G8B8:       return 3;
        case PIXELFORMAT_UNCOMPRESSED_R8G8B8A8:
        case PIXELFORMAT_UNCOMPRESSED_R32:          return 4;
        case PIXELFORMAT_UNCOMPRESSED_R16G16B16:    return 6;
        case PIXELFORMAT_UNCOMPRESSED_R16G16B16A16: return 8;
        case PIXELFORMAT_UNCOMPRESSED_R32G32B32:    return 12;
        case PIXELFORMAT_UNCOMPRESSED_R32G32B32A32: return 16;
        default:                                    return 0;
    }
}

/* The pixels raylib may read for `width` x `height` pixels of `tex`, or
 * NULL when there is nothing to upload (no pixels, or a format raylib
 * does not update, with its warning). Stops the program when the list is
 * shorter than the upload. Both counts are at most INT32_MAX, so their
 * product fits in int64_t; times the bytes of a pixel it may not, and a
 * size no list can have is reported as INT64_MAX. */
static const void *iron_rl_texture_pixels(const char *call, struct Iron_Texture tex,
                                          int64_t width, int64_t height, Iron_List_uint8_t pixels) {
    int64_t pixel = iron_rl_pixel_bytes(tex.format);
    if (pixel == 0) {
        TraceLog(LOG_WARNING, "TEXTURE: [ID %u] Failed to update for current texture format (%i)",
                 tex.id, tex.format);
        return NULL;
    }
    if (width <= 0 || height <= 0) return NULL;
    int64_t count = width * height;
    int64_t need = count > INT64_MAX / pixel ? INT64_MAX : count * pixel;
    int64_t have = (pixels.items && pixels.count > 0) ? pixels.count : 0;
    if (have < need) iron_panic_short_pixels(call, true, need, have);
    return pixels.items;
}

void Iron_texture_update(struct Iron_Texture tex, Iron_List_uint8_t pixels) {
    IRON_RL_NEED_WINDOW("Texture.update");
    const void *px = iron_rl_texture_pixels("Texture.update", tex, tex.width, tex.height, pixels);
    if (!px) return;
    RL_USE(Texture, texture, t, &tex, "Texture.update");
    UpdateTexture(t, px);
}

/* A coordinate of the rectangle as raylib uses it: the whole part, as an
 * int. False for a value that is not a number or does not fit (the cast
 * raylib makes is undefined for those). */
static bool iron_rl_whole(float value, int64_t *out) {
    if (!(value > -2147483648.0f && value < 2147483648.0f)) return false;
    *out = (int64_t)value;
    return true;
}

/* The rectangle lies inside the texture, as raylib requires and OpenGL
 * otherwise refuses without a word; the list holds the rectangle's
 * pixels. */
void Iron_texture_update_rec(struct Iron_Texture tex, struct Iron_Rectangle rec, Iron_List_uint8_t pixels) {
    IRON_RL_NEED_WINDOW("Texture.update_rec");
    int64_t x = 0, y = 0, width = 0, height = 0;
    if (!iron_rl_whole(rec.x, &x) || !iron_rl_whole(rec.y, &y)
        || !iron_rl_whole(rec.width, &width) || !iron_rl_whole(rec.height, &height))
        iron_panic_rectangle_outside("Texture.update_rec", false, 0, 0, 0, 0, tex.width, tex.height);
    if (x < 0 || y < 0 || width < 0 || height < 0
        || x + width > tex.width || y + height > tex.height)
        iron_panic_rectangle_outside("Texture.update_rec", true, x, y, width, height, tex.width, tex.height);
    const void *px = iron_rl_texture_pixels("Texture.update_rec", tex, width, height, pixels);
    if (!px) return;
    RL_USE(Texture, texture, t, &tex, "Texture.update_rec");
    /* The whole values, so that raylib's own casts give the same numbers. */
    Rectangle r = { (float)x, (float)y, (float)width, (float)height };
    UpdateTextureRec(t, r, px);
}

/* TEX-11: Config — filter / wrap / mipmaps (3 shims).
 * set_filter / set_wrap take Texture by value; raylib mutates GPU state
 * on the texture's `id` (handle) so Iron-side struct is not returned.
 * gen_mipmaps uses the mutating-pointer pattern: memcpy in, raylib
 * mutates &t in place, memcpy mutated struct out. */

void Iron_texture_set_filter(struct Iron_Texture tex, int32_t filter) {
    IRON_RL_NEED_WINDOW("Texture.set_filter");
    RL_USE(Texture, texture, t, &tex, "Texture.set_filter");
    SetTextureFilter(t, (int)filter);
}

void Iron_texture_set_wrap(struct Iron_Texture tex, int32_t wrap) {
    IRON_RL_NEED_WINDOW("Texture.set_wrap");
    RL_USE(Texture, texture, t, &tex, "Texture.set_wrap");
    SetTextureWrap(t, (int)wrap);
}

struct Iron_Texture Iron_texture_gen_mipmaps(struct Iron_Texture tex) {
    IRON_RL_NEED_WINDOW("Texture.gen_mipmaps");
    RL_USE(Texture, texture, t, &tex, "Texture.gen_mipmaps");
    GenTextureMipmaps(&t);
    return iron_texture(t, HELD_Texture(&tex));
}

/* ════════════════════════════════════════════════════════════════════
 * TEX-12 Texture draw variants (Plan 66-04 Task 2 — 6 shims).
 *
 * Texture / Vector2 / Rectangle / Color memcpy pattern from Phase 63
 * scaled to 6 draw entry points. draw_n_patch is the first
 * NPatchInfo-by-value INPUT across the FFI (36 B, under -Wlarge-by-
 * value-copy 64 B threshold).
 * ════════════════════════════════════════════════════════════════════ */

void Iron_texture_draw(struct Iron_Texture tex, int32_t pos_x, int32_t pos_y,
                        struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Texture.draw");
    Color c;
    RL_USE(Texture, texture, t, &tex, "Texture.draw");
    memcpy(&c, &tint, sizeof(Color));
    DrawTexture(t, (int)pos_x, (int)pos_y, c);
}

void Iron_texture_draw_v(struct Iron_Texture tex, struct Iron_Vector2 position,
                          struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Texture.draw_v");
    Vector2 p;
    Color c;
    RL_USE(Texture, texture, t, &tex, "Texture.draw_v");
    memcpy(&p, &position, sizeof(Vector2));
    memcpy(&c, &tint,     sizeof(Color));
    DrawTextureV(t, p, c);
}

void Iron_texture_draw_ex(struct Iron_Texture tex, struct Iron_Vector2 position,
                           float rotation, float scale, struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Texture.draw_ex");
    Vector2 p;
    Color c;
    RL_USE(Texture, texture, t, &tex, "Texture.draw_ex");
    memcpy(&p, &position, sizeof(Vector2));
    memcpy(&c, &tint,     sizeof(Color));
    DrawTextureEx(t, p, rotation, scale, c);
}

void Iron_texture_draw_rec(struct Iron_Texture tex, struct Iron_Rectangle source,
                            struct Iron_Vector2 position, struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Texture.draw_rec");
    Rectangle s;
    Vector2 p;
    Color c;
    RL_USE(Texture, texture, t, &tex, "Texture.draw_rec");
    memcpy(&s, &source,   sizeof(Rectangle));
    memcpy(&p, &position, sizeof(Vector2));
    memcpy(&c, &tint,     sizeof(Color));
    DrawTextureRec(t, s, p, c);
}

void Iron_texture_draw_pro(struct Iron_Texture tex, struct Iron_Rectangle source,
                            struct Iron_Rectangle dest, struct Iron_Vector2 origin,
                            float rotation, struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Texture.draw_pro");
    Rectangle s, d;
    Vector2 o;
    Color c;
    RL_USE(Texture, texture, t, &tex, "Texture.draw_pro");
    memcpy(&s, &source, sizeof(Rectangle));
    memcpy(&d, &dest,   sizeof(Rectangle));
    memcpy(&o, &origin, sizeof(Vector2));
    memcpy(&c, &tint,   sizeof(Color));
    DrawTexturePro(t, s, d, o, rotation, c);
}

void Iron_texture_draw_n_patch(struct Iron_Texture tex, struct Iron_NPatchInfo n_patch_info,
                                struct Iron_Rectangle dest, struct Iron_Vector2 origin,
                                float rotation, struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Texture.draw_n_patch");
    NPatchInfo n;
    Rectangle d;
    Vector2 o;
    Color c;
    RL_USE(Texture, texture, t, &tex, "Texture.draw_n_patch");
    /* First NPatchInfo-by-value INPUT (36 B) */
    memcpy(&n, &n_patch_info, sizeof(NPatchInfo));
    memcpy(&d, &dest,         sizeof(Rectangle));
    memcpy(&o, &origin,       sizeof(Vector2));
    memcpy(&c, &tint,         sizeof(Color));
    DrawTextureNPatch(t, n, d, o, rotation, c);
}

/* ══════════════════════════════════════════════════════════════════════
 * ── Text & Fonts (Phase 67) ──────────────────────────────────────────
 *
 * Font loading + lifecycle (TEXT-01..04, TEXT-06). See 67-RESEARCH.md.
 *
 * Pattern 1 (RETURN by value): LoadFont / LoadFontEx / LoadFontFromImage /
 *   GetFontDefault all return raylib Font (48 B). Shim memcpys into
 *   Iron_Font. Byte-identity enforced by Phase 60-03 _Static_assert grid.
 * Pattern 2 (INPUT by value): IsFontValid / UnloadFont / ExportFontAsCode
 *   take raylib Font by value. Shim memcpys Iron_Font into raylib Font
 *   local.
 * Pattern 3 (Iron_List_int32_t INPUT): Font.load_ex takes [Int32]
 *   codepoints. Iron_List_int32_t is pre-declared in iron_runtime.h:826 —
 *   pass (int *)items to raylib.
 *
 * Pitfall 1: GetFontDefault requires Window.init() to have loaded the
 *   default atlas via rtext.c:LoadFontDefault. Documented in raylib.iron.
 * Pitfall 5: LoadFont returns Font with baseSize=0 on failure — users
 *   must call font.is_valid() before drawing.
 *
 * Font.from_memory DEFERRED: [UInt8] FFI blocker — Iron_List_uint8_t not
 *   pre-declared. Matches 5 existing Phase 66 [UInt8] deferrals.
 * Font.load_data DEFERRED: same [UInt8] FFI blocker (raw fileData input).
 *   Unblocks when Iron_List_uint8_t lands in iron_runtime.h.
 * ══════════════════════════════════════════════════════════════════════ */

struct Iron_Font Iron_font_default(struct Iron_Font self) {
    (void)self;
    Font rl = GetFontDefault();
    return hold_font(rl);
}

/* raylib answers a font it cannot read with its default font (#1924). With no
 * window a font has its glyphs and no texture (docs/raylib.md, "Without a
 * window"). */
static struct Iron_Font loaded_font(Font font, const char *path, const char *extension) {
    if (!font.glyphs || font.glyphs == GetFontDefault().glyphs) {
        fail_load(path, extension);
        return (struct Iron_Font){0};
    }
    if (font.texture.id == 0 && IsWindowReady()) {
        fail(FAILED_GPU, failure.heard ? heard() : "the texture could not be made");
        UnloadFont(font);
        return (struct Iron_Font){0};
    }
    succeed();
    return hold_font(font);
}

struct Iron_Font Iron_font__load(Iron_String file_name) {
    const char *file = iron_string_cstr(&file_name);
    attempt();
    return loaded_font(LoadFont(file), file, extension_of(file));
}

/* A list of codepoints for a font loader. raylib reads 95 codepoints
 * from the pointer when the count is not positive, unless the pointer is
 * null, in which case it generates the 95 itself: an empty list that
 * still has its buffer (one that was filled and cleared) must reach it
 * as null (#1944). A list of more than INT_MAX codepoints is not a list
 * of codepoints of any font and loads the default set as well. */
static const int *iron_rl_codepoints(Iron_List_int32_t codepoints, int *count) {
    if (!codepoints.items || codepoints.count <= 0 || codepoints.count > INT32_MAX) {
        *count = 0;
        return NULL;
    }
    *count = (int)codepoints.count;
    return (const int *)codepoints.items;
}

/* Whether a font has the glyph and rectangle tables raylib indexes. A
 * font whose load failed has none, and GetGlyphInfo, GetGlyphAtlasRec,
 * DrawTextCodepoint and DrawTextCodepoints read entry 0 of them without
 * looking (#1944). */
static bool iron_rl_font_has_glyphs(const Font *f) {
    return f->glyphs && f->recs && f->glyphCount > 0 && f->baseSize > 0;
}

/* The fonts raylib makes glyphs of; config.h leaves .bdf out. */
static bool is_font_type(const char *extension) {
    return same_type(extension, ".ttf") || same_type(extension, ".otf");
}

struct Iron_Font Iron_font__load_ex(Iron_String file_name, int32_t font_size,
                                     Iron_List_int32_t codepoints) {
    const char *cpath = iron_string_cstr(&file_name);
    /* codepoints.items is int32_t * (pre-declared in iron_runtime.h:826);
     * raylib's LoadFontEx expects int *. Same type on all 64-bit targets
     * Iron supports. */
    int codepoint_count = 0;
    const int *cps = iron_rl_codepoints(codepoints, &codepoint_count);
    attempt();
    Font font = LoadFontEx(cpath, (int)font_size, cps, codepoint_count);
    /* raylib says nothing of a type that is none of its fonts'. */
    if (!failure.file && !is_font_type(extension_of(cpath))) {
        if (font.glyphs != GetFontDefault().glyphs) UnloadFont(font);
        fail_unsupported(cpath, extension_of(cpath));
        return (struct Iron_Font){0};
    }
    return loaded_font(font, cpath, extension_of(cpath));
}

struct Iron_Font Iron_font__from_image(const struct Iron_Image *image, struct Iron_Color key,
                                        int32_t first_char) {
    Color col;
    RL_USE(Image, image, img, image, "Font.from_image");
    memcpy(&col, &key,   sizeof(Color));
    attempt();
    if (!img.data) {
        fail(FAILED_EMPTY, NULL);
        return (struct Iron_Font){0};
    }
    Font font = {0};
    if (iron_rl_image_pixels(image, "Font.from_image")) font = LoadFontFromImage(img, col, (int)first_char);
    if (!failure.heard && (!font.glyphs || font.glyphs == GetFontDefault().glyphs)) {
        fail(FAILED_REJECTED, "the image has no glyphs between lines of the key colour");
        return (struct Iron_Font){0};
    }
    return loaded_font(font, "", "");
}

bool Iron_font_is_valid(struct Iron_Font font) {
    RL_TRY(Font, font, rl, &font);
    return (bool)(IsFontValid(rl) != 0);
}

void Iron_font_unload(struct Iron_Font font) {
    RL_TAKE(Font, font, rl, &font, "Font.unload");
    UnloadFont(rl);
}

bool Iron_font__export_as_code(struct Iron_Font font, Iron_String file_name) {
    RL_USE(Font, font, rl, &font, "Font.export_as_code");
    const char *file = iron_string_cstr(&file_name);
    attempt();
    if (!iron_rl_font_has_glyphs(&rl)) {
        fail(FAILED_EMPTY, NULL);
        return false;
    }
    return end_write(ExportFontAsCode(rl, file), file);
}

/*
 * TEXT-05 Font data operations (2 shims — gen_image_atlas + unload_data).
 *
 * Iron_font_gen_image_atlas takes [GlyphInfo] by value (Iron_List_Iron_GlyphInfo
 * is 24 B items/count/capacity wrapper — same ARRAY_PARAM_LIST mode as
 * Phase 63-03 triangle_fan/strip and Phase 66-02 image_load_colors).
 * Returns a (Image, [Rectangle]) tuple. raylib's GenImageFontAtlas writes
 * per-glyph source rectangles via a Rectangle** out-param; the shim
 * deep-copies those into a fresh Iron_List_Iron_Rectangle and calls
 * free() on the raylib RL_MALLOC'd outer buffer (Pattern 4 copy-out
 * template from Iron_image_load_colors at line 2971).
 *
 * The glyphs are converted to an array of raylib's own (#3118).
 *
 * Font.load_data + Font.from_memory remain DEFERRED: both take [UInt8]
 * fileData which requires Iron_List_uint8_t (not in iron_runtime.h yet).
 * See iron_raylib.h Phase 67 section comment for full defer rationale.
 */

Iron_Tuple_Image__Rectangle_
Iron_font_gen_image_atlas(struct Iron_Font self, Iron_List_Iron_GlyphInfo glyphs, int32_t font_size,
                           int32_t padding, int32_t pack_method) {
    (void)self;
    Rectangle *recs_out = NULL;
    Image rl = { 0 };
    /* What cannot be packed gives the empty image and no rectangles, as
     * raylib gives for no glyphs at all (FontAtlasFits in rtext.c, #1944). */
    int64_t count = glyphs.items && glyphs.count > 0 ? glyphs.count : 0;
    GlyphInfo *infos = count ? calloc((size_t)count, sizeof(*infos)) : NULL;
    if (count && !infos) iron_oom_abort("Font.gen_image_atlas");
    for (int64_t i = 0; i < count; i++) {
        begin_use(glyphs.items[i].image._held, "Image", "Font.gen_image_atlas");
        infos[i] = rl_glyphinfo(&glyphs.items[i]);
    }
    if (count > 0 && count <= INT32_MAX) {
        rl = GenImageFontAtlas(infos, &recs_out, (int)count, (int)font_size,
                               (int)padding, (int)pack_method);
    }
    for (int64_t i = 0; i < count; i++) end_use(&glyphs.items[i].image._held);
    free(infos);
    if (!rl.data) {
        free(recs_out);
        recs_out = NULL;
    }

    /* Build Iron_List_Iron_Rectangle by memcpy'ing each rec into an
     * Iron-owned calloc buffer. raylib allocates recs_out via RL_MALLOC
     * which is plain malloc by default; free() is the matched deallocator. */
    Iron_List_Iron_Rectangle recs = {0};
    recs.items    = NULL;
    recs.count    = 0;
    recs.capacity = 0;
    if (recs_out && glyphs.count > 0) {
        recs.items    = (struct Iron_Rectangle *)calloc((size_t)glyphs.count,
                                                         sizeof(struct Iron_Rectangle));
        recs.capacity = glyphs.count;
        if (recs.items) {
            memcpy(recs.items, recs_out,
                   (size_t)glyphs.count * sizeof(struct Iron_Rectangle));
            recs.count = glyphs.count;
        }
    }
    free(recs_out);

    Iron_Tuple_Image__Rectangle_ out;
    out.v0 = hold_image(rl);
    out.v1 = recs;
    return out;
}

void Iron_font_unload_data(struct Iron_Font self, Iron_List_Iron_GlyphInfo glyphs) {
    (void)self;
    /* Iron drops the list buffer. Each glyph owns its image. */
    for (int64_t i = 0; i < glyphs.count; i++) {
        RL_TAKE(Image, image, glyph, &glyphs.items[i].image, "Font.unload_data");
        UnloadImage(glyph);
    }
}

/* ══════════════════════════════════════════════════════════════════════
 * ── Plan 67-02 Task 1: Text.* namespace utilities ────────────────────
 *
 * TEXT-09 (default-font measure) + TEXT-10 (line spacing). Both are
 * default-font-only; custom-font measure lives on Font.measure_ex in
 * Plan 67-02 Task 2. SetTextLineSpacing mutates raylib's internal
 * gTextLineSpacing state — affects every subsequent multi-line draw
 * (default or custom font).
 *
 * Pitfall 1: MeasureText reads the default atlas; requires Window.init.
 * ══════════════════════════════════════════════════════════════════════ */

int32_t Iron_text_measure(Iron_String text, int32_t font_size) {
    IRON_RL_NEED_WINDOW("Text.measure");
    return (int32_t)MeasureText(iron_string_cstr(&text), (int)font_size);
}

void Iron_text_set_line_spacing(int32_t spacing) {
    SetTextLineSpacing((int)spacing);
}

/* ══════════════════════════════════════════════════════════════════════
 * ── Plan 67-02 Task 2: Font.* instance methods ───────────────────────
 *
 * TEXT-08 custom-font draws + TEXT-10 custom-font measure + TEXT-11
 * glyph lookup. Every shim memcpys Iron_Font (48 B) by value into a
 * raylib Font local using Phase 66-04 Texture-by-value INPUT template.
 *
 * Font_draw_codepoints takes Iron_List_int32_t by value — second raylib
 * call site after Plan 67-01 Font.load_ex. The .items cast from
 * int32_t * to const int * is safe on all 64-bit targets Iron supports
 * (Iron Int32 is int32_t, raylib takes int which is also 32-bit).
 *
 * Iron_font_get_glyph_info gives the caller its own copy of the glyph image.
 *
 * 40 B is under clang's default -Wlarge-by-value-copy threshold (64 B),
 * so no warning is expected for the GlyphInfo return.
 * ══════════════════════════════════════════════════════════════════════ */

/* Custom-font draws (TEXT-08) */

void Iron_font_draw_ex(struct Iron_Font font, Iron_String text,
                        struct Iron_Vector2 position, float font_size,
                        float spacing, struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Font.draw_ex");
    Vector2 p;
    Color   c;
    RL_USE(Font, font, f, &font, "Font.draw_ex");
    memcpy(&p, &position, sizeof(Vector2));
    memcpy(&c, &tint,     sizeof(Color));
    DrawTextEx(f, iron_string_cstr(&text), p, font_size, spacing, c);
}

void Iron_font_draw_pro(struct Iron_Font font, Iron_String text,
                         struct Iron_Vector2 position, struct Iron_Vector2 origin,
                         float rotation, float font_size, float spacing,
                         struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Font.draw_pro");
    Vector2 p, o;
    Color   c;
    RL_USE(Font, font, f, &font, "Font.draw_pro");
    memcpy(&p, &position, sizeof(Vector2));
    memcpy(&o, &origin,   sizeof(Vector2));
    memcpy(&c, &tint,     sizeof(Color));
    DrawTextPro(f, iron_string_cstr(&text), p, o, rotation, font_size, spacing, c);
}

void Iron_font_draw_codepoint(struct Iron_Font font, int32_t codepoint,
                               struct Iron_Vector2 position, float font_size,
                               struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Font.draw_codepoint");
    Vector2 p;
    Color   c;
    RL_USE(Font, font, f, &font, "Font.draw_codepoint");
    memcpy(&p, &position, sizeof(Vector2));
    memcpy(&c, &tint,     sizeof(Color));
    /* As DrawTextEx does for a font that did not load. */
    if (!iron_rl_font_has_glyphs(&f)) f = GetFontDefault();
    if (!iron_rl_font_has_glyphs(&f)) return;
    DrawTextCodepoint(f, (int)codepoint, p, font_size, c);
}

void Iron_font_draw_codepoints(struct Iron_Font font, Iron_List_int32_t codepoints,
                                struct Iron_Vector2 position, float font_size,
                                float spacing, struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Font.draw_codepoints");
    Vector2 p;
    Color   c;
    RL_USE(Font, font, f, &font, "Font.draw_codepoints");
    memcpy(&p, &position, sizeof(Vector2));
    memcpy(&c, &tint,     sizeof(Color));
    /* Iron_List_int32_t.items is int32_t *; raylib wants const int *.
     * Same int32==int target-ABI assumption as Plan 67-01 Font.load_ex. */
    if (!codepoints.items || codepoints.count <= 0 || codepoints.count > INT32_MAX) return;
    if (!iron_rl_font_has_glyphs(&f)) f = GetFontDefault();
    if (!iron_rl_font_has_glyphs(&f)) return;
    DrawTextCodepoints(f, (const int *)codepoints.items, (int)codepoints.count,
                        p, font_size, spacing, c);
}

/* Custom-font measure (TEXT-10) — Vector2 RETURN */

struct Iron_Vector2 Iron_font_measure_ex(struct Iron_Font font, Iron_String text,
                                          float font_size, float spacing) {
    RL_USE(Font, font, f, &font, "Font.measure_ex");
    Vector2 rv = MeasureTextEx(f, iron_string_cstr(&text), font_size, spacing);
    struct Iron_Vector2 out;
    memcpy(&out, &rv, sizeof(struct Iron_Vector2));
    return out;
}

struct Iron_Vector2 Iron_font_measure_codepoints(struct Iron_Font font, Iron_List_int32_t codepoints,
                                                 float font_size, float spacing) {
    RL_USE(Font, font, f, &font, "Font.measure_codepoints");
    struct Iron_Vector2 out = {0};
    if (!codepoints.items || codepoints.count <= 0 || codepoints.count > INT32_MAX) return out;
    if (!iron_rl_font_has_glyphs(&f)) return out;
    Vector2 rv = MeasureTextCodepoints(f, (const int *)codepoints.items, (int)codepoints.count, font_size, spacing);
    memcpy(&out, &rv, sizeof(struct Iron_Vector2));
    return out;
}

/* Glyph lookup (TEXT-11) */

/* raylib answers with the glyph of '?' for a codepoint the font does not
 * have; the drawing functions still do. -1 here. */
static int glyph_of(Font f, int32_t codepoint) {
    if (!iron_rl_font_has_glyphs(&f)) return -1;
    int at = GetGlyphIndex(f, (int)codepoint);
    return f.glyphs[at].value == codepoint ? at : -1;
}

int32_t Iron_font__get_glyph_index(struct Iron_Font font, int32_t codepoint) {
    RL_USE(Font, font, f, &font, "Font.get_glyph_index");
    int at = glyph_of(f, codepoint);
    return found_int32(at >= 0, at);
}

struct Iron_GlyphInfo Iron_font__get_glyph_info(struct Iron_Font font, int32_t codepoint) {
    RL_USE(Font, font, f, &font, "Font.get_glyph_info");
    int at = glyph_of(f, codepoint);
    GlyphInfo rl = { 0 };
    if (found(at >= 0)) {
        rl = f.glyphs[at];
        rl.image = ImageCopy(rl.image);
    }
    return hold_glyphinfo(rl);
}

struct Iron_Rectangle Iron_font__get_glyph_atlas_rec(struct Iron_Font font, int32_t codepoint) {
    RL_USE(Font, font, f, &font, "Font.get_glyph_atlas_rec");
    int at = glyph_of(f, codepoint);
    struct Iron_Rectangle out = { 0 };
    if (found(at >= 0)) memcpy(&out, &f.recs[at], sizeof(struct Iron_Rectangle));
    return out;
}

/* ══════════════════════════════════════════════════════════════════════
 * ── Plan 67-03 Task 1: PROBE — [Int32] RETURN via Text.load_codepoints
 *
 * Pattern 4 (novel for primitive elements): raylib returns int *cps +
 * count via out-param. Shim calloc-s a fresh Iron_List_int32_t, memcpys
 * the codepoints in, calls UnloadCodepoints to free raylib's original
 * buffer.
 *
 * Template source: Iron_image_load_colors at iron_raylib.c:2979-3010
 * (Phase 66-02 — [Color] RETURN via Iron_List_Iron_Color). The Int32
 * variant uses calloc with sizeof(int32_t) instead of sizeof(Iron_Color).
 *
 * Iron_List_int32_t is pre-declared at iron_runtime.h:826 — no macro
 * expansion needed on the runtime side. This probe confirms the
 * foreign-method-stub return-type scan at emit_structs.c:300-313 (Scan B)
 * behaves correctly for primitive-element lists. Because Scan B's
 * emit_ensure_object_list only writes a list of IRON_TYPE_OBJECT
 * elements, primitive [Int32] bypasses Scan B entirely and relies on
 * the runtime pre-declaration — exactly the contract we want.
 * ══════════════════════════════════════════════════════════════════════ */

Iron_List_int32_t Iron_text_load_codepoints(Iron_String text) {
    int count = 0;
    int *cps = LoadCodepoints(iron_string_cstr(&text), &count);
    Iron_List_int32_t out = {0};
    out.items    = NULL;
    out.count    = 0;
    out.capacity = 0;
    if (count > 0) {
        out.items    = (int32_t *)calloc((size_t)count, sizeof(int32_t));
        out.capacity = count;
        if (cps && out.items) {
            memcpy(out.items, cps, (size_t)count * sizeof(int32_t));
            out.count = count;
        }
    }
    UnloadCodepoints(cps);
    return out;
}

/* Match raylib's byte encoding, including surrogate codepoints and its
 * one-byte conversion for negative values. Values above U+10FFFF emit none. */
static size_t encode_codepoint(int32_t cp, char bytes[4]) {
    if (cp < 0) return 0;
    if (cp <= 0x7f) {
        bytes[0] = (char)cp;
        return 1;
    }
    if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return 0;
    size_t n = cp <= 0x7ff ? 2 : cp <= 0xffff ? 3 : 4;
    for (size_t i = n - 1; i > 0; i--) {
        bytes[i] = (char)(0x80 | (cp & 0x3f));
        cp >>= 6;
    }
    bytes[0] = (char)((n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0) | cp);
    return n;
}

Iron_String Iron_text__codepoint_to_utf8(int32_t codepoint) {
    char bytes[4];
    size_t n = encode_codepoint(codepoint, bytes);
    found(n > 0);
    return iron_string_from_cstr(bytes, n);
}

Iron_String Iron_text_load_utf8(Iron_List_int32_t codepoints) {
    Iron_SBRT out = {0};
    for (int64_t i = 0; i < codepoints.count; i++) {
        char bytes[4];
        size_t n = encode_codepoint(codepoints.items[i], bytes);
        if (n && !bytes[0]) break;  /* The bulk result used strlen. */
        iron_sb_push_bytes(&out, (Iron_View_uint8_t){(uint8_t *)bytes, (int64_t)n});
    }
    return iron_sb_finish(&out);
}

int32_t Iron_text_codepoint_count(Iron_String text) {
    return (int32_t)GetCodepointCount(iron_string_cstr(&text));
}

/* The three codepoint readers take a byte offset into the text. raylib is
 * given a pointer and reads from it (GetCodepointPrevious also walks back
 * from it) with nothing to tell it where the text starts or ends, so the
 * offset is checked here against the text's length, which ends at its
 * first NUL as for the other Text functions (#1944).
 *
 * An offset in 0..length reads what raylib reads: at `length` that is the
 * terminator, codepoint 0. Outside it there is nothing to read and the
 * answer is (0, 0): no codepoint, and no bytes consumed. A multi-byte
 * sequence cut short by the end of the text stops at the terminator in
 * raylib's decoders, which test each continuation byte before the next. */
static void text_offset(const char *call, const char *s, int32_t offset) {
    in_range(call, "offset", offset, 0, (int64_t)strlen(s));
}

Iron_Tuple_Int32_Int32 Iron_text_codepoint_at(Iron_String text, int32_t offset) {
    Iron_Tuple_Int32_Int32 out = {0, 0};
    const char *s = iron_string_cstr(&text);
    text_offset("Text.codepoint_at", s, offset);
    int size = 0;
    int cp = GetCodepoint(s + offset, &size);
    out.v0 = (int32_t)cp;
    out.v1 = (int32_t)size;
    return out;
}

Iron_Tuple_Int32_Int32 Iron_text_codepoint_next(Iron_String text, int32_t offset) {
    Iron_Tuple_Int32_Int32 out = {0, 0};
    const char *s = iron_string_cstr(&text);
    text_offset("Text.codepoint_next", s, offset);
    int size = 0;
    int cp = GetCodepointNext(s + offset, &size);
    out.v0 = (int32_t)cp;
    out.v1 = (int32_t)size;
    return out;
}

/* The codepoint that ends just before `offset`. GetCodepointPrevious steps
 * back over continuation bytes until it finds a byte that is not one, and
 * nothing stops it at the start of the text: it is called only when such a
 * byte lies between the start and `offset`. At offset 0 nothing comes
 * before. */
Iron_Tuple_Int32_Int32 Iron_text_codepoint_previous(Iron_String text, int32_t offset) {
    Iron_Tuple_Int32_Int32 out = {0, 0};
    const char *s = iron_string_cstr(&text);
    text_offset("Text.codepoint_previous", s, offset);
    if (offset == 0) return out;
    size_t at = (size_t)offset - 1;
    while (at > 0 && ((unsigned char)s[at] & 0xc0) == 0x80) at--;
    int size = 0;
    int cp;
    if (((unsigned char)s[at] & 0xc0) != 0x80) {
        /* A byte that starts a codepoint lies inside the text: raylib's
         * own walk back stops on it. */
        cp = GetCodepointPrevious(s + offset, &size);
    } else {
        /* Only continuation bytes back to the start: read from there. */
        cp = GetCodepointNext(s, &size);
    }
    /* Never more bytes than were stepped over. */
    if ((size_t)size > (size_t)offset - at) size = (int)((size_t)offset - at);
    out.v0 = (int32_t)cp;
    out.v1 = (int32_t)size;
    return out;
}

/* ══════════════════════════════════════════════════════════════════════
 * ── Plan 67-04 Task 1: TEXT-13 string utilities (20 shims)
 *
 * The string utilities build results in caller-owned storage.
 *
 * Text.append OMITTED: raylib's TextAppend mutates a caller-provided
 * char buffer and advances int *position. Iron Strings are immutable —
 * binding this would require a (String, Int32) tuple wrapping fresh
 * String + new position. Use Text.insert instead for the same semantics
 * with a cleaner API. See 67-RESEARCH.md Open Question 3.
 *
 * Text.copy decision: raylib's TextCopy(char *dst, const char *src)
 * mutates a caller-provided buffer — same immutable-String mismatch as
 * TextAppend. Bound here as a pure functional alternative that returns
 * a fresh Iron String copy of the source, matching what raylib users
 * actually want in most contexts.
 *
 * Iron_text_join + Iron_text_split exercise Iron_List_Iron_String on
 * both sides of the FFI (INPUT for join, RETURN for split). Helpers
 * declared at iron_runtime.h:829 + defined at iron_string.c:434-491.
 * ══════════════════════════════════════════════════════════════════════ */

Iron_String Iron_text_copy(Iron_String source) {
    /* TextCopy mutates a caller-provided char buffer — bind a pure
     * functional alternative instead: return a fresh Iron String copy
     * of the source. Iron Strings are already immutable + copy-on-
     * reference so this matters only at the FFI boundary. */
    const char *src = iron_string_cstr(&source);
    return src ? iron_string_from_cstr(src, strlen(src))
               : iron_string_from_literal("", 0);
}

bool Iron_text_is_equal(Iron_String a, Iron_String b) {
    return (bool)(TextIsEqual(iron_string_cstr(&a), iron_string_cstr(&b)) != 0);
}

int32_t Iron_text_length(Iron_String text) {
    return (int32_t)TextLength(iron_string_cstr(&text));
}

/* raylib 6 uses a 1024-byte buffer for these operations. Keep its formatting
 * ellipsis and 1023-byte substring and case-conversion limits. Insert and
 * replace return an empty string when the nominal result reaches 1023 bytes. */
enum { text_capacity = 1024, split_capacity = 128 };

/* Whether `fmt` can be given to printf with one argument of a known type:
 * it has at most one conversion, that conversion ends in one of
 * `conversions`, and its width and precision are numbers below the buffer
 * size. `%%` is text. `*`, `%n`, a second conversion and a conversion for
 * another type would make printf read arguments that were not passed, or
 * write through one (#1923). `lengths` names the length modifiers that
 * leave the argument type as it is ("h" also allows "hh"). */
static bool text_format_takes(const char *fmt, const char *conversions, const char *lengths) {
    int count = 0;
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') continue;
        p++;
        if (*p == '%') continue;
        if (++count > 1) return false;
        while (*p && strchr("-+ #0", *p)) p++;
        for (int part = 0; part < 2; part++) {
            int value = 0;
            for (; *p >= '0' && *p <= '9'; p++) {
                value = value * 10 + (*p - '0');
                if (value >= text_capacity) return false;
            }
            if (part == 1 || *p != '.') break;
            p++;
        }
        if (*p && strchr(lengths, *p)) {
            char length = *p++;
            if (length == 'h' && *p == 'h') p++;
        }
        if (*p == 0 || !strchr(conversions, *p)) return false;
    }
    return true;
}

static Iron_String text_format(const char *fmt, ...) {
    char buf[text_capacity] = {0};
    va_list args;
    va_start(args, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (len < 0) return iron_string_from_cstr("", 0);
    if (len >= text_capacity) memcpy(buf + text_capacity - 4, "...", 4);
    return iron_string_from_cstr(buf, strlen(buf));
}

/* The format comes from the program. One that does not fit the value
 * gives the empty string, as the other Text functions do for a request
 * they cannot serve. */
Iron_String Iron_text_format_i(Iron_String fmt, int32_t value) {
    const char *f = iron_string_cstr(&fmt);
    if (!text_format_takes(f, "diuxXoc", "h")) return iron_string_from_cstr("", 0);
    return text_format(f, (int)value);
}

Iron_String Iron_text_format_f(Iron_String fmt, float value) {
    const char *f = iron_string_cstr(&fmt);
    if (!text_format_takes(f, "fFeEgGaA", "l")) return iron_string_from_cstr("", 0);
    return text_format(f, (double)value);
}

Iron_String Iron_text_format_s(Iron_String fmt, Iron_String value) {
    const char *f = iron_string_cstr(&fmt);
    if (!text_format_takes(f, "s", "")) return iron_string_from_cstr("", 0);
    return text_format(f, iron_string_cstr(&value));
}

Iron_String Iron_text_subtext(Iron_String text, int32_t position, int32_t length) {
    const char *s = iron_string_cstr(&text);
    size_t len = strlen(s);
    if (position < 0 || (size_t)position >= len || length <= 0)
        return iron_string_from_cstr("", 0);
    size_t n = len - (size_t)position;
    if (n > (size_t)length) n = (size_t)length;
    if (n >= text_capacity) n = text_capacity - 1;
    return iron_string_from_cstr(s + position, n);
}

Iron_String Iron_text_replace(Iron_String text, Iron_String replace, Iron_String by) {
    const char *s = iron_string_cstr(&text);
    const char *needle = iron_string_cstr(&replace), *replacement = iron_string_cstr(&by);
    size_t n = strlen(needle), r = strlen(replacement);
    if (n == 0) return iron_string_from_cstr("", 0);
    char buf[text_capacity];
    size_t written = 0;
    for (;;) {
        const char *hit = strstr(s, needle);
        size_t prefix = hit ? (size_t)(hit - s) : strlen(s);
        if (prefix >= text_capacity - 1 - written) return iron_string_from_cstr("", 0);
        memcpy(buf + written, s, prefix);
        written += prefix;
        if (!hit) break;
        if (r >= text_capacity - 1 - written) return iron_string_from_cstr("", 0);
        memcpy(buf + written, replacement, r);
        written += r;
        s = hit + n;
    }
    return iron_string_from_cstr(buf, written);
}

Iron_String Iron_text_insert(Iron_String text, Iron_String insert_text, int32_t position) {
    const char *s = iron_string_cstr(&text), *insert = iron_string_cstr(&insert_text);
    size_t len = strlen(s), n = strlen(insert);
    in_range("Text.insert", "position", position, 0, (int64_t)len);
    if (len >= text_capacity - 1 || n >= text_capacity - 1 - len) return iron_string_from_cstr("", 0);
    /* Not raylib 6's TextInsert: it goes on in the source at position + n,
     * so the text that follows the insertion point loses n bytes (#1996). */
    size_t at = (size_t)position;
    char buf[text_capacity];
    memcpy(buf, s, at);
    memcpy(buf + at, insert, n);
    memcpy(buf + at + n, s + at, len - at);
    return iron_string_from_cstr(buf, len + n);
}

Iron_String Iron_text_join(Iron_List_Iron_String parts, Iron_String delimiter) {
    /* Grow past raylib's buffer limit. Copy each part while its inline
     * characters are still in scope. All text arguments follow C NUL rules. */
    Iron_SBRT out = {0};
    const char *sep = iron_string_cstr(&delimiter);
    Iron_View_uint8_t sep_bytes = {(uint8_t *)sep, (int64_t)strlen(sep)};
    for (int64_t i = 0; i < Iron_List_Iron_String_len(&parts); i++) {
        Iron_String item = Iron_List_Iron_String_get(&parts, i);
        const char *s = iron_string_cstr(&item);
        if (i) iron_sb_push_bytes(&out, sep_bytes);
        iron_sb_push_bytes(&out, (Iron_View_uint8_t){(uint8_t *)s, (int64_t)strlen(s)});
    }
    return iron_sb_finish(&out);
}

Iron_List_Iron_String Iron_text_split(Iron_String text, Iron_String delimiter) {
    const char *s = iron_string_cstr(&text);
    char delim = iron_string_cstr(&delimiter)[0];
    if (!delim) delim = ',';
    Iron_List_Iron_String out = Iron_List_Iron_String_create();
    /* Keep raylib's first 127 fields and empty last field on saturation.
     * Limit long input to 1023 bytes so the final field always terminates. */
    size_t start = 0, i = 0;
    for (; i < text_capacity - 1 && s[i]; i++) {
        if (s[i] != delim) continue;
        Iron_List_Iron_String_push(&out, iron_string_from_cstr(s + start, i - start));
        start = i + 1;
        if (out.count == split_capacity - 1) {
            i = start;
            break;
        }
    }
    Iron_List_Iron_String_push(&out, iron_string_from_cstr(s + start, i - start));
    return out;
}

int32_t Iron_text__find_index(Iron_String text, Iron_String find) {
    int at = TextFindIndex(iron_string_cstr(&text), iron_string_cstr(&find));
    return found_int32(at >= 0, at);
}

typedef enum { TEXT_UPPERCASE, TEXT_LOWERCASE, TEXT_PASCAL, TEXT_SNAKE, TEXT_CAMEL } TextCase;

static char ascii_upper(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
static char ascii_lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static Iron_String text_case(Iron_String text, TextCase style) {
    const char *s = iron_string_cstr(&text);
    char buf[text_capacity];
    size_t n = 0;
    while (*s && n < sizeof(buf) - 1) {
        char c = *s++;
        switch (style) {
        case TEXT_UPPERCASE: c = ascii_upper(c); break;
        case TEXT_LOWERCASE: c = ascii_lower(c); break;
        case TEXT_SNAKE:
            if (c != ascii_lower(c) && n) {
                buf[n++] = '_';
                if (n == sizeof(buf) - 1) return iron_string_from_cstr(buf, n);
            }
            c = ascii_lower(c);
            break;
        case TEXT_PASCAL:
        case TEXT_CAMEL:
            if (!n) c = style == TEXT_PASCAL ? ascii_upper(c) : ascii_lower(c);
            else if (c == '_') {
                /* What follows the '_' starts a word, whatever it is. raylib
                 * writes a NUL unless it is a small letter (or, for Pascal,
                 * a digit), and the rest of the text is lost (#1996). */
                while (*s == '_') s++;
                if (!*s) continue;
                c = ascii_upper(*s++);
            }
            break;
        }
        buf[n++] = c;
    }
    return iron_string_from_cstr(buf, n);
}

Iron_String Iron_text_to_upper(Iron_String text) { return text_case(text, TEXT_UPPERCASE); }
Iron_String Iron_text_to_lower(Iron_String text) { return text_case(text, TEXT_LOWERCASE); }
Iron_String Iron_text_to_pascal(Iron_String text) { return text_case(text, TEXT_PASCAL); }
Iron_String Iron_text_to_snake(Iron_String text) { return text_case(text, TEXT_SNAKE); }
Iron_String Iron_text_to_camel(Iron_String text) { return text_case(text, TEXT_CAMEL); }

int32_t Iron_text_to_integer(Iron_String text) {
    return (int32_t)TextToInteger(iron_string_cstr(&text));
}

float Iron_text_to_float(Iron_String text) {
    return TextToFloat(iron_string_cstr(&text));
}

/* ── Audio (Phase 68) ─────────────────────────────────────────────── */
/* An audio callback is a closure: raylib's AudioCallback has no parameter for
 * its environment, so raudio.c has a second form of each registration that
 * keeps one (marked `Iron:` there). There is no limit to how many a program
 * registers (#1924).
 *
 * Thread safety: raylib invokes the callback from miniaudio's audio thread,
 * with AUDIO.System.lock held. Iron closure bodies MUST be audio-thread-safe
 * (no Iron heap allocation, no blocking, no audio controls, which take that
 * lock). The compiler releases the closure when the registration returns, so
 * the mixer has a share of its own (#1943): it is given back once the callback
 * is detached or replaced, or its stream is unloaded, and no call is running.
 *
 * Lock order: play_lock, then raylib's AUDIO.System.lock. The count query is
 * atomic so it can run inside a callback.
 */
typedef void (*AudioContextCallback)(void *context, void *bufferData, unsigned int frames);
typedef void (*AudioContextRelease)(void *context);
void SetAudioStreamContextCallback(AudioStream stream, AudioContextCallback callback, void *context, AudioContextRelease release);
void AttachAudioContextProcessor(const AudioStream *stream, AudioContextCallback process, void *context, AudioContextRelease release);

static iron_mutex_t play_lock;
static iron_once_t audio_locks_once = IRON_ONCE_INIT;

static void init_audio_locks(void) {
    iron_mutex_init(&play_lock);
}

static void lock_audio_registry(iron_mutex_t *lock) {
    iron_once(&audio_locks_once, init_audio_locks);
    iron_mutex_lock(lock);
}

/* The code of a closure `func(Int, UInt32)` has the parameters of an
 * AudioContextCallback. memcpy, since a cast between the two function types
 * warns (as IRON_LIST_COLL_IMPL in iron_runtime.h). */
static AudioContextCallback audio_closure_code(Iron_Closure cb) {
    AudioContextCallback code;
    memcpy(&code, &cb.fn, sizeof(code));
    return code;
}

static void *audio_closure_share(Iron_Closure cb) {
    iron_closure_retain(cb);
    return cb.env;
}

static void audio_closure_release(void *env) {
    iron_closure_release((Iron_Closure){.env = env});
}

/* ══════════════════════════════════════════════════════════════════
 * Phase 81 AUDIO Play Registry (AUDIO-01..05)
 *
 * Iron-level 16-slot registry layered over raylib's PlaySound /
 * PlayMusicStream. Provides deterministic non-drop + slot release on
 * stop + slot reuse on restart + typed NoFreeSlot on saturation +
 * clean Audio.detach_all(). CONTEXT.md-locked shape.
 *
 * Size 16 matches raylib's MAX_AUDIO_BUFFER_POOL_CHANNELS.
 *
 * A play that ended by itself keeps its slot until a play finds no other
 * (#1924). Asking raylib whether it goes on takes AUDIO.System.lock, which
 * the count of the slots must not: a callback may ask for it.
 *
 * Match key on stop: raylib AudioBuffer * (stored in PlaySlot.buffer_ptr).
 * For Sound/Music we reuse the embedded AudioStream._buffer field —
 * pointer identity is stable for the lifetime of the Sound/Music object.
 *
 * play_lock orders each table change with its matching native play or stop.
 * ══════════════════════════════════════════════════════════════════ */

#define IRON_PLAY_SLOTS 16

typedef enum {
    PLAY_SLOT_NONE  = 0,
    PLAY_SLOT_SOUND = 1,
    PLAY_SLOT_MUSIC = 2,
} PlaySlotKind;

typedef struct {
    PlaySlotKind kind;
    void        *buffer_ptr;   /* raylib AudioBuffer* = stream._buffer */
    bool         paused;       /* not playing, but not ended either */
    /* Stored copies of the full Sound / Music struct allow
     * Iron_audio_detach_all() to reconstitute a raylib-callable
     * value without walking Iron-side state. Size-bounded:
     * ~48 B * 16 = 768 B for full-Music slots. */
    Sound sound_copy;   /* valid iff kind == PLAY_SLOT_SOUND */
    Music music_copy;   /* valid iff kind == PLAY_SLOT_MUSIC */
} PlaySlot;

static PlaySlot g_play_slots[IRON_PLAY_SLOTS];
static atomic_int g_play_slots_used;

/* Find a slot matching the given buffer pointer or return -1. O(16). */
static int play_slot_find_by_buffer(void *buffer_ptr) {
    if (buffer_ptr == NULL) return -1;
    for (int i = 0; i < IRON_PLAY_SLOTS; i++) {
        if (g_play_slots[i].kind != PLAY_SLOT_NONE &&
            g_play_slots[i].buffer_ptr == buffer_ptr) return i;
    }
    return -1;
}

/* Free every slot of a buffer; no-op if there is none (idempotent stop).
 * A sound played several times holds one slot per play, all with the same
 * buffer, and none of them may outlive it: detach_all stops each slot
 * through its stored copy (#1923). */
static void play_slot_free_by_buffer(void *buffer_ptr) {
    int i;
    while ((i = play_slot_find_by_buffer(buffer_ptr)) >= 0) {
        g_play_slots[i].kind = PLAY_SLOT_NONE;
        g_play_slots[i].buffer_ptr = NULL;
        /* Leave sound_copy/music_copy zeroing implicit — next alloc overwrites. */
        g_play_slots_used--;
    }
}

/* The slot for another play, NULL when 16 are going on. Called, as the
 * next, with play_lock held. */
static PlaySlot *play_slot_take(PlaySlotKind kind, void *buffer_ptr) {
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < IRON_PLAY_SLOTS; i++) {
            PlaySlot *slot = &g_play_slots[i];
            if (slot->kind != PLAY_SLOT_NONE) continue;
            slot->kind       = kind;
            slot->buffer_ptr = buffer_ptr;
            slot->paused     = false;
            g_play_slots_used++;
            return slot;
        }
        for (int i = 0; i < IRON_PLAY_SLOTS; i++) {
            PlaySlot *slot = &g_play_slots[i];
            bool playing = slot->kind == PLAY_SLOT_SOUND ? IsSoundPlaying(slot->sound_copy)
                                                         : IsMusicStreamPlaying(slot->music_copy);
            if (playing || slot->paused) continue;
            slot->kind       = PLAY_SLOT_NONE;
            slot->buffer_ptr = NULL;
            g_play_slots_used--;
        }
    }
    return NULL;
}

/* The plays of a buffer were paused, or go on. */
static void play_slot_set_paused(void *buffer_ptr, bool paused) {
    for (int i = 0; i < IRON_PLAY_SLOTS; i++)
        if (g_play_slots[i].kind != PLAY_SLOT_NONE && g_play_slots[i].buffer_ptr == buffer_ptr)
            g_play_slots[i].paused = paused;
}

/* ── AUDIO-01 Audio device lifecycle (5 shims) ─────────────────────── */
/*
 * Freestanding shims — no instance receiver. Mirrors Phase 61 Window.*
 * shape (e.g., Iron_window_init / Iron_window_close).
 *
 * Pitfall 7 (68-RESEARCH.md): InitAudioDevice logs a TRACELOG warning
 * on backend failure but does NOT crash. Subsequent play / update calls
 * are silent no-ops when !IsAudioDeviceReady(). Iron users guard with
 * `if Audio.is_ready() { ... }` — the smoke test (Plan 68-05) does
 * this for graceful headless / CI degradation.
 */

extern int iron_audio_result;  /* the ma_result of the step that failed (raudio.c) */

bool Iron_audio__init(void) {
    attempt();
    iron_audio_result = 0;
    InitAudioDevice();
    if (IsAudioDeviceReady()) {
        succeed();
        return true;
    }
    const char *said = heard_after("AUDIO: Failed to ");
    char step[64] = "initialize the audio device";
    if (said) snprintf(step, sizeof(step), "%.*s", (int)strcspn(said, "\n"), said);
    fail_with(FAILED_AUDIO_INIT, NULL, step, NULL, iron_audio_result);
    return false;
}

/* Nothing plays once the device is closed: the registry is emptied with it. */
void Iron_audio_close(void) {
    lock_audio_registry(&play_lock);
    for (int i = 0; i < IRON_PLAY_SLOTS; i++) {
        g_play_slots[i].kind = PLAY_SLOT_NONE;
        g_play_slots[i].buffer_ptr = NULL;
    }
    g_play_slots_used = 0;
    iron_mutex_unlock(&play_lock);
    CloseAudioDevice();
}

bool Iron_audio_is_ready(void) {
    return (bool)(IsAudioDeviceReady() != 0);
}

void Iron_audio_set_master_volume(float volume) {
    SetMasterVolume(volume);
}

float Iron_audio_get_master_volume(void) {
    return GetMasterVolume();
}

/* ── AUDIO-02 Wave load/unload + AUDIO-04 export (6 shims) ─────────── */
/*
 * Wave is 24 B (4 x uint32_t + void *_data). Struct-by-value in+out
 * uses Phase 66-04 RenderTexture template: memcpy into Wave local for
 * INPUT-by-value shims, memcpy out of Wave local for RETURN-by-value.
 *
 * ABI-UINT8 consumer: Wave.load_from_memory takes [UInt8] data —
 * first real consumer of Plan 68-01 Task 1's IRON_LIST_DECL(uint8_t,
 * uint8_t). Shim forwards file_data.items directly (already uint8_t *).
 *
 * Note: LoadWave returns Wave with frameCount=0 on failure + prints
 * TRACELOG warning. Users MUST call wave.is_valid() before wave.to_sound().
 */

static struct Iron_Wave loaded_wave(Wave wave, const char *path, const char *extension) {
    if (wave.data && wave.frameCount > 0) {
        succeed();
        return hold_wave(wave);
    }
    UnloadWave(wave);
    fail_load(path, extension);
    return (struct Iron_Wave){0};
}

static Wave read_wave(const char *file) {
    int size = 0;
    char type[16];
    unsigned char *bytes = LoadFileData(file, &size);
    if (!bytes) return (Wave){0};
    Iron_String extension = iron_string_from_cstr(extension_of(file), strlen(extension_of(file)));
    Wave wave = LoadWaveFromMemory(lower_type(extension, type), bytes, size);
    iron_string_release(&extension);
    UnloadFileData(bytes);
    return wave;
}

struct Iron_Wave Iron_wave__load(Iron_String file_name) {
    const char *file = iron_string_cstr(&file_name);
    attempt();
    return loaded_wave(read_wave(file), file, extension_of(file));
}

struct Iron_Wave Iron_wave__load_from_memory(Iron_String file_type, Iron_List_uint8_t file_data) {
    char type[16];
    attempt();
    if (!list_bytes(file_data)) return (struct Iron_Wave){0};
    Wave wave = LoadWaveFromMemory(lower_type(file_type, type), file_data.items, (int)file_data.count);
    return loaded_wave(wave, "", iron_string_cstr(&file_type));
}

bool Iron_wave_is_valid(struct Iron_Wave wave) {
    RL_TRY(Wave, wave, rl, &wave);
    return (bool)(IsWaveValid(rl) != 0);
}

void Iron_wave_unload(struct Iron_Wave wave) {
    RL_TAKE(Wave, wave, rl, &wave, "Wave.unload");
    UnloadWave(rl);
}

bool Iron_wave__export(struct Iron_Wave wave, Iron_String file_name) {
    RL_USE(Wave, wave, rl, &wave, "Wave.export");
    const char *file = iron_string_cstr(&file_name);
    attempt();
    if (!rl.data || rl.frameCount == 0) {
        fail(FAILED_EMPTY, NULL);
        return false;
    }
    /* raylib only says that it failed. */
    if (!IsFileExtension(file, ".wav;.qoa;.raw")) {
        fail_unsupported(file, extension_of(file));
        return false;
    }
    return end_write(ExportWave(rl, file), file);
}

bool Iron_wave__export_as_code(struct Iron_Wave wave, Iron_String file_name) {
    RL_USE(Wave, wave, rl, &wave, "Wave.export_as_code");
    const char *file = iron_string_cstr(&file_name);
    uint64_t samples = (uint64_t)rl.frameCount * rl.channels;
    unsigned sample_bytes = rl.sampleSize / 8;
    attempt();
    if (!samples || !rl.data || !sample_bytes || samples > SIZE_MAX / sample_bytes) {
        fail(FAILED_EMPTY, NULL);
        return false;
    }
    size_t bytes = (size_t)samples * sample_bytes;
    char name[256];
    Iron_SBRT out = {0};
    code_header(&out, file, name, "WaveAsCode exporter v1.1 - Wave data exported as an array of bytes",
                "2018-2026", true, false);
    code_printf(&out, "// Wave data information\n#define %s_FRAME_COUNT      %u\n", name, rl.frameCount);
    code_printf(&out, "#define %s_SAMPLE_RATE      %u\n#define %s_SAMPLE_SIZE      %u\n",
                name, rl.sampleRate, name, rl.sampleSize);
    code_printf(&out, "#define %s_CHANNELS         %u\n\n", name, rl.channels);
    if (rl.sampleSize == 32) {
        code_printf(&out, "static float %s_DATA[%zu] = {\n", name, bytes/4);
        const float *pcm = rl.data;
        for (size_t i = 0; i < bytes/4; i++) {
            code_printf(&out, "%.4ff", pcm[i]);
            if (i + 1 < bytes/4) code_printf(&out, (i+1)%20 == 0 ? ",\n    " : ", ");
        }
        code_printf(&out, " };\n");
    } else {
        code_printf(&out, "static unsigned char %s_DATA[%zu] = { ", name, bytes);
        code_bytes(&out, rl.data, bytes, true);
    }
    return code_save(&out, file);
}

/* ── AUDIO-03 Wave manipulation (4 shims; wave.to_sound in 68-03) ──── */
/*
 * Pattern 1: WaveCopy returns Wave by value. Shim memcpys in+out.
 * Pattern 2 (mutating-return-by-value, Phase 66-03 template):
 *   WaveCrop + WaveFormat take `Wave *wave` and mutate in place.
 *   Shim: memcpy INPUT to local, call raylib with &local, memcpy
 *   OUT to return slot. Iron sees a fresh Wave by value.
 * Pattern 3 (ABI-FLOAT32 RETURN, Plan 68-01 consumer):
 *   LoadWaveSamples returns raylib-owned float*. Shim deep-copies
 *   into Iron_List_float via _create_with_capacity + _push
 *   loop, then calls UnloadWaveSamples to release raylib's buffer.
 *   No user-facing unload-samples method — lifecycle owned by shim.
 *
 * Naming note (Plan 68-01 SUMMARY key finding #2): the monomorphized
 * List type suffix is `float`, not `Iron_Float32` — matches Iron's
 * emit_type_to_c output (Float32 -> "float"). Helpers are
 * Iron_List_float_create_with_capacity + Iron_List_float_push.
 */

struct Iron_Wave Iron_wave_copy(struct Iron_Wave wave) {
    RL_USE(Wave, wave, rl, &wave, "Wave.copy");
    Wave dup = WaveCopy(rl);
    return hold_wave(dup);
}

struct Iron_Wave Iron_wave_crop(struct Iron_Wave wave, int32_t init_frame, int32_t final_frame) {
    in_range("Wave.crop", "initFrame", init_frame, 0, (int64_t)wave.frameCount - 1);
    in_range("Wave.crop", "finalFrame", final_frame, (int64_t)init_frame + 1, wave.frameCount);
    RL_TAKE(Wave, wave, local, &wave, "Wave.crop");
    WaveCrop(&local, (int)init_frame, (int)final_frame);
    return hold_wave(local);
}

struct Iron_Wave Iron_wave_format(struct Iron_Wave wave, int32_t sample_rate, int32_t sample_size, int32_t channels) {
    /* Same Phase 66-03 mutating-return-by-value shape. */
    /* WaveFormat converts to float for any sample size other than 8 and
     * 16 and allocates frames*channels*(size/8) bytes: for a size that is
     * not 8, 16 or 32 the conversion writes past that. The byte count is a
     * 32-bit product. The wave is returned as it was for a format raylib
     * cannot hold (#1944); miniaudio has 254 channels at most. */
    bool can = wave._data && wave.frameCount > 0 && wave.sampleRate > 0 &&
               (sample_size == 8 || sample_size == 16 || sample_size == 32) &&
               sample_rate >= 1 && channels >= 1 && channels <= 254;
    if (can) {
        uint64_t frames = (uint64_t)wave.frameCount * (uint64_t)sample_rate / wave.sampleRate + 2;
        uint64_t bytes = frames * (uint64_t)channels * (uint64_t)(sample_size / 8);
        can = bytes <= INT32_MAX;
    }
    if (can) {
        RL_TAKE(Wave, wave, local, &wave, "Wave.format");
        WaveFormat(&local, (int)sample_rate, (int)sample_size, (int)channels);
        return hold_wave(local);
    }
    check_held(wave._held, "Wave", "Wave.format");
    return wave;
}

Iron_List_float Iron_wave_load_samples(struct Iron_Wave wave) {
    /* Plan 68-01 ABI-FLOAT32 RETURN consumer. Deep-copies raylib's
     * float* into Iron-owned Iron_List_float, then calls
     * UnloadWaveSamples so users never see the raw pointer.
     * Length = frameCount × channels (raylib convention). */
    RL_USE(Wave, wave, w, &wave, "Wave.load_samples");
    float *raw = LoadWaveSamples(w);
    int64_t n = (int64_t)(w.frameCount * w.channels);
    Iron_List_float out = Iron_List_float_create_with_capacity(n);
    if (raw) {
        for (int64_t i = 0; i < n; i++) {
            Iron_List_float_push(&out, raw[i]);
        }
        UnloadWaveSamples(raw);
    }
    return out;
}

/* ── AUDIO-05 Sound load/unload + alias (6 shims) ──────────────────── */
/*
 * Sound is 32 B (embeds AudioStream by value + frameCount). Well under
 * the Phase 64 validated 120 B struct-by-value ceiling. All shims use
 * the INPUT-by-value memcpy template established in Phase 61 (Window)
 * and Phase 66 (Image/Texture).
 *
 * An alias is a buffer of its own that plays the source's samples. raylib
 * leaves it to the program to unload the aliases first, and to call the
 * right one of UnloadSound and UnloadSoundAlias. Here the sounds that play
 * the same samples are counted (Backing), and the last one unloaded, source
 * or alias, by unload or unload_alias, frees them (#1973).
 */

/* A sound, an alias or a stream has a buffer that the mixer reads. */
static bool audio_ready(void) {
    if (IsAudioDeviceReady()) return true;
    fail(FAILED_AUDIO_NOT_READY, NULL);
    return false;
}

static void fail_audio_buffer(void) {
    fail(FAILED_AUDIO_BUFFER, failure.heard ? heard() : "the audio buffer could not be made");
}

static struct Iron_Sound made_sound(Sound sound) {
    if (sound.stream.buffer && sound.frameCount > 0) {
        succeed();
        return hold_sound(sound);
    }
    fail_audio_buffer();
    UnloadSound(sound);
    return (struct Iron_Sound){0};
}

static struct Iron_Sound sound_from_wave(Wave wave) {
    attempt();
    if (!audio_ready()) return (struct Iron_Sound){0};
    if (!wave.data) {
        fail(FAILED_EMPTY, NULL);
        return (struct Iron_Sound){0};
    }
    return made_sound(LoadSoundFromWave(wave));
}

struct Iron_Sound Iron_sound__load(Iron_String file_name) {
    const char *file = iron_string_cstr(&file_name);
    attempt();
    if (!audio_ready()) return (struct Iron_Sound){0};
    Wave wave = read_wave(file);
    if (!wave.data || wave.frameCount == 0) {
        UnloadWave(wave);
        fail_load(file, extension_of(file));
        return (struct Iron_Sound){0};
    }
    Sound sound = LoadSoundFromWave(wave);
    UnloadWave(wave);
    return made_sound(sound);
}

struct Iron_Sound Iron_sound__from_wave(const struct Iron_Wave *wave) {
    RL_USE(Wave, wave, w, wave, "Sound.from_wave");
    return sound_from_wave(w);
}

static Backing *new_backing(size_t file_size, const char *call) {
    Backing *backing = calloc(1, sizeof(*backing) + file_size);
    if (!backing) iron_oom_abort(call);
    backing->owners = 1;
    return backing;
}

struct Iron_Sound Iron_sound__alias(struct Iron_Sound source) {
    /* The source is held for the whole call: its samples stay. */
    RL_USE(Sound, sound, rl, &source, "Sound.alias");
    attempt();
    if (!audio_ready()) return (struct Iron_Sound){0};
    /* LoadSoundAlias reads the source's buffer without looking. */
    if (!rl.stream.buffer) {
        fail(FAILED_EMPTY, NULL);
        return (struct Iron_Sound){0};
    }
    Sound made = LoadSoundAlias(rl);
    if (!made.stream.buffer) {
        fail_audio_buffer();
        return (struct Iron_Sound){0};
    }
    struct Iron_Sound alias = hold_sound(made);
    succeed();
    lock_audio_registry(&play_lock);
    lock_resources();
    Backing *samples = find_resource(HELD_Sound(&source))->backing;
    iron_mutex_unlock(&resource_lock);
    if (!samples) {
        samples = new_backing(0, "Sound.alias");
        set_backing(HELD_Sound(&source), samples);
    }
    samples->owners++;
    set_backing(HELD_Sound(&alias), samples);
    iron_mutex_unlock(&play_lock);
    return alias;
}

bool Iron_sound_is_valid(struct Iron_Sound sound) {
    RL_TRY(Sound, sound, rl, &sound);
    return (bool)(IsSoundValid(rl) != 0);
}

/* The unload of a sound, a music and a stream, which may be the one of a
 * sound or a music. It frees the buffer the registry's copy points to, so
 * the buffer leaves the registry first, under the lock that orders the
 * registry with play, stop and detach_all. The lock is kept until raylib has
 * let go of the buffer: the last sound to be unloaded frees samples that the
 * mixer reads through no other. */
static void unload_audio(const struct Iron_AudioStream *stream, const char *type, const char *call) {
    Backing *backing = end_backed(stream->_held, type, call);
    AudioStream rl = rl_audiostream(stream);
    lock_audio_registry(&play_lock);
    play_slot_free_by_buffer(rl.buffer);
    if (backing && --backing->owners > 0) {
        UnloadSoundAlias((Sound){.stream = rl});
        backing = NULL;
    } else if (backing && backing->music.ctxData) {
        UnloadMusicStream(backing->music);  /* rewinds one that plays, which reads the file */
    } else if (strcmp(type, "Sound") == 0) {
        UnloadSound((Sound){.stream = rl});
    } else {
        UnloadAudioStream(rl);  /* the same, and says so in raylib's log */
    }
    free(backing);
    iron_mutex_unlock(&play_lock);
}

void Iron_sound_unload(struct Iron_Sound sound) {
    unload_audio(&sound.stream, "Sound", "Sound.unload");
}

void Iron_sound_unload_alias(struct Iron_Sound alias) {
    unload_audio(&alias.stream, "Sound", "Sound.unload_alias");
}

/* ── AUDIO-03 bridge: wave.to_sound() forwards to Iron_sound_from_wave */
/*
 * Pattern-2 forwarding stub. Iron exposes both wave.to_sound() and
 * Sound.from_wave(wave) as alias entry points; ironc name-mangles
 * them to distinct C symbols (Iron_wave_to_sound vs
 * Iron_sound_from_wave). Keeping one shim body avoids divergent
 * semantics; the forwarder is a pure call-through.
 */
struct Iron_Sound Iron_wave__to_sound(struct Iron_Wave wave) {
    RL_USE(Wave, wave, w, &wave, "Wave.to_sound");
    return sound_from_wave(w);
}

/* ── AUDIO-06 Sound management (5 shims) ───────────────────────────── */
/*
 * All 5 methods follow the Phase 61 INPUT-by-value memcpy template:
 * memcpy Iron_Sound → Sound local, invoke raylib, optional Bool
 * coercion via (bool)(... != 0). No return-slot memcpy needed (4 void
 * returns + 1 bool return).
 */

/* Sound.play. The failures it leaves for RaylibFailure (#1888):
 * - AudioDeviceNotReady when !IsAudioDeviceReady() — raylib would
 *   silently no-op; Iron makes it diagnosable.
 * - NoFreeSlot when all 16 registry slots are occupied — raylib
 *   would silently drop; Iron makes it diagnosable.
 * Registry is updated BEFORE PlaySound so a concurrent stop on the
 * same buffer pointer cannot race past a partially-registered play. */
bool Iron_sound__play(struct Iron_Sound sound) {
    /* Held before the registry is locked: an unload in another task waits
     * for this use, and takes the lock after it. */
    RL_USE(Sound, sound, rl, &sound, "Sound.play");
    attempt();
    if (!audio_ready()) return false;
    lock_audio_registry(&play_lock);
    PlaySlot *slot = play_slot_take(PLAY_SLOT_SOUND, sound.stream._buffer);
    if (!slot) {
        iron_mutex_unlock(&play_lock);
        fail(FAILED_NO_SLOT, NULL);
        return false;
    }

    slot->sound_copy = rl;
    play_slot_set_paused(sound.stream._buffer, false);
    PlaySound(rl);
    iron_mutex_unlock(&play_lock);

    succeed();
    return true;
}

/* Phase 81 AUDIO-02: Sound.stop releases the registry slot BEFORE
 * dispatching StopSound. raylib's StopSound is idempotent for
 * unregistered sounds, so double-stop is a safe no-op. */
void Iron_sound_stop(struct Iron_Sound sound) {
    RL_USE(Sound, sound, rl, &sound, "Sound.stop");
    lock_audio_registry(&play_lock);
    play_slot_free_by_buffer(sound.stream._buffer);
    StopSound(rl);
    iron_mutex_unlock(&play_lock);
}

void Iron_sound_pause(struct Iron_Sound sound) {
    RL_USE(Sound, sound, rl, &sound, "Sound.pause");
    lock_audio_registry(&play_lock);
    if (IsSoundPlaying(rl)) play_slot_set_paused(sound.stream._buffer, true);
    PauseSound(rl);
    iron_mutex_unlock(&play_lock);
}

void Iron_sound_resume(struct Iron_Sound sound) {
    RL_USE(Sound, sound, rl, &sound, "Sound.resume");
    lock_audio_registry(&play_lock);
    play_slot_set_paused(sound.stream._buffer, false);
    ResumeSound(rl);
    iron_mutex_unlock(&play_lock);
}

bool Iron_sound_is_playing(struct Iron_Sound sound) {
    RL_USE(Sound, sound, rl, &sound, "Sound.is_playing");
    return (bool)(IsSoundPlaying(rl) != 0);
}

/* ── AUDIO-07 Sound configure (3 shims) ────────────────────────────── */
/*
 * raylib volume/pitch/pan are float (Iron Float32). SetSoundPan takes
 * 0.0..1.0 (0=full-left, 0.5=centre, 1=full-right). Out-of-range
 * values are clamped internally by raylib — no Iron-side validation.
 */

void Iron_sound_set_volume(struct Iron_Sound sound, float volume) {
    RL_USE(Sound, sound, rl, &sound, "Sound.set_volume");
    SetSoundVolume(rl, volume);
}

void Iron_sound_set_pitch(struct Iron_Sound sound, float pitch) {
    RL_USE(Sound, sound, rl, &sound, "Sound.set_pitch");
    SetSoundPitch(rl, pitch);
}

void Iron_sound_set_pan(struct Iron_Sound sound, float pan) {
    RL_USE(Sound, sound, rl, &sound, "Sound.set_pan");
    SetSoundPan(rl, pan);
}

/* ── AUDIO-08 Sound update (1 shim, ABI-FLOAT32 INPUT) ─────────────── */
/*
 * First live ABI-FLOAT32 INPUT consumer. raylib's UpdateSound
 * signature is `void(Sound, const void *, int)`.
 * Iron_List_float.items is already `float *` — pass directly as
 * `const void *` (C implicitly converts any object pointer to
 * `void *`; no cast needed).
 *
 * Count semantics (raudio.c, UpdateSound): the count is in frames of the
 * sound's buffer, which LoadSoundFromWave always makes in the device's
 * format (AUDIO_DEVICE_FORMAT float, AUDIO_DEVICE_CHANNELS 2): eight
 * bytes a frame, whatever the wave's own format was.
 *
 * Iron_List element-type mangling: the list type is `Iron_List_float`
 * (emit_type_to_c output for Float32 = "float"). Plan 68-02 SUMMARY
 * key finding #2 + Rule 3 Blocking deviation established this. Do
 * NOT use `Iron_List_Iron_Float32` — that symbol does not exist.
 */

void Iron_sound_update(struct Iron_Sound sound,
                        Iron_List_float data,
                        int32_t sample_count) {
    RL_USE(Sound, sound, rl, &sound, "Sound.update");
    /* UpdateSound copies `count` frames into the sound's buffer, which
     * holds sound.frameCount frames in the device's format (two Float32 a
     * frame), and checks neither the buffer nor the list: the count is
     * held to both (#1944). */
    int frames = iron_rl_count_in_list(data.count / 2, sample_count);
    if (!rl.stream.buffer || frames <= 0) return;
    if ((unsigned int)frames > rl.frameCount) frames = (int)rl.frameCount;
    if (frames <= 0) return;
    UpdateSound(rl, data.items, frames);
}

/* ── AUDIO-09 Music load/unload (4 shims) ──────────────────────────── */
/*
 * Music is the largest audio struct (48 B = AudioStream 24 B + uint32
 * frameCount + bool looping + int ctxType + void *_ctxData). Well
 * under Phase 64's validated 120 B struct-by-value FFI ceiling.
 *
 * 2nd live ABI-UINT8 INPUT consumer after Plan 68-02
 * Wave.load_from_memory — same Iron_List_uint8_t pattern. Confirms the
 * abi-uint8 probe (Plan 68-01) works for multiple distinct type
 * contexts.
 *
 * Failure semantics: LoadMusicStream sets ctxType = MUSIC_AUDIO_NONE
 * (0) and _ctxData = NULL when the file cannot be loaded, and prints
 * a TRACELOG warning. Callers MUST guard with music.is_valid() before
 * play/update. IsMusicValid returns false when ctxType == NONE or
 * _ctxData is NULL.
 */

/* The value of a music that raylib loaded, which takes over `backing`. */
static struct Iron_Music back_music(Music rl, Backing *backing) {
    struct Iron_Music music = hold_music(rl);
    backing->music = rl;
    if (HELD_Music(&music) != 0) set_backing(HELD_Music(&music), backing);
    else free(backing);
    return music;
}

static struct Iron_Music loaded_music(Music music, Backing *backing, const char *path, const char *extension) {
    if (IsMusicValid(music) && music.stream.buffer) {
        succeed();
        return back_music(music, backing);
    }
    bool buffer_failed = music.ctxData != NULL && !music.stream.buffer;
    if (music.ctxData) UnloadMusicStream(music);
    free(backing);
    if (buffer_failed) fail_audio_buffer();
    else fail_load(path, extension);
    return (struct Iron_Music){0};
}

struct Iron_Music Iron_music__load(Iron_String file_name) {
    const char *file = iron_string_cstr(&file_name);
    attempt();
    if (!audio_ready()) return (struct Iron_Music){0};
    /* raylib's decoders open the file. */
    if (!can_read(file)) {
        fail_file();
        return (struct Iron_Music){0};
    }
    return loaded_music(LoadMusicStream(file), new_backing(0, "Music.load"), file, extension_of(file));
}

struct Iron_Music Iron_music__load_from_memory(Iron_String file_type, Iron_List_uint8_t data) {
    char type[16];
    attempt();
    if (!audio_ready() || !list_bytes(data)) return (struct Iron_Music){0};
    /* The decoders read the file as the music plays, and the program may
     * change or free its list: the music plays from a copy (#1973). */
    Backing *backing = new_backing((size_t)data.count, "Music.load_from_memory");
    memcpy(backing->bytes, data.items, (size_t)data.count);
    Music music = LoadMusicStreamFromMemory(lower_type(file_type, type), backing->bytes, (int)data.count);
    return loaded_music(music, backing, "", iron_string_cstr(&file_type));
}

bool Iron_music_is_valid(struct Iron_Music music) {
    RL_TRY(Music, music, rl, &music);
    return (bool)(IsMusicValid(rl) != 0);
}

void Iron_music_unload(struct Iron_Music music) {
    unload_audio(&music.stream, "Music", "Music.unload");
}

/*
 * Music.set_looping — val-field write fallback, mutating-return-by-
 * value template (Phase 66-03 applied to audio). Source analysis of
 * src/analyzer/typecheck.c:2758 shows val-immutability is enforced
 * ONLY on IRON_NODE_IDENT targets (local variables), NOT on
 * IRON_NODE_FIELD_ACCESS targets — so `m.looping = true` would
 * likely compile after the next ironc rebuild. This setter exists
 * as the defensive portable form: works under current ironc, works
 * after a rebuild, and makes the "return a fresh Music" semantics
 * explicit at call sites. Iron use:
 *
 *     val m2 = m.set_looping(true)
 *     m2.update()
 */
struct Iron_Music Iron_music_set_looping(struct Iron_Music music, bool looping) {
    RL_USE(Music, music, local, &music, "Music.set_looping");
    local.looping = looping;
    return iron_music(local, HELD_Music(&music));
}

/* ── AUDIO-10 Music management (6 shims) ───────────────────────────── */
/*
 * INPUT-by-value memcpy template (Phase 61 / Plan 68-02..03 precedent).
 * All six shims follow the same shape: memcpy Iron_Music → local Music,
 * dispatch to raylib with the local, return is void (or Bool for the
 * is_playing predicate).
 *
 * Naming asymmetry: raylib uses IsMusicStreamPlaying (with Stream
 * infix) but IsMusicValid (without). Iron flattens both to
 * music.is_valid + music.is_playing. This shim binds is_playing to
 * the with-Stream raylib function; the is_valid shim (Iron_music_is_valid
 * above) binds to the without-Stream raylib function. Iron surface
 * stays symmetric.
 *
 * music.update must be called every frame from the user's main loop
 * to feed raylib's audio buffer. raylib's internals are no-ops when
 * the audio device is not ready, so guarding with Audio.is_ready() is
 * optional but recommended for clarity in headless environments.
 */

/* Music.play mirrors Sound.play: same shared 16-slot registry, same
 * failures. */
bool Iron_music__play(struct Iron_Music music) {
    /* Held before the registry is locked: an unload in another task waits
     * for this use, and takes the lock after it. */
    RL_USE(Music, music, rl, &music, "Music.play");
    attempt();
    if (!audio_ready()) return false;
    lock_audio_registry(&play_lock);
    PlaySlot *slot = play_slot_take(PLAY_SLOT_MUSIC, music.stream._buffer);
    if (!slot) {
        iron_mutex_unlock(&play_lock);
        fail(FAILED_NO_SLOT, NULL);
        return false;
    }

    slot->music_copy = rl;
    play_slot_set_paused(music.stream._buffer, false);
    PlayMusicStream(rl);
    iron_mutex_unlock(&play_lock);

    succeed();
    return true;
}

bool Iron_music_is_playing(struct Iron_Music music) {
    RL_USE(Music, music, rl, &music, "Music.is_playing");
    return (bool)(IsMusicStreamPlaying(rl) != 0);
}

void Iron_music_update(struct Iron_Music music) {
    RL_USE(Music, music, rl, &music, "Music.update");
    UpdateMusicStream(rl);
}

/* Phase 81 AUDIO-02: Music.stop releases the registry slot BEFORE
 * dispatching StopMusicStream. raylib is idempotent for unregistered
 * streams, so double-stop is a safe no-op. */
void Iron_music_stop(struct Iron_Music music) {
    RL_USE(Music, music, rl, &music, "Music.stop");
    lock_audio_registry(&play_lock);
    play_slot_free_by_buffer(music.stream._buffer);
    StopMusicStream(rl);
    iron_mutex_unlock(&play_lock);
}

void Iron_music_pause(struct Iron_Music music) {
    RL_USE(Music, music, rl, &music, "Music.pause");
    lock_audio_registry(&play_lock);
    if (IsMusicStreamPlaying(rl)) play_slot_set_paused(music.stream._buffer, true);
    PauseMusicStream(rl);
    iron_mutex_unlock(&play_lock);
}

void Iron_music_resume(struct Iron_Music music) {
    RL_USE(Music, music, rl, &music, "Music.resume");
    lock_audio_registry(&play_lock);
    play_slot_set_paused(music.stream._buffer, false);
    ResumeMusicStream(rl);
    iron_mutex_unlock(&play_lock);
}

/* ══════════════════════════════════════════════════════════════════
 * Phase 81 AUDIO-05 — Audio.detach_all + Audio.active_slot_count
 *
 * detach_all walks all 16 registry slots; for each used slot, calls
 * the appropriate raylib stop (StopSound / StopMusicStream) using the
 * stored Sound/Music copy. All slots then cleared and counter reset
 * to 0. Safe when device is not ready (raylib stops are no-ops).
 *
 * active_slot_count returns the counter directly as Int32 (no scan).
 * Primary consumers: tests/manual/audio_slot_bookkeeping.iron (added
 * in Plan 02). Also useful as a diagnostic signal from game code.
 * ══════════════════════════════════════════════════════════════════ */

void Iron_audio_detach_all(void) {
    lock_audio_registry(&play_lock);
    for (int i = 0; i < IRON_PLAY_SLOTS; i++) {
        if (g_play_slots[i].kind == PLAY_SLOT_NONE) continue;
        if (g_play_slots[i].kind == PLAY_SLOT_SOUND) {
            StopSound(g_play_slots[i].sound_copy);
        } else if (g_play_slots[i].kind == PLAY_SLOT_MUSIC) {
            StopMusicStream(g_play_slots[i].music_copy);
        }
        g_play_slots[i].kind = PLAY_SLOT_NONE;
        g_play_slots[i].buffer_ptr = NULL;
    }
    g_play_slots_used = 0;
    iron_mutex_unlock(&play_lock);
}

int32_t Iron_audio_active_slot_count(void) {
    return (int32_t)g_play_slots_used;
}

/* ── AUDIO-11 Music configure + query (6 shims) ────────────────────── */
/*
 * All parameters and returns are raylib's float == Iron's Float32.
 * seek position, get_time_length, get_time_played are in seconds.
 * volume and pan are in the 0..1 range (clamped inside raylib).
 * pitch is a multiplier relative to the track's native playback speed
 * (1.0 = original, 2.0 = double speed, 0.5 = half speed).
 *
 * Same INPUT-by-value memcpy template as AUDIO-10 management block.
 */

void Iron_music_seek(struct Iron_Music music, float position) {
    RL_USE(Music, music, rl, &music, "Music.seek");
    /* A music stream that did not load has no buffer to seek in. */
    if (!rl.stream.buffer) return;
    SeekMusicStream(rl, position);
}

void Iron_music_set_volume(struct Iron_Music music, float volume) {
    RL_USE(Music, music, rl, &music, "Music.set_volume");
    SetMusicVolume(rl, volume);
}

void Iron_music_set_pitch(struct Iron_Music music, float pitch) {
    RL_USE(Music, music, rl, &music, "Music.set_pitch");
    SetMusicPitch(rl, pitch);
}

void Iron_music_set_pan(struct Iron_Music music, float pan) {
    RL_USE(Music, music, rl, &music, "Music.set_pan");
    SetMusicPan(rl, pan);
}

float Iron_music_get_time_length(struct Iron_Music music) {
    RL_USE(Music, music, rl, &music, "Music.get_time_length");
    return GetMusicTimeLength(rl);
}

float Iron_music_get_time_played(struct Iron_Music music) {
    RL_USE(Music, music, rl, &music, "Music.get_time_played");
    return GetMusicTimePlayed(rl);
}

/* ── AUDIO-12 AudioStream standard (14 shims; 5 callback shims below) ─ */
/*
 * 24 B AudioStream struct-by-value crossing. memcpy INPUT (Iron_AudioStream
 * → raylib AudioStream) before every raylib call; memcpy OUTPUT on load.
 * 2nd live ABI-FLOAT32 INPUT consumer (stream.update) — shim forwards
 * data.items (float *) as raylib's `const void *` (UpdateAudioStream
 * reinterprets based on stream.sampleSize).  frame_count is the number
 * of FRAMES (not samples — interleaved for multi-channel audio).
 *
 * ironc mangles Iron methods `AudioStream.X(stream: AudioStream, ...)` as
 * Iron_audiostream_X (lowercase namespace — matches existing Font.*,
 * Image.*, Texture.* precedent).
 */

struct Iron_AudioStream Iron_audiostream__load(uint32_t sample_rate,
                                               uint32_t sample_size,
                                               uint32_t channels) {
    attempt();
    if (!audio_ready()) return (struct Iron_AudioStream){0};
    /* raylib allocates the buffer as float for any sample size other
     * than 8 and 16 and then writes sampleSize/8 bytes a sample (#1944). */
    if (sample_size != 8 && sample_size != 16 && sample_size != 32) {
        fail(FAILED_REJECTED, "a sample has 8, 16 or 32 bits");
        return (struct Iron_AudioStream){0};
    }
    AudioStream stream = LoadAudioStream((unsigned int)sample_rate, (unsigned int)sample_size,
                                         (unsigned int)channels);
    if (!stream.buffer) {
        fail_audio_buffer();
        return (struct Iron_AudioStream){0};
    }
    succeed();
    return hold_audiostream(stream);
}

bool Iron_audiostream_is_valid(struct Iron_AudioStream stream) {
    RL_TRY(AudioStream, audiostream, rl, &stream);
    return (bool)(IsAudioStreamValid(rl) != 0);
}

void Iron_audiostream_unload(struct Iron_AudioStream stream) {
    unload_audio(&stream, "AudioStream", "AudioStream.unload");
}

void Iron_audiostream_update(struct Iron_AudioStream stream,
                              Iron_List_float data,
                              int32_t frame_count) {
    /* 2nd live ABI-FLOAT32 INPUT consumer after sound.update (Plan 68-03).
     * frame_count is the number of FRAMES (interleaved for multi-channel). */
    RL_USE(AudioStream, audiostream, rl, &stream, "AudioStream.update");
    /* raylib reads frame_count frames of channels*(sampleSize/8) bytes
     * from the list, which holds four bytes an item: the count is held to
     * what the list has (#1944). */
    uint64_t frame_bytes = (uint64_t)rl.channels * (rl.sampleSize / 8);
    if (!rl.buffer || frame_count < 0 || frame_bytes == 0) return;
    static const float no_data[1] = {0};
    uint64_t have = data.items && data.count > 0 ? (uint64_t)data.count * 4 / frame_bytes : 0;
    int frames = (uint64_t)frame_count > have ? (int)have : (int)frame_count;
    UpdateAudioStream(rl, data.items ? (const void *)data.items : (const void *)no_data, frames);
}

bool Iron_audiostream_is_processed(struct Iron_AudioStream stream) {
    RL_USE(AudioStream, audiostream, rl, &stream, "AudioStream.is_processed");
    return (bool)(IsAudioStreamProcessed(rl) != 0);
}

void Iron_audiostream_play(struct Iron_AudioStream stream) {
    RL_USE(AudioStream, audiostream, rl, &stream, "AudioStream.play");
    PlayAudioStream(rl);
}

void Iron_audiostream_pause(struct Iron_AudioStream stream) {
    RL_USE(AudioStream, audiostream, rl, &stream, "AudioStream.pause");
    PauseAudioStream(rl);
}

void Iron_audiostream_resume(struct Iron_AudioStream stream) {
    RL_USE(AudioStream, audiostream, rl, &stream, "AudioStream.resume");
    ResumeAudioStream(rl);
}

bool Iron_audiostream_is_playing(struct Iron_AudioStream stream) {
    RL_USE(AudioStream, audiostream, rl, &stream, "AudioStream.is_playing");
    return (bool)(IsAudioStreamPlaying(rl) != 0);
}

void Iron_audiostream_stop(struct Iron_AudioStream stream) {
    RL_USE(AudioStream, audiostream, rl, &stream, "AudioStream.stop");
    StopAudioStream(rl);
}

void Iron_audiostream_set_volume(struct Iron_AudioStream stream, float volume) {
    RL_USE(AudioStream, audiostream, rl, &stream, "AudioStream.set_volume");
    SetAudioStreamVolume(rl, volume);
}

void Iron_audiostream_set_pitch(struct Iron_AudioStream stream, float pitch) {
    RL_USE(AudioStream, audiostream, rl, &stream, "AudioStream.set_pitch");
    SetAudioStreamPitch(rl, pitch);
}

void Iron_audiostream_set_pan(struct Iron_AudioStream stream, float pan) {
    RL_USE(AudioStream, audiostream, rl, &stream, "AudioStream.set_pan");
    SetAudioStreamPan(rl, pan);
}

void Iron_audiostream_set_buffer_size_default(struct Iron_AudioStream self, int32_t size) {
    (void)self;
    /* The next stream's buffer is 2*size frames, sized in 32 bits; a
     * negative or very large size gives a buffer smaller than what is
     * written to it, or none. Such a size is not taken (#1944). 0 is
     * raylib's own default. */
    if (size < 0 || size > (1 << 20)) return;
    SetAudioStreamBufferSizeDefault((int)size);
}

void Iron_audiostream_set_callback(struct Iron_AudioStream stream, Iron_Closure cb) {
    RL_USE(AudioStream, audiostream, s, &stream, "AudioStream.set_callback");
    if (!s.buffer) return;  /* a stream that did not load has no processors */
    SetAudioStreamContextCallback(s, audio_closure_code(cb), audio_closure_share(cb), audio_closure_release);
}

void Iron_audiostream_attach_processor(struct Iron_AudioStream stream, Iron_Closure cb) {
    RL_USE(AudioStream, audiostream, s, &stream, "AudioStream.attach_processor");
    if (!s.buffer) return;  /* a stream that did not load has no processors */
    AttachAudioContextProcessor(&s, audio_closure_code(cb), audio_closure_share(cb), audio_closure_release);
}

void Iron_audiostream_detach_processor(struct Iron_AudioStream stream) {
    RL_USE(AudioStream, audiostream, s, &stream, "AudioStream.detach_processor");
    if (!s.buffer) return;
    DetachAudioStreamProcessor(s, NULL);  /* every one attached by the program */
}

void Iron_audio_attach_mixed_processor(Iron_Closure cb) {
    AttachAudioContextProcessor(NULL, audio_closure_code(cb), audio_closure_share(cb), audio_closure_release);
}

void Iron_audio_detach_mixed_processor(void) {
    DetachAudioMixedProcessor(NULL);
}

/* ── 3D Drawing (Phase 69) ────────────────────────────────────────── */

/* DRAW3D-01: 3D draw-mode stack — raylib.h:1032-1033.
 * Parallels Phase 63's Iron_draw_begin_mode_2d at line 595. Note that
 * raylib's `Camera3D camera` parameter uses the typedef Camera3D;
 * no relation to the Iron `Camera` type (which is 2D, 16 B). */
void Iron_draw_begin_mode_3d(struct Iron_Camera3D camera) {
    IRON_RL_NEED_WINDOW("Draw.begin_mode_3d");
    Camera3D rl;
    memcpy(&rl, &camera, sizeof(Camera3D));
    BeginMode3D(rl);
}

void Iron_draw_end_mode_3d(void) { IRON_RL_NEED_WINDOW("Draw.end_mode_3d"); EndMode3D(); }

/* DRAW3D-02: Camera3D update — raylib.h:1233-1234.
 * Mutating-return-by-value template (Phase 66-03 Iron_image_crop at
 * iron_raylib.c:3121-3130; Phase 68-02 Iron_wave_crop at line 4719-4729).
 * raylib's `Camera *camera` is a `Camera3D *` at runtime (typedef
 * alias at raylib.h:334). Iron's val-declared Camera3D fields are
 * immutable, so the shim copies into a local, raylib mutates, then
 * we memcpy back out.
 *
 * CAMERA_CUSTOM (mode == 0) is a no-op in raylib's UpdateCamera
 * (documented in rcamera.c); returned Camera3D is bit-identical to
 * the input. Users in .custom mode should mutate Camera3D fields
 * directly via val re-binding and skip this call. */
struct Iron_Camera3D Iron_camera3d_update(struct Iron_Camera3D camera, int32_t mode) {
    Camera3D local;
    memcpy(&local, &camera, sizeof(Camera3D));
    UpdateCamera(&local, (int)mode);
    struct Iron_Camera3D out;
    memcpy(&out, &local, sizeof(struct Iron_Camera3D));
    return out;
}

struct Iron_Camera3D Iron_camera3d_update_pro(struct Iron_Camera3D camera,
                                               struct Iron_Vector3 movement,
                                               struct Iron_Vector3 rotation,
                                               float zoom) {
    Camera3D local;
    Vector3  m, r;
    memcpy(&local, &camera,   sizeof(Camera3D));
    memcpy(&m,     &movement, sizeof(Vector3));
    memcpy(&r,     &rotation, sizeof(Vector3));
    UpdateCameraPro(&local, m, r, zoom);
    struct Iron_Camera3D out;
    memcpy(&out, &local, sizeof(struct Iron_Camera3D));
    return out;
}

/* DRAW3D-03: Screen↔world + view matrix — raylib.h:1063-1070.
 * First Ray-by-value RETURN shim in Phase 69 (24 B). First Matrix-64B
 * return outside the raymath section (reuses Phase 65-03 template —
 * Iron_matrix_look_at at line 2360-2369). raylib's Camera typedef is
 * Camera3D at runtime; the local raylib-typed variable uses the full
 * Camera3D name for clarity per Pitfall 1. */

struct Iron_Ray Iron_camera3d_screen_to_world_ray(struct Iron_Camera3D camera,
                                                   struct Iron_Vector2 position) {
    Camera3D cam;
    Vector2  p;
    memcpy(&cam, &camera,   sizeof(Camera3D));
    memcpy(&p,   &position, sizeof(Vector2));
    Ray r = GetScreenToWorldRay(p, cam);
    struct Iron_Ray out;
    memcpy(&out, &r, sizeof(Ray));
    return out;
}

struct Iron_Ray Iron_camera3d_screen_to_world_ray_ex(struct Iron_Camera3D camera,
                                                      struct Iron_Vector2 position,
                                                      int32_t width, int32_t height) {
    Camera3D cam;
    Vector2  p;
    memcpy(&cam, &camera,   sizeof(Camera3D));
    memcpy(&p,   &position, sizeof(Vector2));
    Ray r = GetScreenToWorldRayEx(p, cam, (int)width, (int)height);
    struct Iron_Ray out;
    memcpy(&out, &r, sizeof(Ray));
    return out;
}

struct Iron_Vector2 Iron_camera3d_world_to_screen(struct Iron_Camera3D camera,
                                                   struct Iron_Vector3 position) {
    Camera3D cam;
    Vector3  p;
    memcpy(&cam, &camera,   sizeof(Camera3D));
    memcpy(&p,   &position, sizeof(Vector3));
    Vector2 r = GetWorldToScreen(p, cam);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_camera3d_world_to_screen_ex(struct Iron_Camera3D camera,
                                                      struct Iron_Vector3 position,
                                                      int32_t width, int32_t height) {
    Camera3D cam;
    Vector3  p;
    memcpy(&cam, &camera,   sizeof(Camera3D));
    memcpy(&p,   &position, sizeof(Vector3));
    Vector2 r = GetWorldToScreenEx(p, cam, (int)width, (int)height);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

/* The 2D camera: raylib.h GetWorldToScreen2D, GetScreenToWorld2D and
 * GetCameraMatrix2D. Arithmetic on the camera only. */
struct Iron_Vector2 Iron_camera_world_to_screen(struct Iron_Camera camera,
                                                 struct Iron_Vector2 position) {
    Camera2D cam;
    Vector2  p;
    memcpy(&cam, &camera,   sizeof(Camera2D));
    memcpy(&p,   &position, sizeof(Vector2));
    Vector2 r = GetWorldToScreen2D(p, cam);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Vector2 Iron_camera_screen_to_world(struct Iron_Camera camera,
                                                 struct Iron_Vector2 position) {
    Camera2D cam;
    Vector2  p;
    memcpy(&cam, &camera,   sizeof(Camera2D));
    memcpy(&p,   &position, sizeof(Vector2));
    Vector2 r = GetScreenToWorld2D(p, cam);
    struct Iron_Vector2 out;
    memcpy(&out, &r, sizeof(Vector2));
    return out;
}

struct Iron_Matrix Iron_camera_matrix(struct Iron_Camera camera) {
    Camera2D cam;
    memcpy(&cam, &camera, sizeof(Camera2D));
    Matrix r = GetCameraMatrix2D(cam);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

struct Iron_Matrix Iron_camera3d_matrix(struct Iron_Camera3D camera) {
    Camera3D cam;
    memcpy(&cam, &camera, sizeof(Camera3D));
    Matrix r = GetCameraMatrix(cam);
    struct Iron_Matrix out;
    memcpy(&out, &r, sizeof(Matrix));
    return out;
}

/* DRAW3D-04 batch 1: line / point / circle / triangle / triangle-strip
 * / cube (4 variants) / sphere (3 variants) — raylib.h:1526-1537.
 *
 * Every shim is a direct variant of Phase 63 Template F (Vector-in +
 * Color). The [Vector3] array shim for triangle_strip_3d reuses the
 * Phase 63-04 Branch B pattern (iron_raylib.c:941-951) with
 * element-type substitution Vector2 -> Vector3. The Iron_List_Iron_Vector3
 * typedef lives in iron_raylib.h under the IRON_LIST_IRON_VECTOR3_STRUCT_
 * DEFINED guard (mirrors the Vector2 precedent at iron_raylib.h:604-611).
 *
 * Pitfall 3: radius / width / height / length / rotation_angle arrive
 * as `float` from ironc (emit_type_to_c lowers Float32 -> "float").
 * Pitfall 5: rings / slices / sides arrive as int32_t; cast to raylib's
 * `int` at the FFI boundary.
 */

void Iron_draw_line_3d(struct Iron_Vector3 start, struct Iron_Vector3 end,
                       struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.line_3d");
    Vector3 s, e;
    Color c;
    memcpy(&s, &start, sizeof(Vector3));
    memcpy(&e, &end,   sizeof(Vector3));
    memcpy(&c, &color, sizeof(Color));
    DrawLine3D(s, e, c);
}

void Iron_draw_point_3d(struct Iron_Vector3 position, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.point_3d");
    Vector3 p;
    Color   c;
    memcpy(&p, &position, sizeof(Vector3));
    memcpy(&c, &color,    sizeof(Color));
    DrawPoint3D(p, c);
}

void Iron_draw_circle_3d(struct Iron_Vector3 center, float radius,
                         struct Iron_Vector3 rotation_axis, float rotation_angle,
                         struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.circle_3d");
    Vector3 ctr, ax;
    Color   c;
    memcpy(&ctr, &center,        sizeof(Vector3));
    memcpy(&ax,  &rotation_axis, sizeof(Vector3));
    memcpy(&c,   &color,         sizeof(Color));
    DrawCircle3D(ctr, radius, ax, rotation_angle, c);
}

void Iron_draw_triangle_3d(struct Iron_Vector3 v1, struct Iron_Vector3 v2,
                           struct Iron_Vector3 v3, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.triangle_3d");
    Vector3 a, b, d;
    Color   c;
    memcpy(&a, &v1,    sizeof(Vector3));
    memcpy(&b, &v2,    sizeof(Vector3));
    memcpy(&d, &v3,    sizeof(Vector3));
    memcpy(&c, &color, sizeof(Color));
    DrawTriangle3D(a, b, d, c);
}

/* First [Vector3] array input across the FFI. Iron_List_Iron_Vector3 is
 * defined in iron_raylib.h above the DRAW3D-04 prototypes, under the
 * IRON_LIST_IRON_VECTOR3_STRUCT_DEFINED guard. Vector3 layout is pinned
 * byte-identical by Phase 60-02 _Static_assert grid, so the reinterpret
 * of points.items to `const Vector3 *` is safe. */
void Iron_draw_triangle_strip_3d(Iron_List_Iron_Vector3 points,
                                 int32_t count, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.triangle_strip_3d");
    Color c;
    memcpy(&c, &color, sizeof(Color));
    DrawTriangleStrip3D((const Vector3 *)points.items,
                        iron_rl_count_in_list(points.count, count), c);
}

void Iron_draw_cube(struct Iron_Vector3 position, float width, float height,
                    float length, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.cube");
    Vector3 p;
    Color   c;
    memcpy(&p, &position, sizeof(Vector3));
    memcpy(&c, &color,    sizeof(Color));
    DrawCube(p, width, height, length, c);
}

void Iron_draw_cube_v(struct Iron_Vector3 position, struct Iron_Vector3 size,
                      struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.cube_v");
    Vector3 p, s;
    Color   c;
    memcpy(&p, &position, sizeof(Vector3));
    memcpy(&s, &size,     sizeof(Vector3));
    memcpy(&c, &color,    sizeof(Color));
    DrawCubeV(p, s, c);
}

void Iron_draw_cube_wires(struct Iron_Vector3 position, float width, float height,
                          float length, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.cube_wires");
    Vector3 p;
    Color   c;
    memcpy(&p, &position, sizeof(Vector3));
    memcpy(&c, &color,    sizeof(Color));
    DrawCubeWires(p, width, height, length, c);
}

void Iron_draw_cube_wires_v(struct Iron_Vector3 position, struct Iron_Vector3 size,
                            struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.cube_wires_v");
    Vector3 p, s;
    Color   c;
    memcpy(&p, &position, sizeof(Vector3));
    memcpy(&s, &size,     sizeof(Vector3));
    memcpy(&c, &color,    sizeof(Color));
    DrawCubeWiresV(p, s, c);
}

void Iron_draw_sphere(struct Iron_Vector3 center, float radius,
                      struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.sphere");
    Vector3 ctr;
    Color   c;
    memcpy(&ctr, &center, sizeof(Vector3));
    memcpy(&c,   &color,  sizeof(Color));
    DrawSphere(ctr, radius, c);
}

void Iron_draw_sphere_ex(struct Iron_Vector3 center, float radius,
                         int32_t rings, int32_t slices, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.sphere_ex");
    Vector3 ctr;
    Color   c;
    memcpy(&ctr, &center, sizeof(Vector3));
    memcpy(&c,   &color,  sizeof(Color));
    DrawSphereEx(ctr, radius, (int)rings, (int)slices, c);
}

void Iron_draw_sphere_wires(struct Iron_Vector3 center, float radius,
                            int32_t rings, int32_t slices, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.sphere_wires");
    Vector3 ctr;
    Color   c;
    memcpy(&ctr, &center, sizeof(Vector3));
    memcpy(&c,   &color,  sizeof(Color));
    DrawSphereWires(ctr, radius, (int)rings, (int)slices, c);
}

/* DRAW3D-04 batch 2: cylinder (4 variants) / capsule (2 variants) /
 * plane / ray / grid — raylib.h:1538-1546. Closes DRAW3D-04 at 21/21.
 *
 * Pitfall 4 (Draw.plane): size param is Vector2 (XZ extent), not
 * Vector3. Shim uses Iron_Vector2 explicitly.
 * Pitfall 6 (Draw.grid): no Color parameter. raylib draws grid in its
 * internal gray.
 * First Ray-by-value INPUT across the FFI (Iron_draw_ray). 24 B
 * struct, pinned layout from Phase 60-05. */

void Iron_draw_cylinder(struct Iron_Vector3 position, float radius_top,
                        float radius_bottom, float height, int32_t slices,
                        struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.cylinder");
    Vector3 p;
    Color   c;
    memcpy(&p, &position, sizeof(Vector3));
    memcpy(&c, &color,    sizeof(Color));
    DrawCylinder(p, radius_top, radius_bottom, height, (int)slices, c);
}

void Iron_draw_cylinder_ex(struct Iron_Vector3 start, struct Iron_Vector3 end,
                           float start_radius, float end_radius, int32_t sides,
                           struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.cylinder_ex");
    Vector3 s, e;
    Color   c;
    memcpy(&s, &start, sizeof(Vector3));
    memcpy(&e, &end,   sizeof(Vector3));
    memcpy(&c, &color, sizeof(Color));
    DrawCylinderEx(s, e, start_radius, end_radius, (int)sides, c);
}

void Iron_draw_cylinder_wires(struct Iron_Vector3 position, float radius_top,
                              float radius_bottom, float height, int32_t slices,
                              struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.cylinder_wires");
    Vector3 p;
    Color   c;
    memcpy(&p, &position, sizeof(Vector3));
    memcpy(&c, &color,    sizeof(Color));
    DrawCylinderWires(p, radius_top, radius_bottom, height, (int)slices, c);
}

void Iron_draw_cylinder_wires_ex(struct Iron_Vector3 start, struct Iron_Vector3 end,
                                 float start_radius, float end_radius, int32_t sides,
                                 struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.cylinder_wires_ex");
    Vector3 s, e;
    Color   c;
    memcpy(&s, &start, sizeof(Vector3));
    memcpy(&e, &end,   sizeof(Vector3));
    memcpy(&c, &color, sizeof(Color));
    DrawCylinderWiresEx(s, e, start_radius, end_radius, (int)sides, c);
}

void Iron_draw_capsule(struct Iron_Vector3 start, struct Iron_Vector3 end,
                       float radius, int32_t slices, int32_t rings,
                       struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.capsule");
    Vector3 s, e;
    Color   c;
    memcpy(&s, &start, sizeof(Vector3));
    memcpy(&e, &end,   sizeof(Vector3));
    memcpy(&c, &color, sizeof(Color));
    DrawCapsule(s, e, radius, (int)slices, (int)rings, c);
}

void Iron_draw_capsule_wires(struct Iron_Vector3 start, struct Iron_Vector3 end,
                             float radius, int32_t slices, int32_t rings,
                             struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.capsule_wires");
    Vector3 s, e;
    Color   c;
    memcpy(&s, &start, sizeof(Vector3));
    memcpy(&e, &end,   sizeof(Vector3));
    memcpy(&c, &color, sizeof(Color));
    DrawCapsuleWires(s, e, radius, (int)slices, (int)rings, c);
}

/* Pitfall 4: Vector2 size (XZ extent). */
void Iron_draw_plane(struct Iron_Vector3 center, struct Iron_Vector2 size,
                     struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.plane");
    Vector3 ctr;
    Vector2 sz;
    Color   c;
    memcpy(&ctr, &center, sizeof(Vector3));
    memcpy(&sz,  &size,   sizeof(Vector2));
    memcpy(&c,   &color,  sizeof(Color));
    DrawPlane(ctr, sz, c);
}

/* First Ray-by-value INPUT across the FFI. */
void Iron_draw_ray(struct Iron_Ray ray, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.ray");
    Ray   rl;
    Color c;
    memcpy(&rl, &ray,   sizeof(Ray));
    memcpy(&c,  &color, sizeof(Color));
    DrawRay(rl, c);
}

/* Pitfall 6: no Color parameter. raylib draws grid in its internal gray. */
void Iron_draw_grid(int32_t slices, float spacing) {
    IRON_RL_NEED_WINDOW("Draw.grid");
    DrawGrid((int)slices, spacing);
}

/* ── Models (Phase 70) ────────────────────────────────────────────── */

/* Phase 70 binds rmodels.c: Model / Mesh / Material / ModelAnimation +
 * billboard + bounding-box draws. All struct sizes under the Phase 64-02
 * 120 B validated ceiling. Material = 40 B, BoundingBox = 24 B; Model,
 * Mesh and ModelAnimation sizes were re-shuffled by raylib 6 — exact
 * sizes are pinned by the _Static_assert grid in iron_raylib_layout.c
 * rather than hard-coded here.
 *
 * Templates used (all proven in Phase 63-69):
 *   B — struct-in (memcpy-in)
 *   E — scalar + Color
 *   F — Vector3 + Color
 *   G — struct-by-value RETURN (Phase 65-03 validated 64 B; Plan 70-03
 *       probes 120 B direction)
 *   Mutating-return-by-value (Phase 66-03 / 68-02) — for raylib APIs
 *       that take Type* and mutate in place (mesh.upload, material.set_texture)
 *
 * Memory disciplined: each shim makes at most one `memcpy` per struct arg
 * plus one `memcpy` per struct return. Zero heap allocation in MODEL-01/02/03.
 */

/* MODEL-01: Model load / from_mesh / is_valid / unload — raylib.h:1553-1556 */

/* raylib 6 frees the skeleton in UnloadModel. Its animated-model loaders
 * also allocate these two independent runtime pose arrays. */
static void free_model(Model model) {
    RL_FREE(model.currentPose);
    RL_FREE(model.boneMatrices);
    UnloadModel(model);
}

struct Iron_Model Iron_model__load(Iron_String file_name) {
    IRON_RL_NEED_WINDOW("Model.load");
    const char *file = iron_string_cstr(&file_name);
    attempt();
    if (!IsFileExtension(file, ".obj;.iqm;.gltf;.glb;.vox;.m3d")) {
        if (can_read(file)) fail_unsupported(file, extension_of(file));
        else fail_file();
        return (struct Iron_Model){0};
    }
    Model model = LoadModel(file);
    /* The software renderer keeps no buffers, which IsModelValid looks for. */
    if (model.meshCount > 0 && (IsModelValid(model) || rlGetVersion() == RL_OPENGL_SOFTWARE)) {
        succeed();
        return hold_model(model);
    }
    if (model.meshCount > 0 && !failure.file) fail(FAILED_GPU, failure.heard ? heard() : "a mesh could not be uploaded");
    else fail_load(file, extension_of(file));
    /* raylib gives a model without meshes a material. */
    free_model(model);
    return (struct Iron_Model){0};
}

struct Iron_Model Iron_model_from_mesh(struct Iron_Model self, const struct Iron_Mesh *mesh) {
    IRON_RL_NEED_WINDOW("Model.from_mesh");
    (void)self;
    RL_USE(Mesh, mesh, rm, mesh, "Model.from_mesh");
    Model rl = LoadModelFromMesh(rm);
    /* The mesh is now the model's, and is freed with it: one number. */
    return mesh->_held ? iron_model(rl, mesh->_held) : hold_model(rl);
}

bool Iron_model_is_valid(struct Iron_Model model) {
    RL_TRY(Model, model, rm, &model);
    return (bool)(IsModelValid(rm) != 0);
}

void Iron_model_unload(struct Iron_Model model) {
    RL_TAKE(Model, model, rm, &model, "Model.unload");
    free_model(rm);
}

/* MODEL-02: Bounding box — raylib.h:1557 */

struct Iron_BoundingBox Iron_model_bounding_box(struct Iron_Model model) {
    RL_USE(Model, model, rm, &model, "Model.bounding_box");
    BoundingBox rl = GetModelBoundingBox(rm);
    struct Iron_BoundingBox out;
    memcpy(&out, &rl, sizeof(struct Iron_BoundingBox));
    return out;
}

/* MODEL-03: Draw variants (6) — raylib.h:1560-1565 */

void Iron_model_draw(struct Iron_Model model, struct Iron_Vector3 position,
                     float scale, struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Model.draw");
    Vector3 pos;
    Color   c;
    RL_USE(Model, model, rm, &model, "Model.draw");
    memcpy(&pos, &position, sizeof(Vector3));
    memcpy(&c,   &tint,     sizeof(Color));
    DrawModel(rm, pos, scale, c);
}

void Iron_model_draw_ex(struct Iron_Model model, struct Iron_Vector3 position,
                        struct Iron_Vector3 rotation_axis, float rotation_angle,
                        struct Iron_Vector3 scale, struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Model.draw_ex");
    Vector3 pos, ax, sc;
    Color   c;
    RL_USE(Model, model, rm, &model, "Model.draw_ex");
    memcpy(&pos, &position,      sizeof(Vector3));
    memcpy(&ax,  &rotation_axis, sizeof(Vector3));
    memcpy(&sc,  &scale,         sizeof(Vector3));
    memcpy(&c,   &tint,          sizeof(Color));
    DrawModelEx(rm, pos, ax, rotation_angle, sc, c);
}

void Iron_model_draw_wires(struct Iron_Model model, struct Iron_Vector3 position,
                           float scale, struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Model.draw_wires");
    Vector3 pos;
    Color   c;
    RL_USE(Model, model, rm, &model, "Model.draw_wires");
    memcpy(&pos, &position, sizeof(Vector3));
    memcpy(&c,   &tint,     sizeof(Color));
    DrawModelWires(rm, pos, scale, c);
}

void Iron_model_draw_wires_ex(struct Iron_Model model, struct Iron_Vector3 position,
                              struct Iron_Vector3 rotation_axis, float rotation_angle,
                              struct Iron_Vector3 scale, struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Model.draw_wires_ex");
    Vector3 pos, ax, sc;
    Color   c;
    RL_USE(Model, model, rm, &model, "Model.draw_wires_ex");
    memcpy(&pos, &position,      sizeof(Vector3));
    memcpy(&ax,  &rotation_axis, sizeof(Vector3));
    memcpy(&sc,  &scale,         sizeof(Vector3));
    memcpy(&c,   &tint,          sizeof(Color));
    DrawModelWiresEx(rm, pos, ax, rotation_angle, sc, c);
}

/* MODEL-04: Mesh operations (7) — raylib.h:1572-1580
 *
 * Iron_mesh_upload / Iron_mesh_gen_tangents use mutating-return-by-value
 * (Phase 66-03 template) since raylib's UploadMesh / GenMeshTangents take
 * Mesh* and mutate in place. Iron val-fields are immutable; users rebind
 * via `var mesh = Mesh.cube(...); mesh = mesh.upload(true)` or
 * `val uploaded = Mesh.upload(mesh, true)`.
 *
 * Iron_mesh_update_buffer forwards Iron_List_uint8_t.items as (const void *)
 * — ABI-UINT8 closed Phase 68-01.
 */

struct Iron_Mesh Iron_mesh_upload(struct Iron_Mesh mesh, bool dynamic) {
    IRON_RL_NEED_WINDOW("Mesh.upload");
    RL_USE(Mesh, mesh, local, &mesh, "Mesh.upload");
    UploadMesh(&local, dynamic);
    return iron_mesh(local, HELD_Mesh(&mesh));
}

void Iron_mesh_update_buffer(struct Iron_Mesh mesh, int32_t index,
                             Iron_List_uint8_t data, int32_t data_size,
                             int32_t offset) {
    IRON_RL_NEED_WINDOW("Mesh.update_buffer");
    RL_USE(Mesh, mesh, rm, &mesh, "Mesh.update_buffer");
    /* UpdateMeshBuffer indexes the mesh's table of vertex buffers
     * (MAX_MESH_VERTEX_BUFFERS, 7) with `index` and has OpenGL read
     * data_size bytes of the list (#1944). A mesh that was not uploaded
     * has no table. */
    in_range("Mesh.update_buffer", "index", index, 0, 6);
    in_range("Mesh.update_buffer", "offset", offset, 0, INT32_MAX);
    int size = iron_rl_bytes_in_list(data.count, data_size);
    if (!rm.vboId || size <= 0) return;
    UpdateMeshBuffer(rm, (int)index, (const void *)data.items, size, (int)offset);
}

void Iron_mesh_unload(struct Iron_Mesh mesh) {
    RL_TAKE(Mesh, mesh, rm, &mesh, "Mesh.unload");
    UnloadMesh(rm);
}

bool Iron_mesh__export(struct Iron_Mesh mesh, Iron_String file_name) {
    RL_USE(Mesh, mesh, rm, &mesh, "Mesh.export");
    const char *file = iron_string_cstr(&file_name);
    attempt();
    if (rm.vertexCount <= 0 || !rm.vertices) {
        fail(FAILED_EMPTY, NULL);
        return false;
    }
    if (!IsFileExtension(file, ".obj")) {
        fail_unsupported(file, extension_of(file));
        return false;
    }
    return end_write(ExportMesh(rm, file), file);
}

static void code_floats(Iron_SBRT *out, const char *name, const char *attribute,
                        const float *values, size_t count) {
    if (!values || !count) return;
    code_printf(out, "static float %s_%s_DATA[%zu] = { ", name, attribute, count);
    for (size_t i = 0; i < count; i++) {
        code_printf(out, "%.3ff", values[i]);
        if (i + 1 < count) code_printf(out, i%20 == 0 ? ",\n" : ", ");
    }
    code_printf(out, " };\n\n");
}

bool Iron_mesh__export_as_code(struct Iron_Mesh mesh, Iron_String file_name) {
    RL_USE(Mesh, mesh, rm, &mesh, "Mesh.export_as_code");
    attempt();
    if (rm.vertexCount <= 0 || rm.triangleCount < 0 || !rm.vertices ||
        (uint64_t)rm.vertexCount > SIZE_MAX / 4 || (uint64_t)rm.triangleCount > SIZE_MAX / 3) {
        fail(FAILED_EMPTY, NULL);
        return false;
    }
    const char *file = iron_string_cstr(&file_name);
    size_t vertices = (size_t)rm.vertexCount, indices = (size_t)rm.triangleCount * 3;
    char name[256];
    Iron_SBRT out = {0};
    code_header(&out, file, name, "MeshAsCode exporter v1.0 - Mesh vertex data exported as arrays",
                "2023", false, false);
    code_printf(&out, "// Mesh basic information\n#define %s_VERTEX_COUNT    %i\n", name, rm.vertexCount);
    code_printf(&out, "#define %s_TRIANGLE_COUNT   %i\n\n", name, rm.triangleCount);
    code_floats(&out, name, "VERTEX", rm.vertices, vertices*3);
    code_floats(&out, name, "TEXCOORD", rm.texcoords, vertices*2);
    code_floats(&out, name, "TEXCOORD2", rm.texcoords2, vertices*2);
    code_floats(&out, name, "NORMAL", rm.normals, vertices*3);
    code_floats(&out, name, "TANGENT", rm.tangents, vertices*4);
    if (rm.colors && vertices) {
        code_printf(&out, "static unsigned char %s_COLOR_DATA[%zu] = { ", name, vertices*4);
        code_bytes(&out, rm.colors, vertices*4, false);
        code_printf(&out, "\n");
    }
    if (rm.indices && indices) {
        code_printf(&out, "static unsigned short %s_INDEX_DATA[%zu] = { ", name, indices);
        for (size_t i = 0; i < indices; i++) {
            code_printf(&out, "%i", (int)rm.indices[i]);
            if (i + 1 < indices) code_printf(&out, i%20 == 0 ? ",\n" : ", ");
        }
        code_printf(&out, " };\n");
    }
    return code_save(&out, file);
}

struct Iron_BoundingBox Iron_mesh_bounding_box(struct Iron_Mesh mesh) {
    RL_USE(Mesh, mesh, rm, &mesh, "Mesh.bounding_box");
    BoundingBox rl = GetMeshBoundingBox(rm);
    struct Iron_BoundingBox out;
    memcpy(&out, &rl, sizeof(struct Iron_BoundingBox));
    return out;
}

struct Iron_Mesh Iron_mesh_gen_tangents(struct Iron_Mesh mesh) {
    IRON_RL_NEED_WINDOW("Mesh.gen_tangents");
    /* raylib frees the tangents a mesh had when it makes new ones. */
    if (mesh._tangents && mesh._vertices && mesh._texcoords && mesh._normals) {
        RL_TAKE(Mesh, mesh, local, &mesh, "Mesh.gen_tangents");
        GenMeshTangents(&local);
        return hold_mesh(local);
    }
    RL_USE(Mesh, mesh, local, &mesh, "Mesh.gen_tangents");
    GenMeshTangents(&local);
    return iron_mesh(local, mesh._held);
}

/* MODEL-05: Mesh draw (2) — raylib.h:1575-1576
 *
 * Iron_mesh_draw — first simultaneous 120+40+64 = 224 B struct-by-value
 * input across the FFI. Each arg independently under 120 B ceiling; clang
 * evaluates per-struct, not cumulative. Phase 64-02 validated 120+64 B
 * double input (Iron_ray_hit_mesh); this adds Material (40 B) to the mix.
 *
 * Iron_mesh_draw_instanced — first [Matrix] list input via
 * Iron_List_Iron_Matrix (Scan B auto-emitted, verified by Plan 70-01).
 * Forward .items as (const Matrix *).
 */

void Iron_mesh_draw(struct Iron_Mesh mesh, const struct Iron_Material *material,
                    struct Iron_Matrix transform) {
    IRON_RL_NEED_WINDOW("Mesh.draw");
    Matrix   rt;
    RL_USE(Mesh, mesh, rm, &mesh, "Mesh.draw");
    RL_USE(Material, material, rmat, material, "Mesh.draw");
    need_material_textures(material, "Mesh.draw");
    memcpy(&rt,   &transform, sizeof(Matrix));
    DrawMesh(rm, rmat, rt);
}

void Iron_mesh_draw_instanced(struct Iron_Mesh mesh, const struct Iron_Material *material,
                              Iron_List_Iron_Matrix transforms, int32_t instances) {
    IRON_RL_NEED_WINDOW("Mesh.draw_instanced");
    RL_USE(Mesh, mesh, rm, &mesh, "Mesh.draw_instanced");
    RL_USE(Material, material, rmat, material, "Mesh.draw_instanced");
    need_material_textures(material, "Mesh.draw_instanced");
    /* One transform is read for each instance. */
    int count = iron_rl_count_in_list(transforms.count, instances);
    if (count <= 0) return;
    DrawMeshInstanced(rm, rmat, (const Matrix *)transforms.items, count);
}

/* MODEL-06: Mesh generation (Plan 70-03 Task 1 probe) — raylib.h:1585
 *
 * First 120 B struct-by-value RETURN in the Iron stdlib. Phase 64-02
 * validated 120 B ARG clean; Phase 65-03 validated 64 B RETURN clean.
 * clang -Wall -Wextra may fire -Wlarge-by-value-copy (default threshold
 * strictly > 64 B); if it does, refactor to hidden-out-param.
 * AAPCS64 / SysV both transparently use indirect return slots for large
 * structs at the ABI level — warning is about the source-level signature,
 * not the lowered ABI, so GREEN is the expected outcome.
 *
 * Template G: no memcpy-in (scalar args only); call raylib; memcpy-out
 * the Iron struct return.
 */

struct Iron_Mesh Iron_mesh_cube(struct Iron_Mesh self, float width, float height, float length) {
    IRON_RL_NEED_WINDOW("Mesh.cube");
    (void)self;
    Mesh rl = GenMeshCube(width, height, length);
    return hold_mesh(rl);
}

/* MODEL-06 remaining (10): poly / plane / sphere / hemi_sphere / cylinder
 * / cone / torus / knot / heightmap / cubicmap — raylib.h:1583-1593.
 * All return 120 B Mesh struct-by-value. Template G (confirmed by Task 1
 * probe). Heightmap + Cubicmap also take Image (40 B) + Vector3 (12 B)
 * by value — Template B composition. */

/* The mesh generators size their buffers from the counts they are given,
 * in int and without a check: a large count wraps to a small buffer the
 * loops then run past. raylib gives the empty mesh for a count too small
 * to make a shape (fewer than 3 sides, rings or slices); these shims give
 * it as well for a count too large (#1944). The limit is what the
 * generator can address: the parametric shapes and the plane index their
 * vertices with 16 bits. */
enum { iron_rl_mesh_points = 65536, iron_rl_mesh_slices = 4096, iron_rl_mesh_sides = 1 << 20 };

static bool iron_rl_mesh_grid(int32_t a, int32_t b, int32_t least) {
    return a >= least && b >= least &&
           ((int64_t)a + 1) * ((int64_t)b + 1) <= iron_rl_mesh_points;
}

struct Iron_Mesh Iron_mesh_poly(struct Iron_Mesh self, int32_t sides, float radius) {
    IRON_RL_NEED_WINDOW("Mesh.poly");
    (void)self;
    Mesh rl = { 0 };
    if (sides <= iron_rl_mesh_sides) rl = GenMeshPoly((int)sides, radius);
    return hold_mesh(rl);
}

struct Iron_Mesh Iron_mesh_plane(struct Iron_Mesh self, float width, float length, int32_t res_x, int32_t res_z) {
    IRON_RL_NEED_WINDOW("Mesh.plane");
    (void)self;
    Mesh rl = { 0 };
    if (iron_rl_mesh_grid(res_x, res_z, 1)) rl = GenMeshPlane(width, length, (int)res_x, (int)res_z);
    return hold_mesh(rl);
}

struct Iron_Mesh Iron_mesh_sphere(struct Iron_Mesh self, float radius, int32_t rings, int32_t slices) {
    IRON_RL_NEED_WINDOW("Mesh.sphere");
    (void)self;
    Mesh rl = { 0 };
    if (iron_rl_mesh_grid(rings, slices, 3)) rl = GenMeshSphere(radius, (int)rings, (int)slices);
    return hold_mesh(rl);
}

struct Iron_Mesh Iron_mesh_hemi_sphere(struct Iron_Mesh self, float radius, int32_t rings, int32_t slices) {
    IRON_RL_NEED_WINDOW("Mesh.hemi_sphere");
    (void)self;
    Mesh rl = { 0 };
    if (iron_rl_mesh_grid(rings, slices, 3)) rl = GenMeshHemiSphere(radius, (int)rings, (int)slices);
    return hold_mesh(rl);
}

struct Iron_Mesh Iron_mesh_cylinder(struct Iron_Mesh self, float radius, float height, int32_t slices) {
    IRON_RL_NEED_WINDOW("Mesh.cylinder");
    (void)self;
    Mesh rl = { 0 };
    if (slices <= iron_rl_mesh_slices) rl = GenMeshCylinder(radius, height, (int)slices);
    return hold_mesh(rl);
}

struct Iron_Mesh Iron_mesh_cone(struct Iron_Mesh self, float radius, float height, int32_t slices) {
    IRON_RL_NEED_WINDOW("Mesh.cone");
    (void)self;
    Mesh rl = { 0 };
    if (slices <= iron_rl_mesh_slices) rl = GenMeshCone(radius, height, (int)slices);
    return hold_mesh(rl);
}

struct Iron_Mesh Iron_mesh_torus(struct Iron_Mesh self, float radius, float size, int32_t rad_seg, int32_t sides) {
    IRON_RL_NEED_WINDOW("Mesh.torus");
    (void)self;
    Mesh rl = { 0 };
    if (iron_rl_mesh_grid(rad_seg, sides, 3)) rl = GenMeshTorus(radius, size, (int)rad_seg, (int)sides);
    return hold_mesh(rl);
}

struct Iron_Mesh Iron_mesh_knot(struct Iron_Mesh self, float radius, float size, int32_t rad_seg, int32_t sides) {
    IRON_RL_NEED_WINDOW("Mesh.knot");
    (void)self;
    Mesh rl = { 0 };
    if (iron_rl_mesh_grid(rad_seg, sides, 3)) rl = GenMeshKnot(radius, size, (int)rad_seg, (int)sides);
    return hold_mesh(rl);
}

struct Iron_Mesh Iron_mesh_heightmap(struct Iron_Mesh self, const struct Iron_Image *heightmap, struct Iron_Vector3 size) {
    IRON_RL_NEED_WINDOW("Mesh.heightmap");
    (void)self;
    Vector3 sz;
    RL_USE(Image, image, hm, heightmap, "Mesh.heightmap");
    memcpy(&sz, &size,      sizeof(Vector3));
    /* Two triangles for each square of four pixels, counted in int: an
     * image with a side below 2 has no square (raylib computes a negative
     * count for it), and the vertex index of a very large one leaves int. */
    Mesh rl = { 0 };
    if (iron_rl_image_pixels(heightmap, "Mesh.heightmap") && hm.width >= 2 && hm.height >= 2 &&
        ((int64_t)hm.width - 1) * ((int64_t)hm.height - 1) * 18 <= INT32_MAX) {
        rl = GenMeshHeightmap(hm, sz);
    }
    return hold_mesh(rl);
}

struct Iron_Mesh Iron_mesh_cubicmap(struct Iron_Mesh self, const struct Iron_Image *cubicmap, struct Iron_Vector3 cube_size) {
    IRON_RL_NEED_WINDOW("Mesh.cubicmap");
    (void)self;
    Vector3 sz;
    RL_USE(Image, image, cm, cubicmap, "Mesh.cubicmap");
    memcpy(&sz, &cube_size, sizeof(Vector3));
    /* Up to 12 triangles of three vertices of three floats a pixel,
     * counted in int. */
    Mesh rl = { 0 };
    if (iron_rl_image_pixels(cubicmap, "Mesh.cubicmap") &&
        (int64_t)cm.width * (int64_t)cm.height * 12 * 3 * 3 <= INT32_MAX) {
        rl = GenMeshCubicmap(cm, sz);
    }
    return hold_mesh(rl);
}

/* MODEL-07: Materials (6) — raylib.h:1596-1601
 *
 * Material = 40 B (CORRECTION vs CONTEXT.md's ~296 B estimate — verified
 * sizeof(Material) == 40 against raylib 6.0). Same memcpy template as Image.
 *
 * LoadMaterials returns raylib-allocated Material*; raylib does NOT expose
 * UnloadMaterials (Pitfall 10). Iron deep-copies into Iron_List_Iron_Material
 * + free()s the outer raylib buffer. Per-Material cleanup via UnloadMaterial.
 *
 * SetMaterialTexture / SetModelMeshMaterial mutate via Type*; Iron uses
 * mutating-return-by-value (Phase 66-03 template).
 */

Iron_List_Iron_Material Iron_material__load(Iron_String file_name) {
    IRON_RL_NEED_WINDOW("Material.load");
    const char *file = iron_string_cstr(&file_name);
    Iron_List_Iron_Material out = {0};
    int count = 0;
    attempt();
    /* The reader of .mtl files opens the file. */
    if (!can_read(file)) {
        fail_file();
        return out;
    }
    if (!IsFileExtension(file, ".mtl")) {
        fail_unsupported(file, extension_of(file));
        return out;
    }
    Material *raw = LoadMaterials(file, &count);
    if (count > 0 && raw) {
        out.items = calloc((size_t)count, sizeof(*out.items));
        if (!out.items) iron_oom_abort("Material.load");
        out.count = out.capacity = count;
        for (int i = 0; i < count; i++) out.items[i] = hold_material(raw[i]);
        succeed();
    } else if (failure.heard) {
        fail_with(FAILED_DECODE, file, heard(), NULL, 0);
    } else {
        succeed();  /* a file that is read and names no material */
    }
    /* Free ONLY the outer raylib wrapper array; Materials' interior _maps
     * pointers remain valid and released per-element via UnloadMaterial. */
    RL_FREE(raw);
    return out;
}

struct Iron_Material Iron_material_default(struct Iron_Material self) {
    IRON_RL_NEED_WINDOW("Material.default");
    (void)self;
    Material rl = LoadMaterialDefault();
    return hold_material(rl);
}

bool Iron_material_is_valid(struct Iron_Material material) {
    RL_TRY(Material, material, rm, &material);
    return (bool)(IsMaterialValid(rm) != 0);
}

void Iron_material_unload(struct Iron_Material material) {
    Material rm = rl_material(&material);
    end_material(material._held, rm.maps);
    leave_shader_mode(material._held);
    UnloadMaterial(rm);
}

struct Iron_Material Iron_material_set_texture(struct Iron_Material material,
                                               int32_t map_type,
                                               const struct Iron_Texture *texture) {
    RL_USE(Material, material, local, &material, "Material.set_texture");
    /* A material without maps (a Material that no loader made) and an index
     * outside raylib's MAX_MATERIAL_MAPS (12) have no slot to install into.
     * The call consumed the texture, so it is released here. */
    if (local.maps == NULL || map_type < 0 || map_type >= material_maps) {
        RL_TAKE(Texture, texture, tex, texture, "Material.set_texture");
        if (tex.id && tex.id != rlGetTextureIdDefault()) UnloadTexture(tex);
        return material;
    }
    RL_USE(Texture, texture, tex, texture, "Material.set_texture");
    /* The material owns an installed texture. Release the displaced owner
     * when replacing a map, preserving raylib's shared default texture. */
    Texture previous = local.maps[map_type].texture;
    bool displaced = replace_material_texture(material._held, map_type, texture->_held);
    if (displaced && previous.id && previous.id != tex.id && previous.id != rlGetTextureIdDefault())
        UnloadTexture(previous);
    SetMaterialTexture(&local, (int)map_type, tex);
    return iron_material(local, HELD_Material(&material));
}

struct Iron_Model Iron_model_set_mesh_material(struct Iron_Model model,
                                               int32_t mesh_id, int32_t material_id) {
    RL_USE(Model, model, local, &model, "Model.set_mesh_material");
    /* raylib checks the two ids against the counts and not against 0
     * (#1944), and only logs a warning. */
    in_range("Model.set_mesh_material", "mesh_id", mesh_id, 0, (int64_t)local.meshCount - 1);
    in_range("Model.set_mesh_material", "material_id", material_id, 0, (int64_t)local.materialCount - 1);
    if (local.meshMaterial) SetModelMeshMaterial(&local, (int)mesh_id, (int)material_id);
    return iron_model(local, HELD_Model(&model));
}

/* MODEL-08: Model animations — raylib.h:1640-1644 (raylib 6)
 *
 * LoadModelAnimations returns raylib-allocated ModelAnimation*; Iron deep-
 * copies the wrappers into Iron_List_Iron_ModelAnimation and free()s ONLY
 * the outer array. Interior _keyframePoses pointers stay live until
 * unload or unload_all releases the pose buffers.
 *
 * raylib 6 dropped the per-animation `bones` array (bones moved into
 * Model.skeleton) and renamed frameCount → keyframeCount, framePoses →
 * keyframePoses. The Iron mirror in iron_raylib.h follows the new shape.
 *
 * IsModelAnimationValid takes Model + ModelAnimation (Pitfall 11). Iron's
 * signature matches raylib: model.animation_valid(anim).
 */

Iron_List_Iron_ModelAnimation Iron_modelanimation__load(Iron_String file_name) {
    const char *file = iron_string_cstr(&file_name);
    Iron_List_Iron_ModelAnimation out = {0};
    int count = 0;
    attempt();
    if (!can_read(file)) {
        fail_file();
        return out;
    }
    if (!IsFileExtension(file, ".iqm;.m3d;.gltf;.glb")) {
        fail_unsupported(file, extension_of(file));
        return out;
    }
    ModelAnimation *raw = LoadModelAnimations(file, &count);
    if (count > 0 && raw) {
        out.items = calloc((size_t)count, sizeof(*out.items));
        if (!out.items) iron_oom_abort("ModelAnimation.load");
        out.count = out.capacity = count;
        for (int i = 0; i < count; i++) out.items[i] = hold_modelanimation(raw[i]);
        succeed();
    } else if (failure.file) {
        fail_file();
    } else if (failure.heard) {
        fail_with(FAILED_DECODE, file, heard(), NULL, 0);
    } else {
        succeed();  /* a model that is not animated */
    }
    /* Free ONLY the outer raylib wrapper array. Interior _keyframePoses
     * stay live for later unload_all() to reach via list.items. */
    RL_FREE(raw);
    return out;
}

bool Iron_model_animation_valid(struct Iron_Model model,
                                const struct Iron_ModelAnimation *anim) {
    RL_USE(Model, model, rm, &model, "Model.animation_valid");
    RL_USE(ModelAnimation, modelanimation, ra, anim, "Model.animation_valid");
    return (bool)(IsModelAnimationValid(rm, ra) != 0);
}

/* Whether raylib can pose `model` with `frame` of `anim`. It turns the
 * frame into an index of the animation's keyframes, wrapping one that is
 * too large and not one below 0, and reads one pose for each bone of the
 * model from a keyframe that has one for each bone of the animation
 * (#1944). A frame that is negative, not a number or beyond int, and an
 * animation made for another skeleton, leave the model as it is. */
static bool iron_rl_animation_frame(const Model *model, const ModelAnimation *anim, float frame) {
    if (!model->boneMatrices) return true;  /* raylib does nothing */
    return anim->keyframeCount > 0 && anim->keyframePoses && model->currentPose &&
           model->skeleton.bones && model->skeleton.bindPose &&
           anim->boneCount == model->skeleton.boneCount &&
           frame >= 0.0f && frame < 2147483520.0f;
}

void Iron_model_update_animation(struct Iron_Model model,
                                 const struct Iron_ModelAnimation *anim,
                                 float frame) {
    IRON_RL_NEED_WINDOW("Model.update_animation");
    RL_USE(Model, model, rm, &model, "Model.update_animation");
    RL_USE(ModelAnimation, modelanimation, ra, anim, "Model.update_animation");
    if (!iron_rl_animation_frame(&rm, &ra, frame)) return;
    UpdateModelAnimation(rm, ra, frame);
}

void Iron_model_update_animation_ex(struct Iron_Model model,
                                    const struct Iron_ModelAnimation *anim_a,
                                    float frame_a,
                                    const struct Iron_ModelAnimation *anim_b,
                                    float frame_b,
                                    float blend) {
    IRON_RL_NEED_WINDOW("Model.update_animation_ex");
    RL_USE(Model, model, rm, &model, "Model.update_animation_ex");
    RL_USE(ModelAnimation, modelanimation, ra, anim_a, "Model.update_animation_ex");
    RL_USE(ModelAnimation, modelanimation, rb, anim_b, "Model.update_animation_ex");
    if (!iron_rl_animation_frame(&rm, &ra, frame_a) ||
        !iron_rl_animation_frame(&rm, &rb, frame_b)) return;
    UpdateModelAnimationEx(rm, ra, frame_a, rb, frame_b, blend);
}

static void unload_animation(const struct Iron_ModelAnimation *anim, const char *call) {
    RL_TAKE(ModelAnimation, modelanimation, animation, anim, call);
    for (int i = 0; i < animation.keyframeCount; i++) RL_FREE(animation.keyframePoses[i]);
    RL_FREE(animation.keyframePoses);
}

void Iron_modelanimation_unload(struct Iron_ModelAnimation anim) {
    unload_animation(&anim, "ModelAnimation.unload");
}

void Iron_modelanimation_unload_all(struct Iron_ModelAnimation self, Iron_List_Iron_ModelAnimation anims) {
    (void)self;
    for (int64_t i = 0; i < anims.count; i++) unload_animation(&anims.items[i], "ModelAnimation.unload_all");
}

/* MODEL-09: Billboards (3) — raylib.h:1567-1569 */

void Iron_draw_billboard(struct Iron_Camera3D camera, const struct Iron_Texture *texture,
                         struct Iron_Vector3 position, float scale,
                         struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Draw.billboard");
    Camera  cam;
    Vector3 pos;
    Color   c;
    memcpy(&cam, &camera,   sizeof(Camera));
    RL_USE(Texture, texture, tex, texture, "Draw.billboard");
    memcpy(&pos, &position, sizeof(Vector3));
    memcpy(&c,   &tint,     sizeof(Color));
    DrawBillboard(cam, tex, pos, scale, c);
}

void Iron_draw_billboard_rec(struct Iron_Camera3D camera, const struct Iron_Texture *texture,
                             struct Iron_Rectangle source, struct Iron_Vector3 position,
                             struct Iron_Vector2 size, struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Draw.billboard_rec");
    Camera    cam;
    Rectangle src;
    Vector3   pos;
    Vector2   sz;
    Color     c;
    memcpy(&cam, &camera,   sizeof(Camera));
    RL_USE(Texture, texture, tex, texture, "Draw.billboard_rec");
    memcpy(&src, &source,   sizeof(Rectangle));
    memcpy(&pos, &position, sizeof(Vector3));
    memcpy(&sz,  &size,     sizeof(Vector2));
    memcpy(&c,   &tint,     sizeof(Color));
    DrawBillboardRec(cam, tex, src, pos, sz, c);
}

void Iron_draw_billboard_pro(struct Iron_Camera3D camera, const struct Iron_Texture *texture,
                             struct Iron_Rectangle source, struct Iron_Vector3 position,
                             struct Iron_Vector3 up, struct Iron_Vector2 size,
                             struct Iron_Vector2 origin, float rotation,
                             struct Iron_Color tint) {
    IRON_RL_NEED_WINDOW("Draw.billboard_pro");
    Camera    cam;
    Rectangle src;
    Vector3   pos, upv;
    Vector2   sz, org;
    Color     c;
    memcpy(&cam, &camera,   sizeof(Camera));
    RL_USE(Texture, texture, tex, texture, "Draw.billboard_pro");
    memcpy(&src, &source,   sizeof(Rectangle));
    memcpy(&pos, &position, sizeof(Vector3));
    memcpy(&upv, &up,       sizeof(Vector3));
    memcpy(&sz,  &size,     sizeof(Vector2));
    memcpy(&org, &origin,   sizeof(Vector2));
    memcpy(&c,   &tint,     sizeof(Color));
    DrawBillboardPro(cam, tex, src, pos, upv, sz, org, rotation, c);
}

/* MODEL-10: Bounding box draw (1) — raylib.h:1566 */

void Iron_draw_bounding_box(struct Iron_BoundingBox box, struct Iron_Color color) {
    IRON_RL_NEED_WINDOW("Draw.bounding_box");
    BoundingBox bb;
    Color       c;
    memcpy(&bb, &box,   sizeof(BoundingBox));
    memcpy(&c,  &color, sizeof(Color));
    DrawBoundingBox(bb, c);
}

/* ── Shaders (Phase 71) ───────────────────────────────────────────── */

/* SHADER-01: Load with empty-string → NULL fallback.
 * See rcore.c:1302-1303: LoadShader calls LoadFileText only if path != NULL.
 * Iron users pass "" to get raylib's default shader for that stage. */
/* raylib puts its default shader in the place of one that does not link, and
 * gives none for a stage that does not compile. The compiler's log comes last. */
static struct Iron_Shader loaded_shader(Shader shader) {
    bool vertex = heard_text("Failed to compile vertex shader code");
    bool fragment = heard_text("Failed to compile fragment shader code");
    bool link = heard_text("Failed to link shader program");
    if (!failure.file && !vertex && !fragment && !link && shader.id) {
        succeed();
        return hold_shader(shader);
    }
    if (failure.file) {
        fail_file();
    } else if (vertex || fragment) {
        /* The first stage that did not compile: its log ends where the next message starts. */
        const char *log = strstr(heard(), "Compile error: ");
        const char *next = log ? strstr(log, "\nSHADER: ") : NULL;
        size_t length = !log ? 0 : next ? (size_t)(next - log) : strlen(log);
        char *text = log ? copy_text(log + 15) : copy_text("the compiler gives no reason");
        if (next) text[length - 15] = '\0';
        fail_with(FAILED_COMPILE, NULL, text, vertex ? "vertex" : "fragment", 0);
        free(text);
    } else if (link) {
        const char *log = strstr(heard(), "Link error: ");
        const char *next = log ? strstr(log, "\nSHADER: ") : NULL;
        char *text = log ? copy_text(log + 12) : copy_text("the linker gives no reason");
        if (next) text[(size_t)(next - log) - 12] = '\0';
        fail(FAILED_LINK, text);
        free(text);
    } else {
        fail(FAILED_GPU, failure.heard ? heard() : "the shader could not be made");
    }
    if (shader.locs != rlGetShaderLocsDefault()) {
        if (shader.id != 0) UnloadShader(shader);
        else RL_FREE(shader.locs);
    }
    return (struct Iron_Shader){0};
}

struct Iron_Shader Iron_shader__load(Iron_String vs_path, Iron_String fs_path) {
    IRON_RL_NEED_WINDOW("Shader.load");
    const char *vs = iron_string_cstr(&vs_path);
    const char *fs = iron_string_cstr(&fs_path);
    attempt();
    char *vs_code = *vs ? LoadFileText(vs) : NULL;
    char *fs_code = *fs ? LoadFileText(fs) : NULL;
    const char *empty = *vs && !vs_code ? vs : *fs && !fs_code ? fs : NULL;
    if (empty) {
        if (failure.file) fail_file();
        else fail_with(FAILED_DECODE, empty, "the file is empty", NULL, 0);
        UnloadFileText(vs_code);
        UnloadFileText(fs_code);
        return (struct Iron_Shader){0};
    }
    Shader shader = LoadShaderFromMemory(vs_code, fs_code);
    UnloadFileText(vs_code);
    UnloadFileText(fs_code);
    return loaded_shader(shader);
}

/* SHADER-01: Same NULL-fallback convention for inline source code strings.
 * "vs_code" / "fs_code" are GLSL source text, NOT paths. */
struct Iron_Shader Iron_shader__load_from_memory(Iron_String vs_code, Iron_String fs_code) {
    IRON_RL_NEED_WINDOW("Shader.load_from_memory");
    const char *vs = iron_string_cstr(&vs_code);
    const char *fs = iron_string_cstr(&fs_code);
    attempt();
    return loaded_shader(LoadShaderFromMemory(*vs ? vs : NULL, *fs ? fs : NULL));
}

/* SHADER-01: Validity probe; bool-coerce per Phase 62/68 precedent. */
bool Iron_shader_is_valid(struct Iron_Shader shader) {
    RL_TRY(Shader, shader, rs, &shader);
    return (bool)(IsShaderValid(rs) != 0);
}

/* SHADER-01: Free GPU program + raylib-allocated locs array. */
void Iron_shader_unload(struct Iron_Shader shader) {
    RL_TAKE(Shader, shader, rs, &shader, "Shader.unload");
    leave_shader_mode(shader._held);
    /* A failed shader load still allocates locations. On a backend with
     * default id zero, UnloadShader would mistake it for the default. */
    if (rs.id == 0 && rlGetShaderIdDefault() == 0 && rs.locs != rlGetShaderLocsDefault())
        RL_FREE(rs.locs);
    else
        UnloadShader(rs);
}

/* SHADER-02: Resolve uniform location by name; nothing found if optimized out. */
int32_t Iron_shader__get_location(struct Iron_Shader shader, Iron_String uniform_name) {
    IRON_RL_NEED_WINDOW("Shader.get_location");
    RL_USE(Shader, shader, rs, &shader, "Shader.get_location");
    const char *name_c = iron_string_cstr(&uniform_name);
    int at = GetShaderLocation(rs, name_c);
    return found_int32(at >= 0, at);
}

/* SHADER-02: Resolve vertex attribute location by name; nothing found if missing. */
int32_t Iron_shader__get_location_attrib(struct Iron_Shader shader, Iron_String attrib_name) {
    IRON_RL_NEED_WINDOW("Shader.get_location_attrib");
    RL_USE(Shader, shader, rs, &shader, "Shader.get_location_attrib");
    const char *name_c = iron_string_cstr(&attrib_name);
    int at = GetShaderLocationAttrib(rs, name_c);
    return found_int32(at >= 0, at);
}

/* SHADER-02: Iron-side invented helper. raylib exposes no C-side setter;
 * users typically write `shader.locs[i] = loc` directly. Iron hides _locs
 * as opaque Int; this shim does the cast + indexed write in C.
 * Defensively no-op if _locs == NULL (shader never loaded, zeroed struct). */
void Iron_shader_set_location(struct Iron_Shader shader, int32_t index, int32_t loc) {
    RL_USE(Shader, shader, rs, &shader, "Shader.set_location");
    if (rs.locs == NULL) return;
    rs.locs[(int)index] = (int)loc;
}

/* SHADER-03: Scalar / vec uniform setter. `value.items` is already
 * uint8_t *; cast to const void * for raylib's opaque-payload API.
 * ABI-UINT8 pattern from Phase 68-01 (4th live consumer). */
/* Bytes of one value of a uniform type; 0 for a type raylib does not know.
 * OpenGL reads them from the pointer it is given and knows nothing of the
 * list (#1944). */
static int64_t uniform_bytes(int32_t data_type) {
    switch (data_type) {
    case SHADER_UNIFORM_FLOAT: case SHADER_UNIFORM_INT: case SHADER_UNIFORM_UINT:
    case SHADER_UNIFORM_SAMPLER2D: return 4;
    case SHADER_UNIFORM_VEC2: case SHADER_UNIFORM_IVEC2: case SHADER_UNIFORM_UIVEC2: return 8;
    case SHADER_UNIFORM_VEC3: case SHADER_UNIFORM_IVEC3: case SHADER_UNIFORM_UIVEC3: return 12;
    case SHADER_UNIFORM_VEC4: case SHADER_UNIFORM_IVEC4: case SHADER_UNIFORM_UIVEC4: return 16;
    default: return 0;
    }
}

void Iron_shader_set_value(struct Iron_Shader shader, int32_t loc,
                           Iron_List_uint8_t value, int32_t data_type) {
    IRON_RL_NEED_WINDOW("Shader.set_value");
    RL_USE(Shader, shader, rs, &shader, "Shader.set_value");
    int64_t need = uniform_bytes(data_type);
    if (need == 0) return;
    if (value.count < need) iron_panic_short_pixels("Shader.set_value", false, need, value.count);
    SetShaderValue(rs, (int)loc, (const void *)value.items, (int)data_type);
}

/* SHADER-03: Array variant — same payload form, explicit count. */
void Iron_shader_set_value_v(struct Iron_Shader shader, int32_t loc,
                             Iron_List_uint8_t values, int32_t data_type,
                             int32_t count) {
    IRON_RL_NEED_WINDOW("Shader.set_value_v");
    RL_USE(Shader, shader, rs, &shader, "Shader.set_value_v");
    int64_t each = uniform_bytes(data_type);
    if (each == 0 || !values.items) return;
    int have = iron_rl_count_in_list(values.count / each, count);
    if (have <= 0) return;
    SetShaderValueV(rs, (int)loc, (const void *)values.items, (int)data_type, have);
}

/* SHADER-03: Dedicated 64 B Matrix path (Template F — simultaneous
 * 16 B Shader + 64 B Matrix struct-by-value INPUT). */
void Iron_shader_set_value_matrix(struct Iron_Shader shader, int32_t loc,
                                  struct Iron_Matrix mat) {
    IRON_RL_NEED_WINDOW("Shader.set_value_matrix");
    Matrix rmat;
    RL_USE(Shader, shader, rs, &shader, "Shader.set_value_matrix");
    memcpy(&rmat, &mat,    sizeof(Matrix));
    SetShaderValueMatrix(rs, (int)loc, rmat);
}

/* SHADER-03: Dedicated 20 B Texture path (Template F — simultaneous
 * 16 B Shader + 20 B Texture struct-by-value INPUT). */
void Iron_shader_set_value_texture(struct Iron_Shader shader, int32_t loc,
                                   const struct Iron_Texture *tex) {
    IRON_RL_NEED_WINDOW("Shader.set_value_texture");
    RL_USE(Shader, shader, rs, &shader, "Shader.set_value_texture");
    RL_USE(Texture, texture, rtex, tex, "Shader.set_value_texture");
    SetShaderValueTexture(rs, (int)loc, rtex);
}

/* ══════════════════════════════════════════════════════════════════════
 * ── File I/O & Utils (Phase 72) ──────────────────────────────────────
 * FILE-01 probe — Iron_List_uint8_t RETURN (FIRST live consumer).
 * Pattern: Phase 67-03 Iron_text_load_codepoints — element type uint8_t,
 * raylib entry LoadFileData, Unload entry UnloadFileData.
 * Pitfall 1: dataSize is out-param — pass &size, read after call.
 * Pitfall 11: shim owns raylib buffer end-to-end; no user-facing
 * Files.unload_data stub.
 * ═══════════════════════════════════════════════════════════════════ */

Iron_List_uint8_t Iron_files_load_data(Iron_String path) {
    const char *cpath = iron_string_cstr(&path);
    int size = 0;
    unsigned char *buf = LoadFileData(cpath, &size);
    Iron_List_uint8_t out = {0};
    out.items    = NULL;
    out.count    = 0;
    out.capacity = 0;
    if (size > 0) {
        out.items    = (uint8_t *)calloc((size_t)size, sizeof(uint8_t));
        out.capacity = (int64_t)size;
        if (buf && out.items) {
            memcpy(out.items, buf, (size_t)size);
            out.count = (int64_t)size;
        }
    }
    UnloadFileData(buf);
    return out;
}

/* FILE-01: Save + Export (Iron_List_uint8_t INPUT — Phase 68-01 pattern). */
bool Iron_files_save_data(Iron_String path, Iron_List_uint8_t data) {
    const char *cpath = iron_string_cstr(&path);
    if (!iron_rl_list_fits_int(data.count)) return false;
    return (bool)(SaveFileData(cpath, (void *)data.items, (int)data.count) != 0);
}

/* The data exporter also replaces punctuation in its C identifier. */
bool Iron_files__export_data_as_code(Iron_List_uint8_t data, Iron_String path) {
    attempt();
    if (!data.items || data.count <= 0) {
        fail(FAILED_EMPTY, NULL);
        return false;
    }
    const char *file = iron_string_cstr(&path);
    char name[256];
    Iron_SBRT out = {0};
    code_header(&out, file, name, "DataAsCode exporter v1.0 - Raw data exported as an array of bytes",
                "2022-2026", false, true);
    code_printf(&out, "#define %s_DATA_SIZE     %zu\n\n", name, (size_t)data.count);
    code_printf(&out, "static unsigned char %s_DATA[%s_DATA_SIZE] = { ", name, name);
    code_bytes(&out, data.items, (size_t)data.count, false);
    return code_save(&out, file);
}

/* FILE-02: Text I/O — heap char* → Iron_String (Phase 67-03 pattern).
 * UnloadFileText is shim-internal; users never see it. */
Iron_String Iron_files_load_text(Iron_String path) {
    const char *cpath = iron_string_cstr(&path);
    char *buf = LoadFileText(cpath);
    Iron_String out = buf ? iron_string_from_cstr(buf, strlen(buf))
                          : iron_string_from_literal("", 0);
    UnloadFileText(buf);
    return out;
}

bool Iron_files_save_text(Iron_String path, Iron_String text) {
    const char *cpath = iron_string_cstr(&path);
    const char *ctext = iron_string_cstr(&text);
    /* SaveFileText takes non-const char* but does not mutate; cast is safe. */
    return (bool)(SaveFileText(cpath, (char *)ctext) != 0);
}

/* FILE-03: Filesystem queries — 6 Bool predicates (Pitfall: bool coercion
 * `(bool)(X != 0)` — Phase 62/68 precedent). */
bool Iron_files_exists(Iron_String path) {
    return (bool)(FileExists(iron_string_cstr(&path)) != 0);
}

bool Iron_files_directory_exists(Iron_String path) {
    return (bool)(DirectoryExists(iron_string_cstr(&path)) != 0);
}

bool Iron_files_is_extension(Iron_String path, Iron_String ext) {
    const char *cpath = iron_string_cstr(&path);
    const char *cext  = iron_string_cstr(&ext);
    return (bool)(IsFileExtension(cpath, cext) != 0);
}

bool Iron_files_change_directory(Iron_String path) {
    return (bool)(ChangeDirectory(iron_string_cstr(&path)) != 0);
}

bool Iron_files_is_file(Iron_String path) {
    return (bool)(IsPathFile(iron_string_cstr(&path)) != 0);
}

bool Iron_files_is_valid_name(Iron_String path) {
    return (bool)(IsFileNameValid(iron_string_cstr(&path)) != 0);
}

/* FILE-03: 3 scalar returns — Int32 (length, make_directory) + Int64 (mod_time).
 * Pitfall 5: GetFileModTime returns `long` (platform-dependent width) — cast
 * to int64_t for portability. Pitfall 6: GetFileLength capped at ~2 GB by
 * raylib's int return. raylib returns 0-on-success for MakeDirectory; we
 * preserve the semantics instead of coercing to Bool. */
int32_t Iron_files_length(Iron_String path) {
    return (int32_t)GetFileLength(iron_string_cstr(&path));
}

int64_t Iron_files_mod_time(Iron_String path) {
    return (int64_t)GetFileModTime(iron_string_cstr(&path));
}

int32_t Iron_files_make_directory(Iron_String path) {
    return (int32_t)MakeDirectory(iron_string_cstr(&path));
}

/* Extension and basename are slices of the input path. */
Iron_String Iron_files_extension(Iron_String path) {
    const char *p = iron_string_cstr(&path);
    const char *ext = GetFileExtension(p);
    if (ext == NULL) return iron_string_from_literal("", 0);
    return iron_string_from_cstr(ext, strlen(ext));
}

Iron_String Iron_files_basename(Iron_String path) {
    const char *p = iron_string_cstr(&path);
    const char *b = GetFileName(p);
    if (b == NULL) return iron_string_from_literal("", 0);
    return iron_string_from_cstr(b, strlen(b));
}

Iron_String Iron_files_stem(Iron_String path) {
    char stem[256];
    file_stem(iron_string_cstr(&path), stem);
    return iron_string_from_cstr(stem, strlen(stem));
}

Iron_String Iron_files_directory(Iron_String path) {
    const char *s = iron_string_cstr(&path);
    const char *base = GetFileName(s);
    bool relative = (!*s || s[1] != ':') && *s != '/' && *s != '\\';
    size_t n = base == s ? 0 : (size_t)(base - s - 1);
    if (base == s + 1) n = 1;  /* Keep the root separator. */
    /* Path slices can exceed raylib's fixed path buffer. */
    Iron_String out;
    char *buf;
    size_t prefix = relative ? 2 : 0;
    iron_string_alloc_bytes(&out, prefix + n, &buf);
    if (relative) memcpy(buf, "./", 2);
    memcpy(buf + prefix, s, n);
    iron_string_seal_bytes(&out, prefix + n);
    return out;
}

Iron_String Iron_files_parent_directory(Iron_String path) {
    const char *s = iron_string_cstr(&path);
    size_t len = strlen(s);
    if (len <= 3) return iron_string_from_cstr(s, len);
    const char *base = GetFileName(s);
    size_t n = base == s ? 0 : (size_t)(base - s - 1);
    if (base == s + 1 || (n == 2 && s[1] == ':')) n++;
    return iron_string_from_cstr(s, n);
}

Iron_String Iron_files_working_directory(void) {
    /* Match raylib's getcwd limit and empty result on failure. */
#ifdef _WIN32
    char buf[256];
    const char *cwd = _getcwd(buf, sizeof(buf) - 1);
#else
    char buf[4096];
    const char *cwd = getcwd(buf, sizeof(buf) - 1);
#endif
    return iron_string_from_cstr(cwd, cwd ? strlen(cwd) : 0);
}

Iron_String Iron_files_application_directory(void) {
    /* Keep the final separator. Use raylib's platform-specific fallback
     * if the executable path is unavailable or exceeds this buffer. */
    char buf[4096] = {0};
    char separator = '/';
    bool ok = false;
#if defined(_WIN32)
    separator = '\\';
    #if defined(UNICODE)
    wchar_t wide[260];
    unsigned long count = GetModuleFileNameW(NULL, wide, 260);
    ok = count && count < 260 &&
         WideCharToMultiByte(0, 0, wide, count, buf, sizeof(buf)-1, NULL, NULL) > 0;
    #else
    unsigned long count = GetModuleFileNameA(NULL, buf, 260);
    ok = count && count < 260;
    #endif
#elif defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf));
    ok = n > 0 && (size_t)n < sizeof(buf);
#elif defined(__APPLE__)
    uint32_t size = sizeof(buf);
    ok = _NSGetExecutablePath(buf, &size) == 0;
#elif defined(__FreeBSD__)
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
    size_t size = sizeof(buf);
    ok = sysctl(mib, 4, buf, &size, NULL, 0) == 0;
#elif defined(__wasm__)
    return iron_string_from_cstr("/", 1);
#else
    return iron_string_from_cstr("", 0);
#endif
    if (!ok) {
        char fallback[] = {'.', separator};
        return iron_string_from_cstr(fallback, 2);
    }
    char *last = strrchr(buf, separator);
    size_t len = last ? (size_t)(last - buf + 1) : strlen(buf);
    return iron_string_from_cstr(buf, len);
}

/* ══════════════════════════════════════════════════════════════════════
 * ── FILE-04: Directory listing (Plan 72-02) ──────────────────────────
 * FilePathList struct-by-value RETURN. The paths are held in the table
 * above Iron_files_load_dropped, and `_paths` is the number of the entry.
 * ═══════════════════════════════════════════════════════════════════ */

struct Iron_FilePathList Iron_files_list(Iron_String path) {
    const char *cpath = iron_string_cstr(&path);
    return hold_paths(LoadDirectoryFiles(cpath), NULL);
}

struct Iron_FilePathList Iron_files_list_ex(Iron_String path,
                                            Iron_String filter,
                                            bool scan_subdirs) {
    const char *cpath   = iron_string_cstr(&path);
    const char *cfilter = iron_string_cstr(&filter);
    /* Pitfall 7: filter must be dot-prefixed (e.g. ".png"); raylib
     * GetFileExtension-compares. Empty string => NULL => match all files. */
    return hold_paths(LoadDirectoryFilesEx(cpath,
                                           (cfilter && *cfilter) ? cfilter : NULL,
                                           scan_subdirs),
                      NULL);
}

void Iron_files_unload_list(const struct Iron_FilePathList *list) {
    UnloadDirectoryFiles(take_held(list, "Files.unload_list").files);
}

/* ══════════════════════════════════════════════════════════════════════
 * ── FILE-05: Data utilities (Plan 72-02) ─────────────────────────────
 * Five [UInt8] RETURN consumers (compress / decompress / decode_base64 /
 * compute_md5 / compute_sha1) + one String RETURN (encode_base64) + one
 * scalar (compute_crc32). Memory ownership: compress / decompress /
 * base64 all RL_MALLOC their output — shim memcpy's then MemFree's.
 * MD5 / SHA1 return pointers into STATIC raylib buffers — shim memcpy
 * WITHOUT MemFree (freeing static storage crashes).
 * ═══════════════════════════════════════════════════════════════════ */

/* Pitfall 3: raylib heap buffer (RL_CALLOC in rcore.c:2473) — memcpy + MemFree. */
Iron_List_uint8_t Iron_files_compress(Iron_List_uint8_t data) {
    int comp_size = 0;
    unsigned char *buf = iron_rl_list_fits_int(data.count)
        ? CompressData((const unsigned char *)data.items, (int)data.count, &comp_size)
        : NULL;
    Iron_List_uint8_t out = {0};
    out.items    = NULL;
    out.count    = 0;
    out.capacity = 0;
    if (comp_size > 0 && buf) {
        out.items    = (uint8_t *)calloc((size_t)comp_size, sizeof(uint8_t));
        out.capacity = (int64_t)comp_size;
        if (out.items) {
            memcpy(out.items, buf, (size_t)comp_size);
            out.count = (int64_t)comp_size;
        }
    }
    MemFree(buf);
    return out;
}

/* DEFLATE (RFC 1951), checked. raylib's DecompressData gives what it had when
 * the data turned out to be damaged, stops at 64 MB without a word, and its
 * decoder writes past its tables and its output for data made to do that. */
typedef struct {
    const uint8_t *in;
    size_t   in_size, at;
    uint32_t bits;
    int      bit_count;
    bool     damaged, ended;   /* `ended`: for want of more bytes */
    uint8_t *out;
    size_t   out_size, out_room;
} Inflate;

static int inflate_bits(Inflate *s, int count) {
    while (s->bit_count < count) {
        if (s->at == s->in_size) {
            s->damaged = s->ended = true;
            return 0;
        }
        s->bits |= (uint32_t)s->in[s->at++] << s->bit_count;
        s->bit_count += 8;
    }
    int value = (int)(s->bits & ((1u << count) - 1));
    s->bits >>= count;
    s->bit_count -= count;
    return value;
}

static void inflate_put(Inflate *s, uint8_t byte) {
    if (s->out_size == s->out_room) {
        size_t room = s->out_room ? s->out_room * 2 : 4096;
        uint8_t *grown = realloc(s->out, room);
        if (!grown) iron_oom_abort("Files.decompress");
        s->out = grown;
        s->out_room = room;
    }
    s->out[s->out_size++] = byte;
}

/* A canonical Huffman code: how many symbols have each length, and the
 * symbols in the order of their codes. */
typedef struct { uint16_t count[16], symbol[288]; } InflateCode;

/* False for lengths that are no code. One symbol of one bit is a code. */
static bool inflate_code(InflateCode *code, const uint8_t *lengths, int symbols) {
    uint16_t start[16] = {0};
    memset(code, 0, sizeof(*code));
    for (int i = 0; i < symbols; i++) code->count[lengths[i]]++;
    int used = symbols - code->count[0], left = 1;
    code->count[0] = 0;
    for (int length = 1; length < 16; length++) {
        left = left * 2 - code->count[length];
        if (left < 0) return false;
    }
    for (int length = 1; length < 15; length++) start[length + 1] = (uint16_t)(start[length] + code->count[length]);
    for (int i = 0; i < symbols; i++) if (lengths[i]) code->symbol[start[lengths[i]]++] = (uint16_t)i;
    return left == 0 || used == 0 || (used == 1 && code->count[1] == 1);
}

static int inflate_symbol(Inflate *s, const InflateCode *code) {
    int value = 0, first = 0, index = 0;
    for (int length = 1; length < 16; length++) {
        value |= inflate_bits(s, 1);
        if (s->damaged) return 0;
        int count = code->count[length];
        if (value - count < first) return code->symbol[index + (value - first)];
        index += count;
        first = (first + count) << 1;
        value <<= 1;
    }
    s->damaged = true;
    return 0;
}

static void inflate_block(Inflate *s, const InflateCode *literals, const InflateCode *distances) {
    static const uint16_t length_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                             35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t length_bits[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                            3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t distance_base[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513,
                                               769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t distance_bits[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8,
                                              9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    while (!s->damaged) {
        int symbol = inflate_symbol(s, literals);
        if (s->damaged || symbol == 256) return;
        if (symbol < 256) {
            inflate_put(s, (uint8_t)symbol);
            continue;
        }
        symbol -= 257;
        if (symbol >= 29) break;
        int length = length_base[symbol] + inflate_bits(s, length_bits[symbol]);
        int code = inflate_symbol(s, distances);
        if (s->damaged || code >= 30) break;
        size_t distance = (size_t)distance_base[code] + (size_t)inflate_bits(s, distance_bits[code]);
        if (s->damaged || distance > s->out_size) break;
        for (int i = 0; i < length; i++) inflate_put(s, s->out[s->out_size - distance]);
    }
    s->damaged = true;
}

static void inflate_stored(Inflate *s) {
    s->bits = 0;
    s->bit_count = 0;
    if (s->in_size - s->at < 4) {
        s->damaged = s->ended = true;
        return;
    }
    const uint8_t *head = s->in + s->at;
    size_t length = (size_t)head[0] | (size_t)head[1] << 8;
    size_t check = (size_t)head[2] | (size_t)head[3] << 8;
    s->at += 4;
    if (length != (check ^ 0xffff) || length > s->in_size - s->at) {
        s->damaged = true;
        s->ended = length == (check ^ 0xffff);
        return;
    }
    for (size_t i = 0; i < length; i++) inflate_put(s, s->in[s->at++]);
}

static void inflate_dynamic(Inflate *s) {
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    InflateCode literals, distances;
    uint8_t lengths[320] = {0};
    int literal_count = inflate_bits(s, 5) + 257;
    int distance_count = inflate_bits(s, 5) + 1;
    int order_count = inflate_bits(s, 4) + 4;
    for (int i = 0; i < order_count; i++) lengths[order[i]] = (uint8_t)inflate_bits(s, 3);
    if (s->damaged || literal_count > 286 || distance_count > 30 || !inflate_code(&literals, lengths, 19)) {
        s->damaged = true;
        return;
    }
    memset(lengths, 0, sizeof(lengths));
    for (int i = 0, all = literal_count + distance_count; i < all;) {
        int symbol = inflate_symbol(s, &literals);
        if (s->damaged) return;
        if (symbol < 16) {
            lengths[i++] = (uint8_t)symbol;
            continue;
        }
        if (symbol == 16 && i == 0) {
            s->damaged = true;
            return;
        }
        uint8_t repeated = symbol == 16 ? lengths[i - 1] : 0;
        int times = symbol == 16 ? 3 + inflate_bits(s, 2) : symbol == 17 ? 3 + inflate_bits(s, 3) : 11 + inflate_bits(s, 7);
        if (s->damaged || times > all - i) {
            s->damaged = true;
            return;
        }
        while (times-- > 0) lengths[i++] = repeated;
    }
    if (lengths[256] == 0 || !inflate_code(&literals, lengths, literal_count) ||
        !inflate_code(&distances, lengths + literal_count, distance_count)) {
        s->damaged = true;
        return;
    }
    inflate_block(s, &literals, &distances);
}

static void inflate_fixed(Inflate *s) {
    InflateCode literals, distances;
    uint8_t lengths[288];
    for (int i = 0; i < 288; i++) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
    inflate_code(&literals, lengths, 288);
    memset(lengths, 5, 30);
    inflate_code(&distances, lengths, 30);
    inflate_block(s, &literals, &distances);
}

Iron_List_uint8_t Iron_files__decompress(Iron_List_uint8_t data) {
    Inflate s = {.in = data.items, .in_size = data.count > 0 ? (size_t)data.count : 0};
    attempt();
    bool last = false;
    while (!last && !s.damaged) {
        last = inflate_bits(&s, 1) != 0;
        int type = inflate_bits(&s, 2);
        if (s.damaged) break;
        if (type == 0) inflate_stored(&s);
        else if (type == 1) inflate_fixed(&s);
        else if (type == 2) inflate_dynamic(&s);
        else s.damaged = true;
    }
    if (s.damaged) {
        free(s.out);
        fail_with(FAILED_DECODE, "", s.ended ? "the DEFLATE data ends too early" : "the DEFLATE data is damaged", NULL, 0);
        return (Iron_List_uint8_t){0};
    }
    succeed();
    return (Iron_List_uint8_t){.items = s.out, .count = (int64_t)s.out_size, .capacity = (int64_t)s.out_room};
}

/* raylib returns char*; Iron returns String (human-readable base64).
 * Pitfall 3: raylib heap buffer (RL_MALLOC in rcore.c:2522). */
Iron_String Iron_files_encode_base64(Iron_List_uint8_t data) {
    int out_size = 0;
    char *b64 = iron_rl_list_fits_int(data.count)
        ? EncodeDataBase64((const unsigned char *)data.items, (int)data.count, &out_size)
        : NULL;
    Iron_String out = b64 ? iron_string_from_cstr(b64, strlen(b64))
                          : iron_string_from_literal("", 0);
    MemFree(b64);
    return out;
}

/* Pitfall 3: raylib heap buffer (RL_MALLOC in rcore.c:2568). */
Iron_List_uint8_t Iron_files_decode_base64(Iron_String b64) {
    const char *cb64 = iron_string_cstr(&b64);
    int out_size = 0;
    unsigned char *buf = DecodeDataBase64(cb64, &out_size);
    Iron_List_uint8_t out = {0};
    out.items    = NULL;
    out.count    = 0;
    out.capacity = 0;
    if (out_size > 0 && buf) {
        out.items    = (uint8_t *)calloc((size_t)out_size, sizeof(uint8_t));
        out.capacity = (int64_t)out_size;
        if (out.items) {
            memcpy(out.items, buf, (size_t)out_size);
            out.count = (int64_t)out_size;
        }
    }
    MemFree(buf);
    return out;
}

/* Scalar return — no allocation. */
uint32_t Iron_files_compute_crc32(Iron_List_uint8_t data) {
    if (!iron_rl_list_fits_int(data.count)) return 0;
    return (uint32_t)ComputeCRC32((unsigned char *)data.items, (int)data.count);
}

/* The bytes of a digest in the order its standard gives them. The words of
 * MD5 start with their lowest byte and those of SHA-1 with their highest,
 * so a copy of the words is not the digest (#1995). */
static Iron_List_uint8_t file_digest(Iron_List_uint8_t data, bool sha1) {
    int size = sha1 ? 20 : 16;
    uint8_t *bytes = malloc((size_t)size);
    if (!bytes) return (Iron_List_uint8_t){0};
    unsigned int words[5];
    raylib_digest_words(data.items, (size_t)data.count, words, sha1);
    for (int i = 0; i < size; i++) {
        int shift = 8 * (sha1 ? 3 - i % 4 : i % 4);
        bytes[i] = (uint8_t)(words[i / 4] >> shift);
    }
    return (Iron_List_uint8_t){.items = bytes, .count = size, .capacity = size};
}

Iron_List_uint8_t Iron_files_compute_md5(Iron_List_uint8_t data) {
    return file_digest(data, false);
}

Iron_List_uint8_t Iron_files_compute_sha1(Iron_List_uint8_t data) {
    return file_digest(data, true);
}

/* ── FILE-06 Random (new object Random {} namespace) ────────────────── */

void Iron_random_set_seed(uint32_t seed) {
    SetRandomSeed((unsigned int)seed);
}

int32_t Iron_random_get_value(int32_t min, int32_t max) {
    return (int32_t)GetRandomValue((int)min, (int)max);
}

/* Pattern 6: Iron_List_int32_t RETURN with Unload (Phase 67-03 template).
 * The values are all different, so there are at most max - min + 1 of
 * them, the two in either order (#1888). */
Iron_List_int32_t Iron_random_load_sequence(uint32_t count, int32_t min, int32_t max) {
    int64_t between = (int64_t)max - (int64_t)min;
    in_range("Random.load_sequence", "count", count, 0, (between < 0 ? -between : between) + 1);
    if (between < 0) {
        int32_t low = max;  /* as GetRandomValue does; rprand would count up from min */
        max = min;
        min = low;
    }
    int *seq = LoadRandomSequence((unsigned int)count, (int)min, (int)max);
    Iron_List_int32_t out = {0};
    out.items    = NULL;
    out.count    = 0;
    out.capacity = 0;
    if (count > 0 && seq != NULL) {
        out.items    = (int32_t *)calloc((size_t)count, sizeof(int32_t));
        out.capacity = (int64_t)count;
        if (out.items) {
            memcpy(out.items, seq, (size_t)count * sizeof(int32_t));
            out.count = (int64_t)count;
        }
    }
    UnloadRandomSequence(seq);
    return out;
}

/* Q3: intentional no-op for raylib parity. Iron's [Int32] is GC-managed;
 * raylib's int* was already freed internally by Iron_random_load_sequence. */
void Iron_random_unload_sequence(Iron_List_int32_t seq) {
    (void)seq;
}

/* ══════════════════════════════════════════════════════════════════════
 * ── Phase 73-01 deferral closures ──────────────────────────────────────
 *
 * Closes 7 [UInt8]/file-path deferrals + 1 [Float32] deferral accumulated
 * across Phase 66 (Image I/O) + Phase 67 (Font memory loaders).
 *
 * Omissions (documented in 73-01-SUMMARY.md):
 *   • Image.load_svg — LoadImageSvg is NOT exposed in the vendored
 *     raylib 6.0 source (grep src/vendor/raylib/raylib.h → 0 matches).
 *     The symbol is still absent from the upstream 6.0 public header.
 *     vendor bump; scope shrinks from 8 → 7 closed shims.
 *
 * Template A (Iron_List_uint8_t ARG + struct RETURN) — mirrors
 *   Iron_wave_load_from_memory at line 4654.
 *
 * Template B (Iron_List_uint8_t RETURN with calloc + memcpy + MemFree) —
 *   mirrors Iron_files_compress at line 6445.
 *
 * Mutating-return-by-value (Phase 66-03 pattern) — mirrors Iron_image_crop.
 * ════════════════════════════════════════════════════════════════════ */

/* Font.from_memory — Template A.
 * raylib LoadFontFromMemory(const char *fileType, const unsigned char *fileData,
 *                           int dataSize, int fontSize, int *codepoints,
 *                           int codepointCount) -> Font */
struct Iron_Font Iron_font__from_memory(Iron_String file_type, Iron_List_uint8_t data, int32_t font_size,
                                        Iron_List_int32_t codepoints) {
    char type[16];
    int codepoint_count = 0;
    const int *cps = iron_rl_codepoints(codepoints, &codepoint_count);
    attempt();
    if (!is_font_type(iron_string_cstr(&file_type))) {
        fail_unsupported("", iron_string_cstr(&file_type));
        return (struct Iron_Font){0};
    }
    if (!list_bytes(data)) return (struct Iron_Font){0};
    Font font = LoadFontFromMemory(lower_type(file_type, type), data.items, (int)data.count, (int)font_size,
                                   cps, codepoint_count);
    return loaded_font(font, "", "");
}

/* Font.load_data — returns GlyphInfo array via raylib RL_MALLOC.
 * Iron takes ownership by deep-copy; Font.unload_data frees raylib's
 * backing buffer via UnloadFontData (already bound at line 4034).
 *
 * Iron's caller MUST invoke Font.unload_data(glyphs) when done because
 * raylib's LoadFontData retains per-glyph image.data ptrs into its own
 * heap — a plain free() on glyphs.items would leak those. Pitfall
 * documented alongside Iron_font_unload_data. */
Iron_List_Iron_GlyphInfo Iron_font__load_data(Iron_List_uint8_t file_data,
                                              int32_t font_size,
                                              Iron_List_int32_t codepoints,
                                              int32_t type) {
    int glyph_count = 0;
    int codepoint_count = 0;
    const int *cps = iron_rl_codepoints(codepoints, &codepoint_count);
    Iron_List_Iron_GlyphInfo out = {0};
    attempt();
    if (!list_bytes(file_data)) return out;
    GlyphInfo *raw = LoadFontData(file_data.items, (int)file_data.count, (int)font_size,
                                  cps, codepoint_count, (int)type, &glyph_count);
    if (!raw || glyph_count <= 0) {
        RL_FREE(raw);
        fail_load("", "");
        return out;
    }
    /* The glyphs' images are the program's from here; raylib's array of
     * them is not. */
    out.items = calloc((size_t)glyph_count, sizeof(*out.items));
    if (!out.items) iron_oom_abort("Font.load_data");
    out.count = out.capacity = glyph_count;
    for (int i = 0; i < glyph_count; i++) out.items[i] = hold_glyphinfo(raw[i]);
    RL_FREE(raw);
    succeed();
    return out;
}

/* Image.load_raw — file-path only (NOT [UInt8] per raylib.h:1324). */
struct Iron_Image Iron_image__load_raw(Iron_String file_name,
                                       int32_t width, int32_t height,
                                       int32_t format, int32_t header_size) {
    const char *cpath = iron_string_cstr(&file_name);
    /* LoadImageRaw computes the byte count of width*height pixels of
     * `format` in int and compares it with the file's size: a negative
     * count passes, an unknown format counts 0 bytes for an image that
     * then claims its size, and a header size added to the count wraps.
     * The call is refused unless the size is one an image can have, the
     * format is one of raylib's 24 and the header size is not negative
     * (#1944). 16 bytes is the largest pixel. */
    Image rl = { 0 };
    attempt();
    if (width >= 1 && height >= 1 && (int64_t)width * (int64_t)height <= INT32_MAX / 16 &&
        format >= PIXELFORMAT_UNCOMPRESSED_GRAYSCALE && format <= PIXELFORMAT_COMPRESSED_ASTC_8x8_RGBA &&
        header_size >= 0 &&
        (int64_t)header_size + GetPixelDataSize((int)width, (int)height, (int)format) <= INT32_MAX) {
        rl = LoadImageRaw(cpath, (int)width, (int)height, (int)format, (int)header_size);
    } else {
        fail(FAILED_REJECTED, "no image has this size, format and header");
        return (struct Iron_Image){0};
    }
    if (!rl.data && !failure.file && !failure.heard) {
        fail_with(FAILED_DECODE, cpath, "the file is shorter than the image", NULL, 0);
        return (struct Iron_Image){0};
    }
    return loaded_image(rl, cpath, "");
}

/* Image.load_from_memory — Template A. */
struct Iron_Image Iron_image__load_from_memory(Iron_String file_type, Iron_List_uint8_t file_data) {
    char type[16];
    attempt();
    if (!list_bytes(file_data)) return (struct Iron_Image){0};
    Image image = LoadImageFromMemory(lower_type(file_type, type), file_data.items, (int)file_data.count);
    return loaded_image(image, "", iron_string_cstr(&file_type));
}

/* Image.load_anim_from_memory — raylib writes frame count into int *frames
 * out-param. Iron surface returns tuple (Image, Int32) via Iron_Tuple_Image_Int32
 * (auto-emitted by ironc in consumer TUs; guarded here for standalone
 * `clang -c iron_raylib.c`). */
Iron_Tuple_Image_Int32
Iron_image__load_anim_from_memory(Iron_String file_type, Iron_List_uint8_t file_data) {
    char type[16];
    int frames = 0;
    attempt();
    if (!list_bytes(file_data)) return (Iron_Tuple_Image_Int32){0};
    Image image = LoadImageAnimFromMemory(lower_type(file_type, type), file_data.items, (int)file_data.count, &frames);
    return (Iron_Tuple_Image_Int32){.v0 = loaded_image(image, "", iron_string_cstr(&file_type)), .v1 = frames};
}

/* Image.export_to_memory — Template B (reverse-direction [UInt8] return).
 * raylib RL_MALLOC's the byte buffer; shim memcpy + MemFree pairing. */
Iron_List_uint8_t Iron_image__export_to_memory(struct Iron_Image image,
                                               Iron_String file_type) {
    RL_USE(Image, image, img, &image, "Image.export_to_memory");
    const char *cft = iron_string_cstr(&file_type);
    int size = 0;
    unsigned char *buf = NULL;
    attempt();
    if (iron_rl_image_pixels(&image, "Image.export_to_memory")) buf = ExportImageToMemory(img, same_type(cft, ".png") ? ".png" : "", &size);
    Iron_List_uint8_t out = {0};
    out.items    = NULL;
    out.count    = 0;
    out.capacity = 0;
    if (buf && size > 0) {
        out.items    = (uint8_t *)calloc((size_t)size, sizeof(uint8_t));
        out.capacity = (int64_t)size;
        if (out.items) {
            memcpy(out.items, buf, (size_t)size);
            out.count = (int64_t)size;
        }
    }
    MemFree(buf);
    if (out.count > 0) succeed();
    else if (!img.data) fail(FAILED_EMPTY, NULL);
    else if (!same_type(cft, ".png")) fail_unsupported("", cft);
    else fail(FAILED_REJECTED, failure.heard ? heard() : "the image could not be encoded");
    return out;
}

/* Image.kernel_convolution — raylib ImageKernelConvolution(Image *image,
 * const float *kernel, int kernelSize). Mutates in-place.
 * Phase 66-03 mutating-return-by-value pattern: copy in, mutate, copy out. */
struct Iron_Image Iron_image_kernel_convolution(struct Iron_Image image,
                                                 Iron_List_float kernel,
                                                 int32_t kernel_size) {
    /* raylib reads kernel_size values of the list (a square number of
     * them) and makes a table of as many: the image is returned as it was
     * for a size the list does not hold (#1944). */
    if (kernel.items && kernel_size > 0 && (int64_t)kernel_size <= kernel.count) {
        RL_EDIT(img, image, "Image.kernel_convolution");
        ImageKernelConvolution(&img, kernel.items, (int)kernel_size);
        return hold_image(img);
    }
    check_held(image._held, "Image", "Image.kernel_convolution");
    return image;
}

/* ══════════════════════════════════════════════════════════════════════
 * ── Phase 73-02 Constructor Sugar (API-03) ─────────────────────────────
 *
 * Five struct-literal constructors closing API-03 per REQUIREMENTS.md:232.
 * No raylib call; pure Iron-side ergonomic wrappers over the existing
 * struct-field constructor form.
 *
 * Matches the flat static-constructor precedent established by Phase 66
 * (Image.color / Image.gradient_linear at iron_raylib.c:2877+).
 *
 * Color uses UInt8 r/g/b/a to match the raylib Color struct field types;
 * Vector2 / Vector3 / Rectangle use Float32 per Phase 60 convention.
 * ════════════════════════════════════════════════════════════════════ */

struct Iron_Color Iron_color_rgb(uint8_t r, uint8_t g, uint8_t b) {
    struct Iron_Color out;
    out.r = r;
    out.g = g;
    out.b = b;
    out.a = 255;
    return out;
}

struct Iron_Color Iron_color_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    struct Iron_Color out;
    out.r = r;
    out.g = g;
    out.b = b;
    out.a = a;
    return out;
}

struct Iron_Vector2 Iron_vector2_of(float x, float y) {
    struct Iron_Vector2 out;
    out.x = x;
    out.y = y;
    return out;
}

struct Iron_Vector3 Iron_vector3_of(float x, float y, float z) {
    struct Iron_Vector3 out;
    out.x = x;
    out.y = y;
    out.z = z;
    return out;
}

struct Iron_Rectangle Iron_rectangle_of(float x, float y, float width, float height) {
    struct Iron_Rectangle out;
    out.x = x;
    out.y = y;
    out.width = width;
    out.height = height;
    return out;
}
