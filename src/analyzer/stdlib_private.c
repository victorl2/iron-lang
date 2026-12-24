#include "analyzer/stdlib_private.h"

#include "hir/stdlib_origin.h"

#include <stddef.h>
#include <stdint.h>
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
    "__result_is_ok",
    "__result_is_err",
    "__result_value_or",
    "__result_expect",
    "__result_expect_owned",
    "__result_void_is_ok",
    "__result_void_is_err",
    "__result_void_expect",
    "__opt_take",
    "__opt_take_some",
    "__parse_error",
    "__int_to_int8",
    "__int_to_int8_or",
    "__uint_to_int8",
    "__uint_to_int8_or",
    "__int_to_int16",
    "__int_to_int16_or",
    "__uint_to_int16",
    "__uint_to_int16_or",
    "__int_to_int32",
    "__int_to_int32_or",
    "__uint_to_int32",
    "__uint_to_int32_or",
    "__int_to_int64",
    "__int_to_int64_or",
    "__uint_to_int64",
    "__uint_to_int64_or",
    "__int_to_int",
    "__int_to_int_or",
    "__uint_to_int",
    "__uint_to_int_or",
    "__int_to_uint8",
    "__int_to_uint8_or",
    "__uint_to_uint8",
    "__uint_to_uint8_or",
    "__int_to_uint16",
    "__int_to_uint16_or",
    "__uint_to_uint16",
    "__uint_to_uint16_or",
    "__int_to_uint32",
    "__int_to_uint32_or",
    "__uint_to_uint32",
    "__uint_to_uint32_or",
    "__int_to_uint64",
    "__int_to_uint64_or",
    "__uint_to_uint64",
    "__uint_to_uint64_or",
    "__int_to_uint",
    "__int_to_uint_or",
    "__uint_to_uint",
    "__uint_to_uint_or",
    "__io_error",
    "__tls_error",
    "DECIMAL_POW10",
    "__decimal_round_up",
    "__decimal_half",
    "__decimal_div_wide",
    "__decimal_shrink",
    "__decimal_places",
    "__TIME_NS_PER_SECOND",
    "__TIME_NS_PER_DAY",
    "__TIME_INT_MAX",
    "__TIME_OUT_OF_RANGE",
    "__TIME_FIRST",
    "__TIME_LAST",
    "__time_error",
    "__time_floor_div",
    "__time_floor_mod",
    "__time_is_leap",
    "__time_days_in_month",
    "__time_days_from_civil",
    "__time_civil_from_days",
    "__time_scan_digits",
    "__time_scan_date",
    "__time_scan_time",
    "__time_scan_offset",
    "__time_scan_date_time",
    "__time_instant_of",
    "__time_ns_of",
    "__time_push_padded",
    "__time_push_date",
    "__time_push_time",
    "__time_push_offset",
    "__tz_rule_instant",
    "__tz_interval",
    "__tz_later",
    "__TZ_RELEASE",
    "__TZ_ZONE_COUNT",
    "__tz_zone_name",
    "__tz_zone_range",
    "__tz_zone_rule",
    "__TZ_AT",
    "__TZ_OFFSET",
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
    { "FileHandle", "stamp" },
    { "Channel", "inner" },
    { "Decimal", "coefficient" },
    { "Decimal", "places" },
    { "Decimal", "negative" },
    { "Pool", "handle" },
    { "Hasher", "handle" },
    { "HttpServer", "stamp" },
    { "HttpConnection", "stamp" },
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
    { "MlGradScalerOwner", "raw" },
    { "MlGradScaler", "owner" },
    { "MlOutputArchiveOwner", "raw" },
    { "MlInputArchiveOwner", "raw" },
    { "MlOutputArchive", "owner" },
    { "MlInputArchive", "owner" },
    { "Mutex", "inner" },
    { "MutexGuard", "inner" },
    { "CompressReader", "handle" },
    { "CompressWriter", "handle" },
    { "MysqlConn", "handle" },
    { "MysqlPool", "handle" },
    { "MysqlResult", "handle" },
    { "MysqlStmt", "handle" },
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
    { "StringBuilder", "length" },
    { "StringBuilder", "capacity" },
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

bool iron_stdlib_private_in_library(Iron_Span span, int user_start_line) {
    int origin = iron_stdlib_origin_classify(span.filename);
    if (origin >= 0)
        return origin == 1 && span.filename && !iron_origin_is_library_stub(span.filename);
    return user_start_line > 0 && span.line > 0 && span.line < (uint32_t)user_start_line;
}
