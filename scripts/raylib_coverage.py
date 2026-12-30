#!/usr/bin/env python3
"""Which functions of raylib.h the Iron binding reaches, and which it does not.

Reads the public API of the vendored raylib (every `RLAPI` declaration of
src/vendor/raylib/raylib.h, under the section comments of that header) and
the shims of src/stdlib/iron_raylib.c, and counts a raylib function as bound
when a shim calls it or its form in OWN_FORM, or when a shim of the same name
or the one in OWN_NAME implements it itself (the text helpers do: raylib's
return pointers into shared buffers). Writes docs/dev/raylib-coverage.md.

  scripts/raylib_coverage.py --write   rewrite the document
  scripts/raylib_coverage.py --check   fail when the document is out of date
                                       (test_raylib_coverage_doc)

A function listed under "Not bound, on purpose" in this script, with the
reason, is counted apart from one that is simply missing.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HEADER = ROOT / "src/vendor/raylib/raylib.h"
SHIM = ROOT / "src/stdlib/iron_raylib.c"
BINDING = ROOT / "src/stdlib/raylib.iron"
DOC = ROOT / "docs/dev/raylib-coverage.md"

# Not bound because Iron has its own way, or because the function cannot be
# given a safe Iron signature. Patterns are regular expressions on the name.
ON_PURPOSE = [
    (r"^(MemAlloc|MemRealloc|MemFree)$", "raw memory: Iron manages memory itself"),
    (r"^(TraceLog|SetTraceLogCallback)$", "printf-style variadic logging and its callback: use `println` and `import log`"),
    (r"^Set(LoadFileData|SaveFileData|LoadFileText|SaveFileText)Callback$", "C callbacks that replace raylib's file access"),
    (r"^(LoadFileData|UnloadFileData|SaveFileData|ExportDataAsCode|LoadFileText|UnloadFileText|SaveFileText)$",
     "raw file buffers: use `import io`"),
    (r"^Unload(ImageColors|ImagePalette|FontData|Codepoints|UTF8|WaveSamples|RandomSequence|ModelAnimations|DirectoryFiles|DroppedFiles)$",
     "frees a buffer the binding already copied into an Iron list or string"),
    (r"^TextFormat$", "variadic: use string interpolation, or `Text.format_i`, `format_f`, `format_s`"),
    (r"^(TextAppend|TextCopy)$", "write into a caller's C buffer: use Iron strings"),
    (r"^(CompressData|DecompressData|EncodeDataBase64|DecodeDataBase64|ComputeCRC32|ComputeMD5|ComputeSHA1|ComputeSHA256)$",
     "raw buffers: use `import encoding` and `import crypto`"),
    (r"^GetWindowHandle$", "returns the platform's raw window pointer"),
    (r"^(GetPixelColor|SetPixelColor)$",
     "read and write a pixel through a raw address: use `Image.get_color` and `Image.draw_pixel`"),
    (r"^(LoadVrStereoConfig|UnloadVrStereoConfig|BeginVrStereoMode|EndVrStereoMode)$", "VR stereo rendering"),
    (r"AutomationEvent", "raylib's input recording and replay"),
    (r"^(SwapScreenBuffer|PollInputEvents)$", "custom frame control: `Draw.end()` does both"),
    (r"^(FileRename|FileRemove|FileCopy|FileMove)$",
     "the standard library has them, with an error that says what failed: `IO.move_file`, `delete_file` and `copy_file`"),
    (r"^(FileTextReplace|FileTextFindIndex)$",
     "a whole file read for one text operation: `IO.read_file`, then `replace` or `index_of`, and `IO.write_file`"),
    (r"^(LoadFileData|SaveFileData|LoadFileText|SaveFileText|FileExists|DirectoryExists|GetFileLength|GetFileModTime|GetFileExtension|GetFileName|GetDirectoryPath|GetPrevDirectoryPath|MakeDirectory|LoadDirectoryFiles|LoadDirectoryFilesEx|GetDirectoryFileCount|GetDirectoryFileCountEx)$",
     "the standard library has them, with an error that says what failed: `IO.read_file`, `write_file`, `file_exists`, `is_dir`, `file_info`, `extension`, `basename`, `dirname`, `create_dir` and `list_files`"),
    (r"^(LoadTextLines|UnloadTextLines)$", "lines in raylib's own memory: use `text.split`, or `IO.read_lines` for a file"),
    (r"^(TextIsEqual|TextLength|TextSubtext|TextReplace|TextReplaceAlloc|TextJoin|TextSplit|TextToUpper|TextToLower|TextToInteger|TextToFloat)$",
     "an operation of an Iron string: `==`, `byte_len`, `byte_slice`, `replace`, `join`, `split`, `upper`, `lower`, `to_int` and `to_float`"),
    (r"^(TextRemoveSpaces|GetTextBetween|TextReplaceBetween|TextReplaceBetweenAlloc)$",
     "one or two calls on an Iron string, which has no fixed buffer to fit: `replace`, `index_of` and `substring`"),
    (r"^(SetShapesTexture|GetShapesTexture|GetShapesTextureRectangle)$",
     "raylib would go on drawing every shape with a texture after the program unloaded it, and give it back as if it were a second one to unload"),
]

# A function the binding implements itself under another name, and the shim.
OWN_NAME = {
    "GetFileNameWithoutExt": "Iron_files_stem",
    "GetWorkingDirectory": "Iron_files__working_directory",
    "GetApplicationDirectory": "Iron_files__application_directory",
    "DecompressData": "Iron_files__decompress",
    # raylib has a second form without its limit of 1024 bytes. An Iron
    # string never had it.
    "TextInsertAlloc": "Iron_text_insert",
}

# The form of a function that the vendored raudio.c adds for the binding: the
# same registration with a closure's environment (#1924). A shim that calls it
# binds the function.
OWN_FORM = {
    "SetAudioStreamCallback": "SetAudioStreamContextCallback",
    "AttachAudioStreamProcessor": "AttachAudioContextProcessor",
    "AttachAudioMixedProcessor": "AttachAudioContextProcessor",
}

# Called by the shims for their own use, which does not make them a program's.
FOR_ITSELF = {"SetLoadFileDataCallback", "SetSaveFileDataCallback",
              "SetLoadFileTextCallback", "SetSaveFileTextCallback"}


def sections_and_functions():
    section, out = "", []
    module = ""
    for line in HEADER.read_text().splitlines():
        m = re.match(r"^// (.*) \(Module: (\w+)\)", line)
        if m:
            module = m.group(2)
            section = m.group(1)
            continue
        m = re.match(r"^// ([A-Z][^\n]*functions[^\n]*|[A-Z][^\n]*functionality[^\n]*)$", line)
        if m and not line.startswith(("// NOTE", "// WARNING")):
            section = m.group(1).rstrip(".")
            continue
        m = re.match(r"^RLAPI\s+.*?\b(\w+)\s*\((.*)\)\s*;", line)
        if m:
            proto = re.sub(r"\s*//.*$", "", line[len("RLAPI"):]).strip()
            out.append((module or "core", section, m.group(1), proto))
    return out


def main():
    mode = sys.argv[1] if len(sys.argv) > 1 else "--check"
    functions = sections_and_functions()
    shim = re.sub(r"/\*.*?\*/", "", SHIM.read_text(), flags=re.S)
    shim = re.sub(r"//[^\n]*", "", shim)
    called = set(re.findall(r"\b([A-Z][A-Za-z0-9]+)\s*\(", shim))
    # What starts with `_` is the C part of a method written in Iron.
    methods = len(re.findall(r"^    (?:readonly\s+|static\s+)*func\s+[a-z]\w*\(.*\{\s*\}?\s*$",
                             BINDING.read_text(), re.M))
    # A shim named like the raylib function, with at most the type added
    # (TextToUpper and Iron_text_to_upper, LoadUTF8 and Iron_text_load_utf8).
    # The C part of a method written in Iron has two underscores.
    shim_tokens = [sorted(filter(None, sym.split("_")[1:])) for sym in
                   set(re.findall(r"\b(Iron_[a-z0-9]+_[a-z0-9_]+)\s*\(", shim))]

    def tokens(name):
        name = name.replace("UTF8", "Utf8")
        return sorted(t.lower() for t in re.findall(r"[A-Z][a-z0-9]*", name))

    def implemented(name):
        if name in OWN_NAME:
            return re.search(r"\b%s\s*\(" % OWN_NAME[name], shim) is not None
        want = tokens(name)
        for have in shim_tokens:
            if have == want:
                return True
            if len(have) == len(want) + 1:
                rest = list(have)
                if all(t in rest and not rest.remove(t) for t in want):
                    return True
        return False

    bound, missing, purpose = [], [], []
    for module, section, name, proto in functions:
        if (name in called and name not in FOR_ITSELF) or OWN_FORM.get(name) in called or implemented(name):
            bound.append((module, section, name, proto))
            continue
        for pattern, reason in ON_PURPOSE:
            if re.search(pattern, name):
                purpose.append((module, section, name, proto, reason))
                break
        else:
            missing.append((module, section, name, proto))
    lines = [
        "# raylib API coverage of the binding",
        "",
        "<!-- Generated by scripts/raylib_coverage.py --write; test_raylib_coverage_doc",
        "     fails when it is out of date. Do not edit by hand. -->",
        "",
        "The vendored raylib (`src/vendor/raylib/raylib.h`) declares %d public functions."
        % len(functions),
        "A function counts as bound when a shim of `src/stdlib/iron_raylib.c` calls it;",
        "the binding (`src/stdlib/raylib.iron`) declares %d methods, which also cover" % methods,
        "raymath and helpers that have no single raylib function behind them.",
        "",
        "| | functions |",
        "|---|---|",
        "| bound | %d |" % len(bound),
        "| not bound, on purpose | %d |" % len(purpose),
        "| not bound | %d |" % len(missing),
        "",
        "raygui is not vendored and not bound: there is no immediate-mode widget",
        "library in the binding. `examples/trading_ui` builds its table, buttons and",
        "text field from `Draw`, `Mouse` and `Keyboard`.",
        "",
        "`rlgl.h` (raylib's low-level OpenGL layer) and `rcamera.h` beyond",
        "`Camera3D.update` and `update_pro` are not bound either.",
        "",
        "## Per module",
        "",
        "| module | declared | bound | on purpose | not bound |",
        "|---|---|---|---|---|",
    ]
    modules = []
    for module, _, _, _ in functions:
        if module not in modules:
            modules.append(module)
    for module in modules:
        lines.append("| %s | %d | %d | %d | %d |" % (
            module,
            sum(1 for f in functions if f[0] == module),
            sum(1 for f in bound if f[0] == module),
            sum(1 for f in purpose if f[0] == module),
            sum(1 for f in missing if f[0] == module)))
    lines += ["", "## Not bound", ""]
    if not missing:
        lines.append("None: every function that is not bound has its reason below.")
    last = None
    for module, section, name, proto in missing:
        head = "%s: %s" % (module, section)
        if head != last:
            lines += ["", "### " + head, ""]
            last = head
        lines.append("- `%s`" % proto)
    lines += ["", "## Not bound, on purpose", ""]
    for pattern, reason in ON_PURPOSE:
        names = [f[2] for f in purpose if f[4] == reason]
        if names:
            lines.append("- %s: %s." % (", ".join("`%s`" % n for n in names), reason))
    text = "\n".join(lines) + "\n"
    if mode == "--write":
        DOC.write_text(text)
        print("wrote %s: %d declared, %d bound, %d on purpose, %d not bound" % (
            DOC.relative_to(ROOT), len(functions), len(bound), len(purpose), len(missing)))
        return 0
    if not DOC.exists() or DOC.read_text() != text:
        print("docs/dev/raylib-coverage.md is out of date: run scripts/raylib_coverage.py --write")
        return 1
    if missing:
        print("bind these, or give the reason in ON_PURPOSE: " + ", ".join(f[2] for f in missing))
        return 1
    print("raylib coverage: %d declared, %d bound, %d on purpose, %d not bound" % (
        len(functions), len(bound), len(purpose), len(missing)))
    print("raylib_coverage OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
