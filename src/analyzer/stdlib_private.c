#include "analyzer/stdlib_private.h"

#include "hir/stdlib_origin.h"

#include <stddef.h>
#include <string.h>

/* One name per line: tests/integration/stdlib_private.py reads this table. */
static const char *const k_private_decls[] = {
    /* BEGIN PRIVATE DECLS */
    "json_validate_string_bytes",
    "json_object_string_tail",
    "json_validate_inline_containers",
    "json_validate_blocks",
    "json_validate_blocks_impl",
    "JSON_DIGIT_SCALE",
    "JSON_POW10",
    "iron_worker_pool_open",
    "iron_worker_pool_close",
    /* END PRIVATE DECLS */
    NULL
};

static const struct { const char *object, *field; } k_private_fields[] = {
    /* BEGIN PRIVATE FIELDS */
    { "Arena", "inner" },
    { "ArenaSave", "seg" },
    { "AtomicCell", "handle" },
    { "AtomicInt", "cell" },
    { "AtomicBool", "cell" },
    { "Box", "inner" },
    { "Channel", "inner" },
    { "Pool", "handle" },
    { "HttpsServer", "context" },
    { "HttpsConnection", "tls" },
    { "HttpClient", "handle" },
    { "HttpsPendingConnection", "context" },
    { "HttpPollerCore", "handle" },
    { "HttpPoller", "core" },
    { "JsonBuffer", "handle" },
    { "JsonWriter", "buf" },
    { "JsonBuildContext", "reserved" },
    { "Map", "inner" },
    { "MlGeneratorOwner", "raw" },
    { "MlGenerator", "owner" },
    { "MlFloatView", "data" },
    { "MlFloat32View", "data" },
    { "MlIntView", "data" },
    { "MlBoolView", "data" },
    { "MlTensorOwner", "raw" },
    { "Tensor", "owner" },
    { "MlAutogradContext", "raw" },
    { "MlNoGradGuard", "raw" },
    { "MlGradModeGuard", "raw" },
    { "MlInferenceModeGuard", "raw" },
    { "MlAnomalyGuard", "raw" },
    { "MlAutocastGuard", "raw" },
    { "MlSamplerOwner", "raw" },
    { "MlSampler", "owner" },
    { "MlModuleOwner", "raw" },
    { "MlModule", "owner" },
    { "MlOptimizerOwner", "raw" },
    { "MlSchedulerOwner", "raw" },
    { "MlOptimizer", "owner" },
    { "MlScheduler", "owner" },
    { "MlOutputArchiveOwner", "raw" },
    { "MlInputArchiveOwner", "raw" },
    { "MlOutputArchive", "owner" },
    { "MlInputArchive", "owner" },
    { "Mutex", "inner" },
    { "MutexGuard", "inner" },
    { "MysqlConn", "handle" },
    { "MysqlPool", "handle" },
    { "Image", "_data" },
    { "Font", "_recs" },
    { "Font", "_glyphs" },
    { "ModelSkeleton", "_bones" },
    { "ModelSkeleton", "_bindPose" },
    { "Mesh", "_vertices" },
    { "Mesh", "_texcoords" },
    { "Mesh", "_texcoords2" },
    { "Mesh", "_normals" },
    { "Mesh", "_tangents" },
    { "Mesh", "_colors" },
    { "Mesh", "_indices" },
    { "Mesh", "_boneIndices" },
    { "Mesh", "_boneWeights" },
    { "Mesh", "_animVertices" },
    { "Mesh", "_animNormals" },
    { "Mesh", "_vboId" },
    { "Shader", "_locs" },
    { "Material", "_maps" },
    { "Model", "_meshes" },
    { "Model", "_materials" },
    { "Model", "_meshMaterial" },
    { "Model", "_currentPose" },
    { "Model", "_boneMatrices" },
    { "ModelAnimation", "_keyframePoses" },
    { "Wave", "_data" },
    { "AudioStream", "_buffer" },
    { "AudioStream", "_processor" },
    { "Music", "_ctxData" },
    { "FilePathList", "_paths" },
    { "RWLock", "inner" },
    { "RWReadGuard", "inner" },
    { "RWWriteGuard", "inner" },
    { "Set", "inner" },
    { "StringBuilder", "data" },
    { "WebSocket", "handle" },
    /* END PRIVATE FIELDS */
    { NULL, NULL }
};

bool iron_stdlib_private_decl(const char *name) {
    if (!name) return false;
    for (int i = 0; k_private_decls[i]; i++)
        if (strcmp(k_private_decls[i], name) == 0) return true;
    return false;
}

bool iron_stdlib_private_field(const char *object, const char *field) {
    if (!object || !field) return false;
    for (int i = 0; k_private_fields[i].object; i++)
        if (strcmp(k_private_fields[i].object, object) == 0 &&
            strcmp(k_private_fields[i].field, field) == 0)
            return true;
    return false;
}

bool iron_stdlib_private_object(const char *object) {
    if (!object) return false;
    for (int i = 0; k_private_fields[i].object; i++)
        if (strcmp(k_private_fields[i].object, object) == 0) return true;
    return false;
}

static bool library_file(const char *file) {
    return file && iron_stdlib_origin_classify(file) == 1 &&
           !iron_origin_is_library_stub(file);
}

bool iron_stdlib_private_crossing(const char *decl_file, const char *use_file) {
    if (iron_stdlib_origin_classify(NULL) < 0) return false;
    return library_file(decl_file) && use_file && !library_file(use_file);
}
