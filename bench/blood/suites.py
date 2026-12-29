"""The suites of bench/blood: their programs and their workloads.

A program has one entry, whatever it is run on:

  role     iron, blood, reference (the library or tool Blood compares itself
           with) or control (the same program written in Blood, where Blood's
           own is a general tool)
  written_in  what the code that does the work is written in. For Iron it is
              given for each workload, with the files, in HOT_PATHS

Paths are relative to the work directory. A workload names its reference first.
"""
import platform

IRON_SAFE, IRON_UNCHECKED, RUNTIME_C = "iron-safe", "iron-unchecked", "runtime-c"

# What the measured work of an Iron program is written in, from the source of
# the functions its time is spent in. It is "iron-safe" only when they are Iron
# without unchecked constructs, "iron-unchecked" when they are Iron with them,
# and "runtime-c" as soon as one of them is C of the runtime or of the standard
# library, however little Iron calls it. A change that moves such work into
# Iron changes the entry here.
_JSON_C = (RUNTIME_C, ["src/stdlib/iron_json.c"])
_GZIP_C = (RUNTIME_C, ["src/stdlib/iron_compress_zlib.c", "src/stdlib/iron_compress_inffast.c"])
_TEXT_C = (RUNTIME_C, ["src/runtime/iron_string.c"])   # the check and count of the characters of what was read
_CSV = (IRON_SAFE, ["src/stdlib/csv.iron"])
HOT_PATHS = {
    "log-regex": _TEXT_C, "log-count": _TEXT_C, "json-filter": _JSON_C, "floats-canada": _TEXT_C,
    "stream-twitter": _JSON_C, "stream-citm_catalog": _JSON_C, "stream-canada": _JSON_C, "stream-gsoc-2018": _JSON_C,
    "decompress": _GZIP_C, "compress-1": _GZIP_C, "compress-6": _GZIP_C, "compress-9": _GZIP_C,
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


def iron(binary):
    return program("Iron", "iron", "Iron", binary, "ironc build --release --target-cpu={cpu}")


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
        "iron": [a if a != mode else mode[-1] for a in run("bin/iron_gzip_files", "archives")],
    }, iters, ["Iron reads and writes the gzip container (CRC-32), the others zlib (Adler-32); the deflate data is the same format"])


X86 = platform.machine() == "x86_64"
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
    avx2 = {"rust-avx2": ["bin/csv_rust_avx2", file, mode, "0", "10"]} if X86 else {}
    return workload(f"csv-{mode}-{name}", CSV_TITLES[mode].format(name + ".csv"), [file], {
        "rust-csv-core": ["bin/csv_rust_core", file, mode, "0", "10"],
        **avx2,
        "blood-fold": ["bin/csv_blood_fold", file, mode, "0", "10", "--lazy"],
        "iron-fold": ["bin/iron_csv_fold", file, mode, "10"],
    }, 10, ["The time includes reading the file once"])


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
    "csv": {
        "title": "Reading CSV",
        "programs": {
            "rust-csv-core": program("csv-core", "reference", "Rust", "csv_rust_core", "cargo build --release (thin LTO, {cpu})"),
            **({"rust-avx2": program("rust-avx2, unchecked", "reference", "Rust", "csv_rust_avx2",
                                     "cargo build --profile maxopt (fat LTO, {cpu})", "mimalloc")} if X86 else {}),
            "blood-fold": blood("Blood fold_all", "csv_blood_fold", "--release --lto=thin"),
            "iron-fold": iron("iron_csv_fold"),
            "rust-csv-cli": program("csv crate", "reference", "Rust", "csv_rust_cli", "cargo build --release (thin LTO, {cpu})"),
            "bcsv": blood("bcsv", "bcsv", "--release --lto=thin"),
            "iron-count": iron("iron_csv_count"),
        },
        "workloads": [csv_workload(mode, name) for mode in ("parse", "fnv", "sum", "count") for name in CSV_FILES],
    },
    "zlib": {
        "title": "Deflate on whole buffers",
        "programs": {
            "libdeflate": c_library("libdeflate", "zlib-libdeflate", "-O3 -DNDEBUG {march}"),
            "blood": blood("Blood", "zlib-blood"),
            "iron": iron("iron_gzip_files"),
        },
        "workloads": [
            zlib_workload("decompress", "Decompress the Silesia corpus", 3, 6, "zd"),
            zlib_workload("compress-1", "Compress the Silesia corpus, level 1", 1, 1, "zc"),
            zlib_workload("compress-6", "Compress the Silesia corpus, level 6", 1, 6, "zc"),
            zlib_workload("compress-9", "Compress the Silesia corpus, level 9", 1, 9, "zc"),
        ],
    },
}
