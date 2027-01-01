"""The suites of bench/blood: their programs and their workloads.

A program has one entry, whatever it is run on:

  role     iron, blood, reference (the library or tool Blood compares itself
           with) or control (another program beside them: the same one written
           in Blood where Blood's own is a general tool, or in a further language;
           or Iron's program over the C of its standard library, where that
           has both)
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
_JSON_C = (RUNTIME_C, ["src/stdlib/iron_json.c"])            # makes the strings; the steps are Iron
_JSON = (IRON_SAFE, ["src/stdlib/json.iron", "src/stdlib/kernels/json.iron", "src/stdlib/float_text.iron"])   # a document of numbers
_COMPRESS = (IRON_SAFE, ["src/stdlib/compress.iron"])
_PNG = (IRON_SAFE, ["src/stdlib/image_png.iron", "src/stdlib/image.iron", "src/stdlib/compress.iron"])
_JPEG = (IRON_SAFE, ["src/stdlib/image_jpeg.iron"])
_WEBP = (IRON_SAFE, ["src/stdlib/image_webp.iron"])
_CSV = (IRON_SAFE, ["src/stdlib/csv.iron"])
_LZ4 = (IRON_SAFE, ["src/stdlib/compress.iron"])
_THREADS_C = (RUNTIME_C, ["src/runtime/iron_threads.c", "src/runtime/iron_os.c"])   # tasks, pools, channels, locks
_SEARCH = (IRON_SAFE, ["bench/blood/log_search.iron"])
_REGEX = (IRON_SAFE, ["src/stdlib/regex_search.iron", "src/stdlib/regex_engine.iron", "bench/blood/log_search.iron"])
_TO_FLOAT = (IRON_SAFE, ["src/stdlib/float_text.iron"])
HOT_PATHS = {
    "log-regex": _REGEX, "log-count": _SEARCH, "json-filter": _JSON_C, "floats-canada": _TO_FLOAT,
    "stream-twitter": _JSON_C, "stream-citm_catalog": _JSON_C, "stream-canada": _JSON, "stream-gsoc-2018": _JSON_C,
    "typed-twitter": _JSON_C, "typed-citm_catalog": _JSON_C, "typed-canada": _JSON,
    "decompress": _COMPRESS, "compress-1": _COMPRESS, "compress-6": _COMPRESS, "compress-9": _COMPRESS,
    "lz4-block-decompress": _COMPRESS, "lz4-block-compress": _COMPRESS,
    "lz4-frame-decompress": _COMPRESS, "lz4-frame-compress": _COMPRESS,
    **{f"1brc-{row}": (IRON_SAFE, ["bench/blood/one_billion_rows.iron"]) for row in ("10m-1", "10m-8", "1b-8")},
    "png-photo-decode": _PNG, "png-ui-decode": _PNG, "png-photo-encode": _PNG, "png-ui-encode": _PNG,
    "jpeg-420-decode": _JPEG, "jpeg-444-decode": _JPEG, "jpeg-420-encode": _JPEG, "jpeg-444-encode": _JPEG,
    "webp-photo-decode": _WEBP, "webp-ui-decode": _WEBP, "webp-ui-encode": _WEBP,
    **{f"sched-{row}": _THREADS_C for row in ("s1", "s2", "s3", "s4", "s5", "s6", "r1", "r2", "r3", "r4", "steady")},
    **{f"csv-{mode}-{name}": _CSV for mode in ("parse", "fnv", "sum", "count")
       for name in ("plain_ascii", "mixed_quotes", "heavy_escapes", "wide_50col", "unicode_utf8")},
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


def sched_workload(row, title, argument, caveats=()):
    # The arguments are the defaults of Blood's run.sh.
    return workload(f"sched-{row}", title, [], {
        p: [f"bin/{binary}", row, "8", argument]
        for p, binary in (("go", "sched-go"), ("c", "sched-c"), ("rust", "sched-rust"), ("blood", "sched-blood"), ("iron", "iron_scheduler"))},
        caveats=caveats)


def rows_workload(row, title, data, count, caveats=()):
    # Blood's program and the C one it is compared with take as many threads as
    # there are processors, so threads.py gives each program `count` of them.
    work = workload(f"1brc-{row}", title, [data], {
        "c": ["bin/1brc-c", data], "blood": ["bin/1brc-blood", data], "c-fastest": ["bin/1brc-c-fastest", data, str(count)],
        "iron": ["bin/iron_one_billion_rows", data, str(count)]}, caveats=caveats)
    return {**work, "threads": count, "answer": True}


CSV_TITLES = {"parse": "Every field of {}, its ends hashed", "fnv": "Every byte of {} hashed", "sum": "Every byte of {} added"}
CSV_FILES = ("plain_ascii", "mixed_quotes", "heavy_escapes", "wide_50col", "unicode_utf8")


def csv_workload(mode, name):
    file = f"data/csv/{name}.csv"
    if mode == "count":
        return workload(f"csv-count-{name}", f"Records and columns of {name}.csv", [file], {
            "rust-csv-cli": ["bin/csv_rust_cli", "count", file],
            "bcsv": ["bin/bcsv", "count", file],
            "iron-count": ["bin/iron_csv_count", file],
        }, caveats=["Iron's program does this one job; the others are general tools"])
    return workload(f"csv-{mode}-{name}", CSV_TITLES[mode].format(name + ".csv"), [file], {
        "rust-csv-core": ["bin/csv_rust_core", file, mode, "0", "10"],
        "blood-fold": ["bin/csv_blood_fold", file, mode, "0", "10", "--lazy"],
        "iron-fold": ["bin/iron_csv_fold", file, mode, "10"],
    }, 10, ["The time includes reading the file once"])


SINGLE_PURPOSE = "Iron's program does this one job; the reference is a general tool that reads its pattern or filter when it starts"
FIXED_PATTERN = "Iron's program compiles the pattern when it starts, as the reference does, but the pattern is a constant and there are no options"
JSON_DOCUMENTS = (("twitter", 80), ("citm_catalog", 30), ("canada", 20), ("gsoc-2018", 20))
# What the programs call the documents that they read into objects.
TYPED = {"twitter": "twitter", "citm_catalog": "citm", "canada": "canada"}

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
            }, caveats=[FIXED_PATTERN]),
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
    "csv": {
        "title": "Reading CSV",
        "programs": {
            "rust-csv-core": program("csv-core", "reference", "Rust", "csv_rust_core", "cargo build --release (thin LTO, {cpu})"),
            "blood-fold": blood("Blood fold_all", "csv_blood_fold", "--release --lto=thin"),
            "iron-fold": iron("iron_csv_fold"),
            "rust-csv-cli": program("csv crate", "reference", "Rust", "csv_rust_cli", "cargo build --release (thin LTO, {cpu})"),
            "bcsv": blood("bcsv", "bcsv", "--release --lto=thin"),
            "iron-count": iron("iron_csv_count"),
        },
        "workloads": [csv_workload(mode, name) for mode in ("parse", "fnv", "sum", "count") for name in CSV_FILES],
    },
    "json-typed": {
        "title": "Reading JSON into objects",
        "programs": {
            "yyjson": c_library("yyjson, fields taken from its tree", "yyjson_bench", "-O3 -flto=thin {march}"),
            "blood": blood("Blood", "blood-json-thin", "--release --lto=thin"),
            "iron": iron("iron_json_typed"),
        },
        "workloads": [
            workload(f"typed-{name}", f"{name}.json", [f"data/{name}.json"], {
                "yyjson": ["bin/yyjson_bench", f"typed-{TYPED[name]}", f"data/{name}.json", str(iters)],
                "blood": ["bin/blood-json-thin", f"typed-{TYPED[name]}", f"data/{name}.json", str(iters)],
                "iron": ["bin/iron_json_typed", TYPED[name], f"data/{name}.json", str(iters)],
            }, iters, ["The reference parses a tree and takes the fields from it, with the strings left where they are; "
                       "Iron and Blood make the objects and copy the strings"])
            for name, iters in JSON_DOCUMENTS if name in TYPED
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
    "1brc": {
        "title": "The one billion row challenge",
        "threads": True,        # as the scheduler suite
        "programs": {
            "c": program("C, Blood's reference", "reference", "C", "1brc-c", "-O3 -flto -pthread {march}"),
            "blood": blood("Blood", "1brc-blood", "--release --lto=thin"),
            "c-fastest": program("C, austindonisan/1brc", "control", "C", "1brc-c-fastest", "-std=c17 -Ofast {march}"),
            "iron": iron("iron_one_billion_rows"),
        },
        "workloads": [
            rows_workload("10m-1", "10 million rows, one thread", "data/1brc-10m.txt", 1),
            rows_workload("10m-8", "10 million rows, eight threads", "data/1brc-10m.txt", 8),
            rows_workload("1b-8", "One billion rows, eight threads", "data/1brc-1b.txt", 8),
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
    "scheduler": {
        "title": "Tasks on eight threads",
        "threads": True,        # measured by threads.py; there is no receipt yet, see METHOD.md
        "programs": {
            "go": program("Go", "reference", "Go", "sched-go", "GOAMD64=v3 go build -trimpath -buildvcs=false"),
            "c": program("C, pthreads", "control", "C", "sched-c", "-std=c11 -D_GNU_SOURCE -O3 -pthread {march}"),
            "rust": program("Rust, tokio and rayon", "control", "Rust", "sched-rust", "cargo build --release --locked, -C target-cpu={cpu}"),
            "blood": blood("Blood", "sched-blood"),
            "iron": iron("iron_scheduler"),
        },
        "workloads": [
            sched_workload("s1", "Start and join 128 threads of control", "128"),
            sched_workload("s2", "A balanced tree of 75,024 tasks", "bal:24"),
            sched_workload("s3", "Jobs that take one of 64 locks", "64:1:8"),
            sched_workload("s4", "Many senders and receivers on a channel of 64", "mpmc:64"),
            sched_workload("s5", "200 batches of jobs, three levels deep", "200:3"),
            sched_workload("s6", "Jobs of very different length", "99"),
            sched_workload("r1", "256 connections, 8 rounds of one token on each", "256:8"),
            sched_workload("r2", "64 tasks that sleep and wake", "64:4"),
            sched_workload("r3", "Work in the background and requests at fixed times", "4:15000000:16:50"),
            sched_workload("r4", "50,000 small jobs submitted by one thread", "50000"),
            sched_workload("steady", "4,000 ticks a second on 4 threads", "4000:4", ["The rate is given: the time says nothing, the lag (p99) does"]),
        ],
    },
}
