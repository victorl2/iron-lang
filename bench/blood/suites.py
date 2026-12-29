"""The suites of bench/blood: their programs and their workloads.

A program has one entry, whatever it is run on:

  role     iron, blood, reference (the library or tool Blood compares itself
           with) or control (the same program written in Blood, where Blood's
           own is a general tool; Iron's program over the C of its standard
           library, where that has both)
  written_in  what the code that does the work is written in. For Iron it is
              given for each workload, with the files, in HOT_PATHS

Paths are relative to the work directory. A workload names its reference first.
"""
IRON_SAFE, IRON_UNCHECKED, RUNTIME_C = "iron-safe", "iron-unchecked", "runtime-c"

# What the measured work of an Iron program is written in, from the source of
# the functions its time is spent in. It is "iron-safe" only when they are Iron
# without unchecked constructs, "iron-unchecked" when they are Iron with them,
# and "runtime-c" as soon as one of them is C of the runtime or of the standard
# library, however little Iron calls it. A change that moves such work into
# Iron changes the entry here.
_JSON_C = (RUNTIME_C, ["src/stdlib/iron_json.c"])
_COMPRESS = (IRON_SAFE, ["src/stdlib/compress.iron"])
_PNG = (IRON_SAFE, ["src/stdlib/image_png.iron", "src/stdlib/image.iron", "src/stdlib/compress.iron"])
_JPEG = (IRON_SAFE, ["src/stdlib/image_jpeg.iron"])
_WEBP = (IRON_SAFE, ["src/stdlib/image_webp.iron"])
_SEARCH = (IRON_SAFE, ["bench/blood/log_search.iron"])
_TO_FLOAT = (IRON_SAFE, ["src/stdlib/float_text.iron"])
HOT_PATHS = {
    "log-regex": _SEARCH, "log-count": _SEARCH, "json-filter": _JSON_C, "floats-canada": _TO_FLOAT,
    "stream-twitter": _JSON_C, "stream-citm_catalog": _JSON_C, "stream-canada": _JSON_C, "stream-gsoc-2018": _JSON_C,
    "decompress": _COMPRESS, "compress-1": _COMPRESS, "compress-6": _COMPRESS, "compress-9": _COMPRESS,
    "lz4-block-decompress": _COMPRESS, "lz4-block-compress": _COMPRESS,
    "lz4-frame-decompress": _COMPRESS, "lz4-frame-compress": _COMPRESS,
    "png-photo-decode": _PNG, "png-ui-decode": _PNG, "png-photo-encode": _PNG, "png-ui-encode": _PNG,
    "jpeg-420-decode": _JPEG, "jpeg-444-decode": _JPEG, "jpeg-420-encode": _JPEG, "jpeg-444-encode": _JPEG,
    "webp-photo-decode": _WEBP, "webp-ui-decode": _WEBP, "webp-ui-encode": _WEBP,
}


def tier(role, written_in):
    """By the rules of Blood's METHODOLOGY.md: no unsafe and no foreign code in
    the timed work, or else unchecked."""
    if role == "reference":
        return "unchecked"
    return "idiomatic-safe" if written_in in (IRON_SAFE, "Blood") else "unchecked"


def hot_path(program, workload_id):
    if program["role"] == "iron":
        written_in, files = HOT_PATHS[workload_id]
        return {"written_in": written_in, "files": list(files)}
    return {"written_in": program["language"], "files": []}


SILESIA = [f"data/silesia/{n}" for n in
           ("dickens", "mozilla", "mr", "nci", "ooffice", "osdb", "reymont", "samba", "sao", "webster", "x-ray", "xml")]
LOG, ARRAY, FLOATS = "data/log50m.txt", "data/array15m.json", "data/canada.txt"
SLOW = "svc-(0[0-9]|1[0-5]).*ms=[89][0-9]{2}"
FAILED = ".[] | select(.status >= 500) | .id"



def program(name, role, language, binary, flags, allocator="system"):
    return {"name": name, "role": role, "language": language, "binary": f"bin/{binary}", "flags": flags, "allocator": allocator}


IRON_FLAGS = "ironc build --release --target-cpu={cpu}"


def iron(binary):
    return program("Iron", "iron", "Iron", binary, IRON_FLAGS)


def blood(name, binary, flags="--release", role="blood"):
    return program(name, role, "Blood", binary, f"blood build {flags}", "Blood's default")


def c_library(name, binary, flags, language="C"):
    return program(name, "reference", language, binary, flags)


def tool(name, binary, language):
    return program(name, "reference", language, binary, "prebuilt")


def workload(name, title, inputs, commands, repeat=1, caveats=()):
    return {"id": name, "title": title, "inputs": inputs, "repeat": repeat, "commands": commands, "caveats": list(caveats)}


def zlib_workload(name, title, iters, level, mode):
    # Compression drops the archives ("-"); decompression reads those build.sh wrote.
    def run(binary, archives):
        return [binary, mode, str(iters), str(level), "-" if mode.endswith("c") else archives, *SILESIA]
    return workload(name, title, SILESIA, {
        "libdeflate": run("bin/zlib-libdeflate", "archives"),
        "blood": run("bin/zlib-blood", "archives"),
        "iron": run("bin/iron_zlib_files", "archives"),
        "iron-c": [a if a != mode else mode + "s" for a in run("bin/iron_zlib_files", "archives")],
    }, iters)


def lz4_workload(name, title, iters, mode):
    # The iterations are those of Blood's run.sh; decompression reads what
    # liblz4 wrote.
    archives = "lz4" if mode.endswith("d_pre") else "-"
    return workload(name, title, SILESIA, {
        p: [binary, mode, str(iters), archives, *SILESIA]
        for p, binary in (("liblz4", "bin/lz4-c"), ("blood", "bin/lz4-blood"), ("iron", "bin/iron_lz4_files"))}, iters)


def image_workload(name, title, iters, file, reference, modes, caveats=()):
    # The passes are those of Blood's run.sh; it has none for the screenshot as
    # PNG that is written and for JPEG in 4:4:4, which it only compares.
    theirs, iron_mode = modes
    path = f"image/{file}"
    return workload(name, title, [path], {
        reference: ["bin/image-c", theirs, str(iters), "-", path],
        "blood": ["bin/image-blood", theirs, str(iters), "-", path],
        "iron": ["bin/iron_image_files", iron_mode, str(iters), path],
    }, iters, caveats)


SINGLE_PURPOSE = "Iron's program does this one job; the reference is a general tool that reads its pattern or filter when it starts"
JSON_DOCUMENTS = (("twitter", 80), ("citm_catalog", 30), ("canada", 20), ("gsoc-2018", 20))

SUITES = {
    "cli-suite": {
        "title": "Command-line tools",
        "programs": {
            "ripgrep": tool("ripgrep", "rg", "Rust"),
            "jq": tool("jq", "jq", "C"),
            "bgrep": blood("bgrep", "bgrep"),
            "bjq": blood("bjq", "bjq"),
            "iron-search": iron("iron_log_search"),
            "iron-filter": iron("iron_json_filter"),
            "blood-same-program": blood("Blood, same program", "blood_controls", role="control"),
        },
        "workloads": [
            workload("log-regex", "Regular expression in a 50 MB log", [LOG], {
                "ripgrep": ["bin/rg", "--no-config", "-j1", SLOW, LOG],
                "bgrep": ["bin/bgrep", "--no-config", "-j1", SLOW, LOG],
                "iron-search": ["bin/iron_log_search", "slow", LOG],
                "blood-same-program": ["bin/blood_controls", "slow", LOG],
            }, caveats=[SINGLE_PURPOSE]),
            workload("log-count", "Lines with a word in a 50 MB log", [LOG], {
                "ripgrep": ["bin/rg", "--no-config", "-j1", "-c", "ERROR", LOG],
                "bgrep": ["bin/bgrep", "--no-config", "-j1", "-c", "ERROR", LOG],
                "iron-search": ["bin/iron_log_search", "count", "ERROR", LOG],
                "blood-same-program": ["bin/blood_controls", "count", "ERROR", LOG],
            }, caveats=[SINGLE_PURPOSE]),
            workload("json-filter", "Filter over 15 MB of JSON", [ARRAY], {
                "jq": ["bin/jq", "-r", FAILED, ARRAY],
                "bjq": ["bin/bjq", "-r", FAILED, ARRAY],
                "iron-filter": ["bin/iron_json_filter", ARRAY],
                "blood-same-program": ["bin/blood_controls", "filter", ARRAY],
            }, caveats=[SINGLE_PURPOSE]),
        ],
    },
    "float-url": {
        "title": "Parsing decimals",
        "programs": {
            "fast_float": c_library("fast_float", "float_fast_float", "-O3 -std=c++17 {march}", "C++"),
            "blood": blood("Blood", "float_blood_thin", "--release --lto=thin"),
            "iron": iron("iron_floats"),
        },
        "workloads": [
            workload("floats-canada", "111,126 decimals of canada.txt", [FLOATS], {
                "fast_float": ["bin/float_fast_float", "--iters", "20", FLOATS],
                "blood": ["bin/float_blood_thin", "--iters", "20", FLOATS],
                "iron": ["bin/iron_floats", FLOATS, "20"],
            }, 20, ["Iron splits the file into Strings once and parses those; the others keep one buffer and views of it"]),
        ],
    },
    "json": {
        "title": "Reading JSON as a stream",
        "programs": {
            "simdjson": c_library("simdjson On-Demand", "simdjson_bench", "-O3 -std=c++17 -flto=thin -DSIMDJSON_EXCEPTIONS=0 {march}", "C++"),
            "blood": blood("Blood", "blood-json-thin", "--release --lto=thin"),
            "iron": iron("iron_json_stream"),
        },
        "workloads": [
            workload(f"stream-{name}", f"{name}.json", [f"data/{name}.json"], {
                "simdjson": ["bin/simdjson_bench", "ondemand-reuse", f"data/{name}.json", str(iters)],
                "blood": ["bin/blood-json-thin", "pull", f"data/{name}.json", str(iters)],
                "iron": ["bin/iron_json_stream", f"data/{name}.json", str(iters)],
            }, iters) for name, iters in JSON_DOCUMENTS
        ],
    },
    "zlib": {
        "title": "Deflate on whole buffers",
        "programs": {
            "libdeflate": c_library("libdeflate", "zlib-libdeflate", "-O3 -DNDEBUG {march}"),
            "blood": blood("Blood", "zlib-blood"),
            "iron": iron("iron_zlib_files"),
            "iron-c": program("Iron, Zlib in C", "control", "C", "iron_zlib_files", IRON_FLAGS),
        },
        "workloads": [
            zlib_workload("decompress", "Decompress the Silesia corpus", 3, 6, "zd"),
            zlib_workload("compress-1", "Compress the Silesia corpus, level 1", 1, 1, "zc"),
            zlib_workload("compress-6", "Compress the Silesia corpus, level 6", 1, 6, "zc"),
            zlib_workload("compress-9", "Compress the Silesia corpus, level 9", 1, 9, "zc"),
        ],
    },
    "lz4": {
        "title": "LZ4 on whole buffers",
        "programs": {
            "liblz4": c_library("liblz4", "lz4-c", "-O3 -DNDEBUG {march}"),
            "blood": blood("Blood", "lz4-blood"),
            "iron": iron("iron_lz4_files"),
        },
        "workloads": [
            lz4_workload("lz4-block-decompress", "Decompress the Silesia corpus, blocks", 10, "bd_pre"),
            lz4_workload("lz4-block-compress", "Compress the Silesia corpus to blocks", 3, "bc"),
            lz4_workload("lz4-frame-decompress", "Decompress the Silesia corpus, frames", 5, "fd_pre"),
            lz4_workload("lz4-frame-compress", "Compress the Silesia corpus to frames", 2, "fc"),
        ],
    },
    "image": {
        "title": "Pictures of 3840 x 2160",
        "programs": {
            "libpng": c_library("libpng", "image-c", "-O3 -DNDEBUG {march}"),
            "libjpeg-turbo": c_library("libjpeg-turbo", "image-c", "-O3 -DNDEBUG {march}"),
            "libwebp": c_library("libwebp", "image-c", "-O3 -DNDEBUG {march}"),
            "blood": blood("Blood", "image-blood"),
            "iron": iron("iron_image_files"),
        },
        "workloads": [
            image_workload("png-photo-decode", "Decode a photo from PNG", 5, "photo_4k.png", "libpng", ("dec", "png")),
            image_workload("png-ui-decode", "Decode a screenshot from PNG", 5, "ui_4k.png", "libpng", ("dec", "png")),
            image_workload("png-photo-encode", "Encode a photo as PNG", 1, "photo_4k.rgba", "libpng", ("enc_png", "png-e")),
            image_workload("png-ui-encode", "Encode a screenshot as PNG", 1, "ui_4k.rgba", "libpng", ("enc_png", "png-e")),
            image_workload("jpeg-420-decode", "Decode a photo from JPEG, 4:2:0", 10, "photo_4k_420_q85.jpg", "libjpeg-turbo", ("dec_lossy", "jpeg")),
            image_workload("jpeg-444-decode", "Decode a photo from JPEG, 4:4:4", 10, "photo_4k_444_q85.jpg", "libjpeg-turbo", ("dec_lossy", "jpeg")),
            image_workload("jpeg-420-encode", "Encode a photo as JPEG, 4:2:0", 10, "photo_4k.rgba", "libjpeg-turbo", ("enc_jpg420_85", "jpeg-e-420")),
            image_workload("jpeg-444-encode", "Encode a photo as JPEG, 4:4:4", 10, "photo_4k.rgba", "libjpeg-turbo", ("enc_jpg85", "jpeg-e-444")),
            image_workload("webp-photo-decode", "Decode a photo from lossy WebP", 5, "photo_4k_vp8_q80.webp", "libwebp", ("dec_lossy", "webp")),
            image_workload("webp-ui-decode", "Decode a screenshot from lossless WebP", 10, "ui_4k_vp8l.webp", "libwebp", ("dec", "webp-l")),
            image_workload("webp-ui-encode", "Encode a screenshot as lossless WebP", 5, "ui_4k.rgba", "libwebp", ("enc_webp", "webp-e")),
        ],
    },
}
