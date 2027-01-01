/* The decoders of raylib are given files that are short, damaged or made to
 * mislead (#1972). A file that is not valid gives an invalid value and
 * nothing is read or written outside its memory.
 *
 *     test_raylib_assets ASSETS [short|damaged|NAME]
 *
 * Every file of ASSETS/good loads and every file of ASSETS/bad does not, or
 * loads as much as it has. Then each good file is cut at every length
 * (`short`) and has each of its bytes changed (`damaged`), whatever that
 * gives: CI runs this under AddressSanitizer and UndefinedBehaviorSanitizer.
 * NAME restricts the run to the files whose name contains it, all three
 * ways. */
#include "../raylib/load_asset.h"
#undef NDEBUG
#include <assert.h>
#include <dirent.h>
#include <unistd.h>

static const char *assets;
static int wrong;

/* Damaged so that part of it can be used: these may load. */
static const char *const partly[] = {
    "claims_more.wav", "claims_more.qoa", "glyphs_missing.fnt", "one_point_off_the_curve.ttf",
    "offsets_leave_int.otf", "prediction_leaves_int.wav", "rate_of_4_ghz.ogg", "rate_of_1_hz.wav",
    "division_99.mod", "loop_after_sample.mod", "loop_of_four_bytes.mod", "turns_round.mod",
    "no_tempo.xm", "starts_again_at_200.xm", "notes_after_the_last.xm", "notes_past_the_end.xm", "row_99.xm",
    "envelope_of_200_points.xm", "envelope_loops_at_250.xm", "loop_past_the_sample.xm", "loop_after_the_sample.xm",
    "sample_of_4_gb.xm", "repeats_no_sample.xm", "note_below_the_first.xm", "period_0.xm", "turns_round.xm",
    "normal_9.obj", "no_normals.obj", "exponent.obj", "empty_words.obj", "long_name.mtl", "zeros.mtl",
    "colors_past_white.glb", "image_without_type.glb", "image_past_the_end.glb", "joint_200.glb", "no_joints.glb",
    "animation_of_a_year.glb", "animation_has_no_end.glb", "fewer_poses_than_times.glb",
    "moved_by_four_numbers.glb", "times_at_an_odd_byte.glb",
    /* The model without its animations, or the animations without the model. */
    "names_past_the_end.iqm", "more_channels_than_frames_have.iqm", "frames_past_the_end.iqm",
    "array_past_the_end.iqm", "mesh_past_its_corners.iqm", "mesh_past_its_triangles.iqm", "index_9.iqm",
    "voxel_outside.vox",
};

/* The largest single request of a decoder, as the macros of raylib.h ask for
 * it: linked with --wrap. A request that cannot be met ends the program, so
 * what a damaged file says it holds is compared with the file first (#4061).
 * A file here has less than 16 KB. The most is asked for the buffer of a music
 * stream with 255 channels, 26 MB whatever the length of the file. */
enum { MOST_BYTES = 32 << 20 };
static struct { size_t bytes; char where[64]; } largest;

static void request(size_t count, size_t size, const char *where) {
    size_t bytes = size && count > SIZE_MAX / size ? SIZE_MAX : count * size;
    if (bytes <= largest.bytes) return;
    largest.bytes = bytes;
    snprintf(largest.where, sizeof(largest.where), "%s", where);
}
void *__real_iron_raylib_malloc(size_t size, const char *where);
void *__real_iron_raylib_calloc(size_t count, size_t size, const char *where);
void *__real_iron_raylib_realloc(void *block, size_t size, const char *where);
void *__wrap_iron_raylib_malloc(size_t size, const char *where) {
    request(1, size, where);
    return __real_iron_raylib_malloc(size, where);
}
void *__wrap_iron_raylib_calloc(size_t count, size_t size, const char *where) {
    request(count, size, where);
    return __real_iron_raylib_calloc(count, size, where);
}
void *__wrap_iron_raylib_realloc(void *block, size_t size, const char *where) {
    request(1, size, where);
    return __real_iron_raylib_realloc(block, size, where);
}

typedef struct {
    char name[256];
    uint8_t bytes[16384];
    size_t size;
} Asset;

static void read_asset(Asset *asset, const char *directory, const char *name) {
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s/%s", assets, directory, name);
    snprintf(asset->name, sizeof(asset->name), "%s", name);
    FILE *file = fopen(path, "rb");
    assert(file);
    asset->size = fread(asset->bytes, 1, sizeof(asset->bytes), file);
    assert(asset->size < sizeof(asset->bytes));
    fclose(file);
}

static bool load(const Asset *asset, size_t size) {
    /* Beside the page a .fnt file names. */
    char scratch[4096];
    snprintf(scratch, sizeof(scratch), "%s/good/scratch_%ld", assets, (long)getpid());
    largest.bytes = 0;
    bool loaded = load_asset(strrchr(asset->name, '.'), asset->bytes, size, scratch);
    if (largest.bytes > MOST_BYTES) {
        fprintf(stderr, "%s (%zu bytes): %s asks for %zu bytes\n", asset->name, size, largest.where, largest.bytes);
        wrong++;
    }
    return loaded;
}

static int whole(const char *directory, const char *only) {
    static Asset asset;
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", assets, directory);
    DIR *files = opendir(path);
    assert(files);
    int count = 0;
    for (struct dirent *entry; (entry = readdir(files));) {
        if (entry->d_name[0] == '.' || strncmp(entry->d_name, "scratch_", 8) == 0) continue;
        if (only && !strstr(entry->d_name, only)) continue;
        read_asset(&asset, directory, entry->d_name);
        bool loaded = load(&asset, asset.size), some = false;
        for (size_t i = 0; i < sizeof(partly) / sizeof(partly[0]); i++) some |= strcmp(partly[i], asset.name) == 0;
        if (!some && loaded != (strcmp(directory, "good") == 0)) {
            fprintf(stderr, "%s/%s %s\n", directory, asset.name, loaded ? "loads" : "does not load");
            wrong++;
        }
        count++;
    }
    closedir(files);
    return count;
}

static int changed(bool shorter, const char *only) {
    static Asset asset;
    char path[4096];
    snprintf(path, sizeof(path), "%s/good", assets);
    DIR *files = opendir(path);
    assert(files);
    int count = 0;
    for (struct dirent *entry; (entry = readdir(files));) {
        if (entry->d_name[0] == '.' || strncmp(entry->d_name, "scratch_", 8) == 0) continue;
        if (only && !strstr(entry->d_name, only)) continue;
        read_asset(&asset, "good", entry->d_name);
        for (size_t i = 0; i < asset.size; i++) {
            if (shorter) {
                load(&asset, i);
                count++;
                continue;
            }
            uint8_t was = asset.bytes[i];
            const uint8_t values[] = {0xFF, (uint8_t)(was ^ 0x80)};
            for (size_t v = 0; v < sizeof(values); v++) {
                asset.bytes[i] = values[v];
                load(&asset, asset.size);
                count++;
            }
            asset.bytes[i] = was;
        }
    }
    closedir(files);
    return count;
}

/* A bone of bones.glb turns by a linear sampler and grows by a stepped one:
 * each channel has its own way, not the one of the bone's last channel. */
static void interpolation(void) {
    char path[4096];
    int count = 0;
    snprintf(path, sizeof(path), "%s/good/bones.glb", assets);
    ModelAnimation *animations = LoadModelAnimations(path, &count);
    assert(count == 1 && animations[0].keyframeCount == 4 && animations[0].boneCount == 2);
    Transform first = animations[0].keyframePoses[0][0], second = animations[0].keyframePoses[1][0];
    assert(first.rotation.z == 0 && second.rotation.z > 0.4f && second.rotation.z < 0.6f);
    assert(first.scale.y == second.scale.y);
    UnloadModelAnimations(animations, count);
}

/* A face of any number of corners, on a line of any length, is a fan of
 * triangles around its first corner (#3553). */
static void polygons(void) {
    enum { corners = 3000 };
    char path[4096];
    snprintf(path, sizeof(path), "%s/good/scratch_%ld.obj", assets, (long)getpid());
    FILE *file = fopen(path, "w");
    assert(file);
    for (int i = 0; i < corners; i++) fprintf(file, "v %d 0 0\n", i);
    fprintf(file, "f");
    for (int i = 1; i <= corners; i++) fprintf(file, " %d", i);
    fprintf(file, "\nf 1 2 3%*s\nf 1 2\nf -1 -2 -3", 9000, "");
    fclose(file);
    Model model = LoadModel(path);
    remove(path);
    assert(model.meshCount == 1 && model.meshes[0].triangleCount == corners - 2 + 2);
    const float *x = model.meshes[0].vertices;
    for (int t = 0; t < corners - 2; t++, x += 9) assert(x[0] == 0 && x[3] == t + 1 && x[6] == t + 2);
    assert(x[0] == 0 && x[3] == 1 && x[6] == 2);
    assert(x[9] == corners - 1 && x[12] == corners - 2 && x[15] == corners - 3);
    UnloadModel(model);

    /* The faces of an object are in its mesh, cut into triangles or not. */
    snprintf(path, sizeof(path), "%s/good/two_objects.obj", assets);
    model = LoadModel(path);
    assert(model.meshCount == 2);
    assert(model.meshes[0].triangleCount == 4 && model.meshes[1].triangleCount == 5);
    UnloadModel(model);
}

/* What an .m3d file holds is what the model has, deflated or not (#3552). */
static void m3d_parts(const char *name) {
    char path[4096];
    int count = 0;
    snprintf(path, sizeof(path), "%s/good/%s", assets, name);
    Model model = LoadModel(path);
    assert(model.meshCount == 2 && model.materialCount == 3);
    assert(model.meshMaterial[0] == 1 && model.meshMaterial[1] == 2);
    const Mesh *mesh = &model.meshes[0];
    assert(mesh->triangleCount == 1 && mesh->vertices[3] == 1 && mesh->vertices[7] == 1);
    assert(mesh->texcoords[2] == 1 && mesh->normals[2] == 1);
    /* The second corner has two bones, the third too, the first one. */
    assert(mesh->boneWeights[0] == 1 && mesh->boneIndices[0] == 0);
    assert(mesh->boneWeights[4] < 0.4f && mesh->boneWeights[5] > 0.6f && mesh->boneIndices[5] == 1);
    const MaterialMap *map = &model.materials[1].maps[MATERIAL_MAP_DIFFUSE];
    assert(map->texture.width == 2 && map->texture.height == 1 && map->color.r == 255 && map->color.g == 0);
    assert(model.materials[1].maps[MATERIAL_MAP_SPECULAR].value == 2.5f);
    assert(model.materials[1].maps[MATERIAL_MAP_SPECULAR].texture.id == 0);
    assert(model.skeleton.boneCount == 3 && model.skeleton.bones[1].parent == 0);
    assert(strcmp(model.skeleton.bones[1].name, "knee") == 0 && model.skeleton.bindPose[1].translation.x == 1);
    UnloadTexture(map->texture);
    MemFree(model.currentPose); /* as Iron_model_unload() does */
    MemFree(model.boneMatrices);
    UnloadModel(model);
    ModelAnimation *animations = LoadModelAnimations(path, &count);
    assert(count == 1 && strcmp(animations[0].name, "walk") == 0);
    assert(animations[0].keyframeCount == 100 / 17 && animations[0].boneCount == 3);
    assert(animations[0].keyframePoses[0][1].translation.x == 1 && animations[0].keyframePoses[3][1].translation.y == 1);
    UnloadModelAnimations(animations, count);
}

int main(int argc, char **argv) {
    assert(argc == 2 || argc == 3);
    assets = argv[1];
    const char *part = argc == 3 ? argv[2] : NULL;
    bool named = part && strcmp(part, "short") != 0 && strcmp(part, "damaged") != 0;
    iron_runtime_init(0, NULL);
    SetTraceLogLevel(LOG_NONE);
    Iron_String title = asset_text("assets");
    Iron_window__init(16, 16, title);
    iron_string_release(&title);
    Iron_audio__init();
    assert(Iron_window_is_ready() && Iron_audio_is_ready());
    int count = 0;
    if (!part) interpolation();
    if (!part) polygons();
    if (!part) m3d_parts("everything.m3d");
    if (!part) m3d_parts("inflated.m3d");
    if (!part || named) count += whole("good", part) + whole("bad", part);
    if (named || (part && strcmp(part, "short") == 0)) count += changed(true, named ? part : NULL);
    if (named || (part && strcmp(part, "damaged") == 0)) count += changed(false, named ? part : NULL);
    assert(count > 0 && wrong == 0);
    Iron_audio_close();
    Iron_window_close();
    iron_runtime_shutdown();
    printf("raylib assets: %d files OK\n", count);
    return 0;
}
