#!/usr/bin/env python3
"""Leak programs for the standard library modules (#1785).

The programs of leak_gen.py exercise the language: values created, copied,
stored and dropped. The ones here do the same for the modules a network
and file program is made of: files, sockets, HTTP, TLS, WebSocket, JSON,
time, URLs, digests and encodings, logging, the process environment and ml
tensors on the CPU. A program has the shape leak_run.py drives:

    prog ITERS [SCENARIO]
    LEAKRUN iters=N early=PAGES late=PAGES made=A dropped=B acc=C

(see leak_gen.py). Every scenario is a function `sN(i: Int) -> Int` that
does one operation of the module and leaves nothing alive when it returns:
what it opens it closes, what it starts it joins. A flat resident memory
and nothing lost under valgrind are the expected results.

    leak_modules.py --list              the program names
    leak_modules.py NAME                print the program NAME
    leak_modules.py --manifest NAME     its scenarios, as JSON
    leak_modules.py --prepare NAME DIR  write what NAME needs into DIR

The manifest names what a program needs to run in "needs":

    tmpdir   a scratch directory, given in the environment variable LEAK_TMP
             (the program uses /tmp without it). The files it writes there
             are named leak_<pid>_* and it removes them itself.
    tls      a certificate and its key, LEAK_TMP/leak_cert.pem and
             LEAK_TMP/leak_key.pem, for the name `localhost` and the
             address 127.0.0.1. `prepare(name, dir)` (or --prepare) makes
             them with the openssl command; without them the program's
             scenarios do nothing and it prints `LEAKSKIP no certificate`
             before its LEAKRUN line.
    ml       the ml backend package of the compiler (`ironc ml status`).
    net      loopback sockets. Listeners take the port the system gives
             them where the API tells the port (HTTP); TCP and UDP take one
             derived from the process id, different for any two processes
             alive at once, and search upwards from it for a free one (net
             tells no port of a socket it opened on port 0).

Servers: an HTTP, HTTPS or WebSocket scenario starts its server side as a
bound task (`val h = spawn("server") {...}`) for the one connection it
makes, and awaits the task before it returns. The listener is opened once,
by the initializer of a global of the program, and stays open until the
program exits: it is "still reachable" at exit, not lost. (In http_poller
a poller takes over the accepting of the listener, so each of its scenarios
opens and closes a poller of its own on the program's listener.) TCP and UDP need no
task: a connection to a listening loopback socket completes before it is
accepted, and a datagram waits in the receiver's buffer.

Scenarios marked slow (a wait for a timeout, a large file, a long
exchange) run once every `fast_per_slow` iterations of an "all" run.

Two things keep a run from passing without having tested anything. A
listener or a certificate that cannot be had makes a program print a line
starting with LEAKSKIP before its LEAKRUN line: its scenarios then ran
their failure paths only. (A listener is tried for a minute and a half: a
machine that just closed tens of thousands of loopback connections has no
free port until they leave TIME_WAIT.) And a server task whose client never
came, or a datagram that never arrived, adds one to `made`, so the run
fails with made != dropped; after 20 of them the program prints a line
starting with LEAKFAIL and exits with status 3. Every accept, read and
receive of the programs has a timeout (5 s at most), so no call blocks
for ever.

closed_handles is not a leak program in the strict sense: it closes
handles twice and uses them after the close, which the language allows
(a handle is a copyable value) and which must give errors, not memory
errors. It is kept apart because its failures end the process.
"""
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import leak_gen  # noqa: E402


class Module:
    def __init__(self, name, imports, decls, needs=(), fast_per_slow=None, rounds_divisor=1):
        self.name = name
        self.imports = list(imports)
        self.decls = decls.strip('\n')
        self.needs = list(needs)
        self.fast_per_slow = fast_per_slow or leak_gen.FAST_PER_SLOW
        # The runner gives this program its rounds divided by this: for a
        # program whose round is slow for a reason that has an issue.
        self.rounds_divisor = rounds_divisor
        self.scen = []      # (name, body, slow)
        self.guard = ''     # statements every scenario starts with
        self.after = ''     # statements run after every scenario

    def add(self, name, body, slow=False):
        assert all(name != s[0] for s in self.scen), name
        self.scen.append((name, self.guard + body.strip('\n'), slow))


MODS = {}
MODULES = []

# Programs that fail today, with the issue that says why. They are
# generated and can be run by name (`leak_run.py ... --kinds NAME`), and are
# left out of `--list` and of the runner's suites until the issue is fixed:
# take the entry out with the fix.
KNOWN_FAILING = {
}


def module(name, imports, decls='', needs=(), fast_per_slow=None, rounds_divisor=1):
    m = Module(name, imports, decls, needs, fast_per_slow, rounds_divisor)
    MODS[name] = m
    if name not in KNOWN_FAILING:
        MODULES.append(name)
    return m


PORT_DECLS = '''
-- Where this process looks for a port: below the range the system hands
-- out, away from the fixed ports of the other network tests (34xxx), and
-- different for any two processes alive at once (7919 and 20000 share no
-- factor), so that two programs run side by side never meet.
func first_port() -> Int {
    return 12000 + (OS.pid() * 7919) % 20000
}
'''

NEVER_CAME = '''-- A peer that never came (a timeout where a scenario expects a client or a
-- datagram): the scenario tested nothing. It counts as an object never
-- dropped, so the run fails with made != dropped, and after 20 of them
-- the program stops instead of waiting out a timeout for every iteration.
func never_came(what: String) {
    made.add(1)
    if made.get() - dropped.get() > 20 {
        println("LEAKFAIL {what}: the peer never came, 20 times; giving up")
        OS.exit(3)
    }
}
'''

# A scratch path of this process: several programs may share LEAK_TMP.
TMP_DECLS = '''
val TMP = OS.env_or("LEAK_TMP", "/tmp")

func tmp_path(name: String) -> String {
    return "{TMP}/leak_{OS.pid()}_{name}"
}
'''

# ------------------------------------------------------------------ files

FILES_DECLS = TMP_DECLS + '''
-- About `size` bytes of text in lines.
func payload(i: Int, size: Int) -> String {
    return "row {i} 0123456789 abcdefghijklmnopqrstuvwxyz\\n".repeat(size / 44 + 1)
}

-- A number for every IOError, reading what it holds.
func io_code(e: IOError) -> Int {
    match e {
        IOError.NotFound(path) -> return 1000 + path.len()
        IOError.PermissionDenied(path) -> return 2000 + path.len()
        IOError.IsDirectory(path) -> return 3000 + path.len()
        IOError.NotDirectory(path) -> return 4000 + path.len()
        IOError.AlreadyExists(path) -> return 5000 + path.len()
        IOError.InvalidPath(path) -> return 6000 + path.len()
        IOError.TooLarge(path, limit) -> return 7000 + path.len() + limit
        IOError.DiskFull(path, written) -> return 8000 + path.len() + written
        IOError.Closed(path) -> return 8500 + path.len()
        IOError.Changed(path) -> return 8600 + path.len()
        IOError.Unsupported(path) -> return 8700 + path.len()
        IOError.Other(path, errno, message) -> return 9000 + path.len() + errno + message.len()
    }
    return 0
}

func wr(path: String, content: String) -> Int {
    match IO.write_file(path, content) {
        Result.Ok(_) -> return 1
        Result.Err(e) -> return io_code(e)
    }
    return 0
}

func rm(path: String) -> Int {
    match IO.delete_file(path) {
        Result.Ok(_) -> return 1
        Result.Err(e) -> return io_code(e)
    }
    return 0
}

func rd(path: String) -> Int {
    match IO.read_file(path) {
        Result.Ok(t) -> return t.byte_len()
        Result.Err(e) -> return io_code(e)
    }
    return 0
}
'''

files = module('files', ['os'], FILES_DECLS, needs=['tmpdir'])

for label, size, slow in (('small', 40, False), ('page', 4096, False), ('large', 262144, True)):
    files.add('write_read_delete_%s' % label, '''
    val p = tmp_path("wr_%(label)s")
    var n = wr(p, payload(i, %(size)d))
    n += rd(p)
    return n + rm(p)
''' % dict(label=label, size=size), slow)
    files.add('overwrite_%s' % label, '''
    val p = tmp_path("ow_%(label)s")
    var n = wr(p, payload(i, %(size)d))
    n += wr(p, payload(i + 1, %(size)d / 2))
    n += wr(p, "")
    n += rd(p)
    return n + rm(p)
''' % dict(label=label, size=size), slow)
    files.add('append_%s' % label, '''
    val p = tmp_path("ap_%(label)s")
    var n = 0
    for k in range(3) {
        match IO.append_file(p, payload(i + k, %(size)d)) {
            Result.Ok(_) -> n += 1
            Result.Err(e) -> n += io_code(e)
        }
    }
    n += rd(p)
    return n + rm(p)
''' % dict(label=label, size=size), slow)
    files.add('copy_%s' % label, '''
    val p = tmp_path("cp_%(label)s")
    val q = tmp_path("cp_%(label)s_copy")
    var n = wr(p, payload(i, %(size)d))
    match IO.copy_file(p, q, false) {
        Result.Ok(bytes) -> n += bytes
        Result.Err(e) -> n += io_code(e)
    }
    match IO.copy_file(p, q, true) {
        Result.Ok(bytes) -> n += bytes
        Result.Err(e) -> n += io_code(e)
    }
    n += rd(q)
    return n + rm(p) + rm(q)
''' % dict(label=label, size=size), slow)
    files.add('move_%s' % label, '''
    val p = tmp_path("mv_%(label)s")
    val q = tmp_path("mv_%(label)s_moved")
    var n = wr(p, payload(i, %(size)d))
    match IO.move_file(p, q, false) {
        Result.Ok(_) -> n += 1
        Result.Err(e) -> n += io_code(e)
    }
    n += wr(p, "again")
    match IO.move_file(p, q, true) {
        Result.Ok(_) -> n += 1
        Result.Err(e) -> n += io_code(e)
    }
    n += rd(q)
    return n + rm(q)
''' % dict(label=label, size=size), slow)
    files.add('read_lines_%s' % label, '''
    val p = tmp_path("rl_%(label)s")
    var n = wr(p, payload(i, %(size)d))
    match IO.read_lines(p) {
        Result.Ok(lines) -> {
            n += lines.len()
            for line in lines {
                n += line.len()
            }
        }
        Result.Err(e) -> n += io_code(e)
    }
    return n + rm(p)
''' % dict(label=label, size=size), slow)
    files.add('read_file_max_%s' % label, '''
    val p = tmp_path("rm_%(label)s")
    var n = wr(p, payload(i, %(size)d))
    match IO.read_file_max(p, 1048576) {
        Result.Ok(t) -> n += t.byte_len()
        Result.Err(e) -> n += io_code(e)
    }
    match IO.read_file_max(p, 8) {
        Result.Ok(t) -> n += t.byte_len()
        Result.Err(e) -> n += io_code(e)
    }
    return n + rm(p)
''' % dict(label=label, size=size), slow)

files.add('binary_round_trip', '''
    val p = tmp_path("bin")
    val zero = String.from_byte(0)
    val data = "head" + zero + String.from_byte(255) + text(i) + zero + "tail"
    var n = wr(p, data)
    match IO.read_file(p) {
        Result.Ok(t) -> {
            if t == data {
                n += t.byte_len()
            }
        }
        Result.Err(e) -> n += io_code(e)
    }
    return n + rm(p)
''')
files.add('file_info_exists', '''
    val p = tmp_path("fi")
    var n = wr(p, text(i))
    match IO.file_info(p) {
        Result.Ok(info) -> {
            if info.exists and info.is_file and not info.is_dir {
                n += info.size + info.modified_unix % 2
            }
        }
        Result.Err(e) -> n += io_code(e)
    }
    return n + rm(p)
''')
files.add('file_info_missing', '''
    match IO.file_info(tmp_path("no_such_file_{i % 3}")) {
        Result.Ok(info) -> {
            if info.exists {
                return 1
            }
            return 2
        }
        Result.Err(e) -> return io_code(e)
    }
    return 0
''')
files.add('file_exists_is_dir', '''
    val p = tmp_path("ex")
    var n = wr(p, "x")
    if IO.file_exists(p) {
        n += 1
    }
    if IO.is_dir(TMP) {
        n += 1
    }
    if IO.is_dir(p) {
        n += 100
    }
    if IO.file_exists(tmp_path("absent")) {
        n += 100
    }
    return n + rm(p)
''')
files.add('create_list_delete_dir', '''
    val d = tmp_path("dir")
    var n = 0
    match IO.create_dir(d) {
        Result.Ok(_) -> n += 1
        Result.Err(e) -> n += io_code(e)
    }
    match IO.create_dir(d) {
        Result.Ok(_) -> n += 1
        Result.Err(e) -> n += io_code(e)
    }
    for k in range(4) {
        n += wr(IO.join_path(d, "entry_{k}.txt"), text(i + k))
    }
    match IO.list_files(d) {
        Result.Ok(names) -> {
            for name in names.split("\\n") {
                n += name.len()
            }
        }
        Result.Err(e) -> n += io_code(e)
    }
    for k in range(4) {
        n += rm(IO.join_path(d, "entry_{k}.txt"))
    }
    return n + rm(d)
''')
files.add('list_files_tmp', '''
    match IO.list_files(TMP) {
        Result.Ok(names) -> return names.len()
        Result.Err(e) -> return io_code(e)
    }
    return 0
''')
files.add('filehandle_open_close', '''
    val p = tmp_path("fh")
    var n = 0
    match FileHandle.open(p, OpenMode.ReadWrite) {
        Result.Ok(h) -> {
            n += h.fd % 2 + 1
            h.close()
            h.close()
        }
        Result.Err(e) -> n += io_code(e)
    }
    return n + rm(p)
''')
files.add('filehandle_open_drop', '''
    val p = tmp_path("fhd")
    var n = wr(p, text(i))
    match FileHandle.open(p, OpenMode.ReadWrite) {
        Result.Ok(h) -> n += h.fd % 2 + 1
        Result.Err(e) -> n += io_code(e)
    }
    return n + rm(p)
''')
files.add('filehandle_two_open', '''
    val p = tmp_path("fh2")
    var n = wr(p, text(i))
    val a = FileHandle.open(p, OpenMode.ReadWrite)
    val b = FileHandle.open(p, OpenMode.ReadWrite)
    if a.is_ok() and b.is_ok() {
        n += 1
    }
    return n + rm(p)
''')
files.add('filehandle_open_missing_dir', '''
    match FileHandle.open(tmp_path("no_dir/inside.txt"), OpenMode.ReadWrite) {
        Result.Ok(h) -> return 1
        Result.Err(e) -> return io_code(e)
    }
    return 0
''')
files.add('read_missing_file', '''
    return rd(tmp_path("missing_{i % 5}.txt"))
''')
files.add('read_lines_missing_file', '''
    match IO.read_lines(tmp_path("missing_lines.txt")) {
        Result.Ok(lines) -> return lines.len()
        Result.Err(e) -> return io_code(e)
    }
    return 0
''')
files.add('read_directory', '''
    return rd(TMP)
''')
files.add('read_invalid_path', '''
    return rd("") + rd("a" + String.from_byte(0) + "b")
''')
files.add('write_missing_dir', '''
    return wr(tmp_path("no_dir/out.txt"), text(i))
''')
files.add('append_missing_dir', '''
    match IO.append_file(tmp_path("no_dir/out.txt"), text(i)) {
        Result.Ok(_) -> return 1
        Result.Err(e) -> return io_code(e)
    }
    return 0
''')
files.add('copy_missing_source', '''
    match IO.copy_file(tmp_path("missing_src"), tmp_path("copy_dst"), true) {
        Result.Ok(bytes) -> return bytes
        Result.Err(e) -> return io_code(e)
    }
    return 0
''')
files.add('copy_existing_no_overwrite', '''
    val p = tmp_path("ce_src")
    val q = tmp_path("ce_dst")
    var n = wr(p, text(i)) + wr(q, "kept")
    match IO.copy_file(p, q, false) {
        Result.Ok(bytes) -> n += bytes
        Result.Err(e) -> n += io_code(e)
    }
    return n + rm(p) + rm(q)
''')
files.add('copy_onto_itself', '''
    val p = tmp_path("self")
    var n = wr(p, text(i))
    match IO.copy_file(p, p, true) {
        Result.Ok(bytes) -> n += bytes
        Result.Err(e) -> n += io_code(e)
    }
    return n + rm(p)
''')
files.add('move_missing_source', '''
    match IO.move_file(tmp_path("missing_src"), tmp_path("move_dst"), true) {
        Result.Ok(_) -> return 1
        Result.Err(e) -> return io_code(e)
    }
    return 0
''')
files.add('move_existing_no_overwrite', '''
    val p = tmp_path("me_src")
    val q = tmp_path("me_dst")
    var n = wr(p, text(i)) + wr(q, "kept")
    match IO.move_file(p, q, false) {
        Result.Ok(_) -> n += 1
        Result.Err(e) -> n += io_code(e)
    }
    return n + rm(p) + rm(q)
''')
files.add('delete_missing_file', '''
    return rm(tmp_path("never_made"))
''')
files.add('list_missing_dir', '''
    match IO.list_files(tmp_path("no_dir")) {
        Result.Ok(names) -> return names.len()
        Result.Err(e) -> return io_code(e)
    }
    return 0
''')
files.add('result_helpers', '''
    val p = tmp_path("rh")
    var n = 0
    if IO.write_file(p, text(i)).is_ok() {
        n += 1
    }
    n += IO.read_file(p).value_or("fallback").len()
    n += IO.read_file(tmp_path("rh_missing")).value_or("fallback").len()
    n += IO.copy_file(tmp_path("rh_missing"), p, true).value_or(7)
    if IO.delete_file(p).is_err() {
        n += 100
    }
    return n
''')
files.add('path_helpers', '''
    val p = IO.join_path(IO.join_path(TMP, "sub{i % 9}"), "name{i}.tar.gz")
    return IO.basename(p).len() + IO.dirname(p).len() + IO.extension(p).len() + p.len()
''')


# ------------------------------------------------------------------- json

# The documents, as functions of the iteration so that no two are the same
# text, and the malformed ones. An Iron string escapes an opening brace.
JSON_DECLS = r'''
func doc_flat(i: Int) -> String {
    return "\{\"id\": {i}, \"name\": \"{text(i)}\", \"px\": {i}.25, \"ok\": true, \"none\": null}"
}

func doc_nested(i: Int) -> String {
    return "\{\"user\": \{\"id\": {i}, \"tags\": [\"a\", \"b{i}\"], \"addr\": \{\"city\": \"X{i}\", \"geo\": [1.5, -2.25e3]}}, \"rows\": [\{\"k\": 1}, \{\"k\": 2, \"v\": [[], \{}]}], \"user\": 7}"
}

func doc_array(i: Int) -> String {
    return "[{i}, 2, 3.5, \"four\", null, true, [1, [2, [3, [4]]]], 9223372036854775807, 1e300]"
}

func doc_strings(i: Int) -> String {
    return "[\"plain {i}\", \"esc \\n \\t \\\" \\\\ \\u00e9 \\ud83d\\ude00\", \"\", \"{text(i).repeat(6)}\"]"
}

func doc_rows(i: Int) -> String {
    var parts: [String] = []
    for k in range(40) {
        parts.push("\{\"sym\": \"S{k}\", \"px\": {i + k}.5, \"qty\": {k}, \"side\": \"buy\"}")
    }
    return "[" + ", ".join(parts) + "]"
}

func doc_scalar(i: Int) -> String {
    if i % 3 == 0 {
        return "{i}"
    }
    if i % 3 == 1 {
        return "\"only a string {i}\""
    }
    return "-{i}.5e-3"
}

func bad_doc(i: Int, k: Int) -> String {
    if k == 0 { return "[1, {i},]" }
    if k == 1 { return "\{\"a\" {i}}" }
    if k == 2 { return "[0{i}1]" }
    if k == 3 { return "[\"{text(i)}\", \"\\ud800\"]" }
    if k == 4 { return "\{\"a\": [1, \{\"b\": \"unterminated {i}" }
    if k == 5 { return "[".repeat(600) }
    if k == 6 { return "" }
    if k == 7 { return "[\"" + String.from_byte(255) + "{i}\"]" }
    if k == 8 { return "\{\"k\": nul}" }
    if k == 9 { return "\{\"k\": [{i}]} trailing" }
    if k == 10 {
        val whole = doc_rows(i)
        return whole.substring(0, whole.len() - 9)
    }
    return "\{\"deep\": \{\"deeper\": [\{\"x\": \"{text(i)}\", \"y\": [1, 2, \{\"z\": tru}]}]}}"
}

-- Reads every value of a tree.
func walk(v: Json) -> Int {
    var n = 1
    match v.node {
        JsonNode.Null -> n += 1
        JsonNode.Bool(b) -> n += 2
        JsonNode.Int(x) -> n += x % 5
        JsonNode.Float(f) -> n += 3
        JsonNode.Str(s) -> n += s.len()
        JsonNode.Arr(items) -> {
            for item in v.items() {
                n += walk(item)
            }
        }
        JsonNode.Obj(o) -> {
            for key in v.keys() {
                val member = v.find(key)
                if member != null {
                    n += key.len() + walk(member)
                }
            }
        }
    }
    return n
}

object Quote impl JsonEncodable {
    val sym: String
    val px: Float
    val qty: Int
    readonly func write_json(w: JsonWriter) {
        w.begin_object()
        w.field_string("sym", self.sym)
        w.field_float("px", self.px)
        w.field_int("qty", self.qty)
        w.end_object()
    }
}

func quote_from(j: Json) -> Quote {
    var sym = ""
    var px = 0.0
    var qty = 0
    val s = j.get_string("sym")
    if s != null { sym = s }
    val p = j.get_float("px")
    if p != null { px = p }
    val q = j.get_int("qty")
    if q != null { qty = q }
    return Quote(sym, px, qty)
}

-- The tree of a document that is valid.
func tree(text: String) -> Json {
    return Json.parse(text).expect("the document is valid JSON")
}

-- Everything a failed parse keeps, each part read.
func error_size(e: JsonError) -> Int {
    var n = Json.describe(e).len()
    match e {
        JsonError.Expected(what, found, at) -> {
            n += what.len() + at.offset + at.line + at.column
            if found != null {
                n += found
            }
        }
        JsonError.Syntax(what, at) -> n += what.len() + at.offset + at.line + at.column
        JsonError.TooDeep(limit, at) -> n += limit + at.offset + at.line + at.column
        JsonError.TooLarge(size, limit) -> n += size + limit
        JsonError.BadUtf8(at) -> n += at.offset + at.line + at.column
        JsonError.BadString(what, at) -> n += what.len() + at.offset + at.line + at.column
        JsonError.BadNumber(what, at) -> n += what.len() + at.offset + at.line + at.column
    }
    return n
}
'''

jsonm = module('json', ['json'], JSON_DECLS)

JSON_DOCS = ['flat', 'nested', 'array', 'strings', 'rows', 'scalar']
JSON_OPS = [
    ('parse_walk', '''
    match Json.parse(doc_%(d)s(i)) {
        Result.Ok(v) -> return walk(v) + v.len()
        Result.Err(e) -> return 0 - error_size(e)
    }
    return 0
'''),
    ('parse_drop', '''
    val r = Json.parse(doc_%(d)s(i))
    var n = 0
    if r.is_ok() {
        n += 1
    }
    if r.is_err() {
        n += 2
    }
    return n
'''),
    ('parse_with_limits', '''
    val r = Json.parse_with(doc_%(d)s(i), JsonLimits(64, 1048576))
    return r.value_or(Json.null()).len() + r.expect("the document is within the limits").len()
'''),
    ('to_string', '''
    val v = tree(doc_%(d)s(i))
    val interpolated = "{v}"
    return v.to_string().len() + interpolated.len()
'''),
    ('pretty_format', '''
    val v = tree(doc_%(d)s(i))
    return v.pretty().len() + v.format(4, true).len() + v.format(0, true).len()
'''),
    ('clone_equals', '''
    val v = tree(doc_%(d)s(i))
    val c = v.clone()
    val again = tree(c.to_string())
    var n = 0
    if c.equals(v) and again.equals(v) {
        n += 1
    }
    return n + c.len()
'''),
    ('validate', '''
    val t = doc_%(d)s(i)
    var n = 0
    if Json.validate(t) {
        n += 1
    }
    if Json.validate_with(t, JsonLimits(2, 64)) {
        n += 2
    }
    return n
'''),
    ('tape_doc', '''
    match JsonDoc.parse(doc_%(d)s(i)) {
        Result.Ok(d) -> {
            var n = d.value().len()
            val first = d.at(0)
            if first != null {
                n += first.value().len() + 1
            }
            val user = d.find("user")
            if user != null {
                n += 2
            }
            val name = d.find("name")
            if name != null {
                val s = name.string()
                if s != null {
                    n += s.len()
                }
            }
            return n
        }
        Result.Err(e) -> return 0 - error_size(e)
    }
    return 0
'''),
    ('tape_vector', '''
    val d = JsonDoc.vector(doc_%(d)s(i)).expect("the document is valid JSON")
    var n = d.value().len()
    val last = d.at(-1)
    if last != null {
        n += walk(last.value())
    }
    val same = JsonDoc.vector_with_limits(doc_%(d)s(i), JsonLimits(64, 1048576))
    if same.is_ok() {
        n += 1
    }
    return n
'''),
    ('reader_value', '''
    match JsonReader.parse(doc_%(d)s(i)) {
        Result.Ok(parsed) -> {
            var r = parsed
            val v = r.value()
            var n = 0
            if v != null {
                n += walk(v)
            }
            -- The document is read: there is no second value.
            if r.value() == null {
                n += 1
            }
            return n
        }
        Result.Err(e) -> return 0 - error_size(e)
    }
    return 0
'''),
    ('reader_skip', '''
    var r = JsonReader.with_limits(doc_%(d)s(i), JsonLimits(64, 1048576)).expect("the document is within the limits")
    r.skip()
    -- A copy of a reader shares the document and has its own position.
    var again = r
    again.skip()
    return r.pos + again.pos
'''),
]
for d in JSON_DOCS:
    for op, body in JSON_OPS:
        jsonm.add('%s_%s' % (op, d), body % dict(d=d))

JSON_BAD = ['trailing_comma', 'missing_colon', 'leading_zero', 'lone_surrogate',
            'unterminated', 'too_deep', 'empty', 'bad_utf8', 'bad_literal',
            'trailing_text', 'cut_rows', 'nested_bad_literal']
JSON_BAD_OPS = [
    ('parse_error', '''
    match Json.parse(bad_doc(i, %(k)d)) {
        Result.Ok(v) -> return v.len()
        Result.Err(e) -> return error_size(e)
    }
    return 0
'''),
    ('parse_with_error', '''
    val r = Json.parse_with(bad_doc(i, %(k)d), JsonLimits(8, 300))
    var n = r.value_or(Json.null()).len()
    if r.is_err() {
        n += 1
    }
    match r {
        Result.Ok(v) -> n += v.len()
        Result.Err(e) -> n += error_size(e)
    }
    return n
'''),
    ('validate_error', '''
    val t = bad_doc(i, %(k)d)
    var n = 0
    if Json.validate(t) {
        n += 1
    }
    if Json.validate_with(t, JsonLimits(8, 300)) {
        n += 1
    }
    return n
'''),
    ('tape_doc_error', '''
    match JsonDoc.parse(bad_doc(i, %(k)d)) {
        Result.Ok(d) -> return d.value().len()
        Result.Err(e) -> return error_size(e)
    }
    return 0
'''),
    ('tape_vector_error', '''
    var n = 0
    match JsonDoc.vector(bad_doc(i, %(k)d)) {
        Result.Ok(d) -> n += d.value().len()
        Result.Err(e) -> n += error_size(e)
    }
    match JsonDoc.with_limits(bad_doc(i, %(k)d), JsonLimits(8, 300)) {
        Result.Ok(d) -> n += d.value().len()
        Result.Err(e) -> n += error_size(e)
    }
    if JsonDoc.vector_with_limits(bad_doc(i, %(k)d), JsonLimits(8, 300)).is_err() {
        n += 1
    }
    return n
'''),
    ('reader_error', '''
    var n = 0
    match JsonReader.parse(bad_doc(i, %(k)d)) {
        Result.Ok(r) -> n += r.pos
        Result.Err(e) -> n += error_size(e)
    }
    if JsonReader.with_limits(bad_doc(i, %(k)d), JsonLimits(8, 300)).is_err() {
        n += 1
    }
    return n
'''),
]
for k, bad in enumerate(JSON_BAD):
    for op, body in JSON_BAD_OPS:
        jsonm.add('%s_%s' % (op, bad), body % dict(k=k))

jsonm.add('parse_too_large', '''
    match Json.parse_with(doc_rows(i), JsonLimits(64, 100)) {
        Result.Ok(v) -> return v.len()
        Result.Err(e) -> return error_size(e)
    }
    return 0
''')
jsonm.add('read_accessors', '''
    val v = tree(doc_nested(i))
    var n = 0
    val user = v.find("user")
    if user != null {
        n += user.int_or(0)
    }
    val rows = v.find("rows")
    if rows != null {
        val last = rows.at(-1)
        if last != null {
            val k = last.find("k")
            if k != null {
                n += k.int_or(0)
            }
        }
        if rows.at(9) == null and rows.find("k") == null and rows.key_at(0) == null {
            n += 1
        }
    }
    if v.find("missing") == null and v.at(0) == null and v.key_at(9) == null and v.value_at(9) == null {
        n += 1
    }
    val found = v.find("rows")
    if found != null {
        n += found.len()
    }
    if v.has("user") and not v.has("nope") {
        n += 1
    }
    val first_key = v.key_at(0)
    if first_key != null {
        n += first_key.len()
    }
    val second = v.value_at(1)
    if second != null {
        n += second.len()
    }
    n += v.type_name().len()
    val p = v.pointer("/rows/1/v/0")
    if p != null {
        n += p.len() + 1
    }
    val q = v.path("rows.0.k")
    if q != null {
        n += q.int_or(0)
    }
    if v.pointer("/rows/9/x") == null and v.path("a.b.c") == null {
        n += 1
    }
    return n
''')
jsonm.add('read_typed_getters', '''
    val v = tree(doc_flat(i))
    var n = 0
    val name = v.get_string("name")
    if name != null {
        n += name.len()
    }
    val id = v.get_int("id")
    if id != null {
        n += id % 7
    }
    val px = v.get_float("px")
    if px != null {
        n += 1
    }
    val ok = v.get_bool("ok")
    if ok != null {
        n += 1
    }
    val name_value = v.find("name")
    val id_value = v.find("id")
    if name_value != null and id_value != null {
        n += name_value.string_or("none").len() + id_value.string_or("none").len()
        val wrong = id_value.as_string()
        if wrong == null {
            n += 1
        }
    }
    if v.get_string("id") == null and v.get_int("absent") == null {
        n += 1
    }
    return n
''')
jsonm.add('build_object', '''
    val o = Json.obj()
    o.set("id", Json.int(i))
    o.set("name", Json.str(text(i)))
    o.set("px", Json.float(1.5))
    o.set("ok", Json.bool(true))
    o.set("none", Json.null())
    o.set("name", Json.str(text(i + 1)))
    o.set("tags", Json.strings([text(i), "b"]))
    o.set("sizes", Json.ints([i, 2, 3]))
    o.remove("px")
    o.remove("absent")
    return o.to_string().len() + o.len()
''')
jsonm.add('build_array', '''
    val a = Json.array()
    for k in range(6) {
        a.push(Json.str(text(i + k)))
    }
    a.insert(0, Json.int(i))
    a.set_at(2, Json.obj())
    a.remove_at(1)
    a.remove_at(-1)
    val n = a.to_string().len() + a.len()
    a.clear()
    return n + a.len()
''')
jsonm.add('build_nested_shared', '''
    val root = Json.obj()
    val rows = Json.array()
    root.set("rows", rows)
    for k in range(4) {
        val row = Json.obj()
        row.set("k", Json.int(k))
        row.set("label", Json.str(text(i + k)))
        rows.push(row)
        row.set("late", Json.bool(true))
    }
    val alias = root.find("rows")
    if alias != null {
        alias.push(Json.array_of([Json.int(1), Json.str("x"), Json.null()]))
    }
    val snapshot = root.clone()
    rows.clear()
    return root.to_string().len() + snapshot.to_string().len()
''')
jsonm.add('build_replace_subtree', '''
    val root = tree(doc_nested(i))
    root.set("user", tree(doc_rows(i)))
    root.set("rows", Json.str(text(i)))
    root.set("user", Json.null())
    return root.to_string().len()
''')
jsonm.add('list_of_json', '''
    var docs: [Json] = []
    for k in range(5) {
        docs.push(tree(doc_flat(i + k)))
    }
    var n = 0
    for d in docs {
        n += d.len()
    }
    var m: Map[String, Json] = Map()
    m.put("a", tree(doc_array(i)))
    m.put("a", tree(doc_nested(i)))
    return n + m.len()
''')
jsonm.add('writer_compact', '''
    val w = JsonWriter.compact()
    w.begin_object()
    w.field_int("id", i)
    w.field_string("name", text(i))
    w.field_float("px", 2.5)
    w.field_bool("ok", true)
    w.field_null("none")
    w.key("rows")
    w.begin_array()
    for k in range(8) {
        w.begin_object()
        w.field_string("sym", "S{k}")
        w.key("px")
        w.float(1.25)
        w.end_object()
    }
    w.string("tail")
    w.int(i)
    w.bool(false)
    w.null()
    w.end_array()
    w.end_object()
    val n = w.len()
    return n + w.finish().len()
''')
jsonm.add('writer_pretty_value_raw', '''
    val w = JsonWriter.pretty(2)
    w.begin_array()
    w.value(tree(doc_nested(i)))
    w.raw("\\{\\"raw\\": {i}}")
    w.begin_object()
    w.field_value("doc", tree(doc_flat(i)))
    w.end_object()
    w.end_array()
    return w.finish().len()
''')
jsonm.add('writer_reuse_reset', '''
    val w = JsonWriter.compact()
    var n = 0
    for k in range(3) {
        w.begin_array()
        w.string(text(i + k))
        w.end_array()
        n += w.finish().len()
    }
    w.begin_object()
    w.field_string("abandoned", text(i).repeat(20))
    w.reset()
    return n + w.len()
''')
jsonm.add('writer_abandoned', '''
    val w = JsonWriter.compact()
    w.begin_object()
    w.field_string("never finished", text(i).repeat(20))
    return w.len()
''')
jsonm.add('typed_encode', '''
    val q = Quote("S{i}", 1.5, i)
    val quotes = [Quote(text(i), 2.5, 1), Quote("B", 3.5, 2), q]
    return Json.encode(q).len() + Json.encode_list(quotes).len() + json_encode_list(quotes).len()
''')
jsonm.add('typed_decode_list', '''
    val back = Json.decode_list(tree(doc_rows(i)), quote_from)
    var n = 0
    if back != null {
        n += back.len() + back[3].sym.len() + back[4].qty
    }
    val not_a_list = Json.decode_list(tree(doc_flat(i)), quote_from)
    if not_a_list == null {
        n += 1
    }
    return n
''')
jsonm.add('typed_reader_decode', '''
    var out: [Quote] = []
    var r = JsonReader.parse(doc_rows(i)).expect("the document is valid JSON")
    if not r.begin_array() {
        return -1
    }
    while r.next_item() {
        var sym = ""
        var px = 0.0
        var qty = 0
        if r.begin_object() {
            var k = r.next_key()
            while k != null {
                if k == "sym" {
                    sym = r.string_or("")
                } elif k == "px" {
                    px = r.float_or(0.0)
                } elif k == "qty" {
                    qty = r.int_or(0)
                } else {
                    r.skip()
                }
                k = r.next_key()
            }
        }
        out.push(Quote(sym, px, qty))
    }
    return out.len() + out[7].sym.len()
''')
jsonm.add('reader_wrong_types', '''
    var r = JsonReader.parse(doc_array(i)).expect("the document is valid JSON")
    var n = 0
    if r.begin_array() {
        val s = r.string()
        if s == null {
            n += 1
        }
        n += r.int_or(0)
        val f = r.float()
        if f != null {
            n += 1
        }
        n += r.string_or("x").len()
        if r.null() {
            n += 1
        }
        val b = r.bool()
        if b != null {
            n += 1
        }
        val nested = r.value()
        if nested != null {
            n += nested.len()
        }
        while r.next_item() {
            r.skip()
        }
        -- Past the end of the array there is no value.
        if r.value() == null {
            n += 1
        }
    }
    return n
''')
jsonm.add('reader_abandoned_midway', '''
    var r = JsonReader.parse(doc_nested(i)).expect("the document is valid JSON")
    var n = 0
    if r.begin_object() {
        val k = r.next_key()
        if k != null {
            n += k.len()
        }
    }
    return n
''')


# ------------------------------------------------------------------- time

timem = module('time', ['time', 'math'])
timem.add('clocks', '''
    val a = Time.now()
    val ms = Time.now_ms()
    val ns = Time.now_ns()
    val wall = Time.unix_ms()
    var n = 0
    if Time.since(a) >= 0.0 and Time.now_ms() >= ms and Time.now_ns() >= ns and wall > 0 {
        n += 1
    }
    return n
''')
timem.add('sleep_zero', '''
    Time.sleep(0)
    Time.sleep(-1)
    return 1
''')
timem.add('sleep_one_ms', '''
    val before = Time.now_ms()
    Time.sleep(1)
    return Time.now_ms() - before
''', slow=True)
timem.add('timer', '''
    var t = Time.Timer(0.05)
    var n = 0
    for k in range(8) {
        t.update(0.01)
        if t.done() {
            n += 1
            t.reset()
        }
    }
    return n + t.elapsed_ms + t.duration_ms
''')
timem.add('timers_in_list', '''
    var timers: [Timer] = []
    for k in range(5) {
        timers.push(Time.Timer(0.001 * Float(k + i % 3)))
    }
    var n = 0
    for t in timers {
        if t.done() {
            n += 1
        }
    }
    return n
''')
timem.add('duration', '''
    val d = Duration.seconds(i % 60)
    val e = Duration.minutes(2)
    val f = Duration.millis(i)
    val g = Duration.from_ms(d.to_ms() + e.to_ms())
    return (d.to_ms() + e.to_ms() + f.to_ms() + g.to_ms()) % 1000
''')
timem.add('time_formatted', '''
    val stamp = "at {Time.unix_ms()} after {Time.now_ms()} ms, {Time.now()} s"
    return stamp.len() % 2
''')
timem.add('math_functions', '''
    val x = Float(i % 100) + 0.5
    val y = Math.sqrt(x) + Math.sin(x) + Math.cos(x) + Math.pow(x, 1.5) + Math.floor(x) + Math.ceil(x) + Math.round(x) + Math.lerp(0.0, x, 0.5) + Math.log(x) + Math.exp(0.5) + Math.hypot(x, 2.0) + Math.atan2(x, 1.0)
    val label = "{y}"
    return label.len() + Math.sign(y)
''')
timem.add('math_random', '''
    Math.seed(i)
    val r = Math.random()
    val f = Math.random_float(1.0, 2.0)
    var n = Math.random_int(0, 9)
    if r >= 0.0 and f >= 1.0 {
        n += 1
    }
    return n
''')


# ----------------------------------------------------------------- os, log

oslog = module('os_log', ['os', 'log'])
oslog.add('env_or_set', '''
    return OS.env_or("PATH", "none").len() + OS.env_or("HOME", text(i)).len()
''')
oslog.add('env_or_missing', '''
    return OS.env_or("LEAK_NO_SUCH_VARIABLE_{i % 4}", text(i)).len()
''')
oslog.add('env_optional', '''
    var n = 0
    val path = OS.env("PATH")
    if path != null {
        n += path.len()
    }
    val missing = OS.env("LEAK_NO_SUCH_VARIABLE")
    if missing == null {
        n += 1
    }
    if OS.has_env("PATH") and not OS.has_env("LEAK_NO_SUCH_VARIABLE") {
        n += 1
    }
    return n
''')
oslog.add('pid_cpu_count_signal', '''
    var n = OS.pid() % 2 + OS.cpu_count()
    if OS.shutdown_signal() == null {
        n += 1
    }
    return n
''')
oslog.add('trap_shutdown_signals', '''
    OS.trap_shutdown_signals()
    val signal = OS.shutdown_signal()
    if signal != null {
        return signal
    }
    return 0
''')
# The messages below the level are built and thrown away without output.
oslog.add('log_filtered', '''
    Log.set_level(Log.ERROR)
    Log.debug("debug {text(i)}")
    Log.info("info {text(i)}")
    Log.warn("warn {text(i)}")
    return 1
''')
# These write to standard error: a few lines for every 64 iterations.
oslog.add('log_emitted', '''
    Log.set_level(Log.DEBUG)
    Log.debug("debug {text(i)}")
    Log.info("info {text(i)}")
    Log.warn("warn {text(i)}")
    Log.error("error {text(i)}")
    Log.info("")
    Log.info("long {text(i).repeat(40)}")
    Log.set_level(Log.ERROR)
    return 1
''', slow=True)
oslog.add('log_levels', '''
    Log.set_level(Log.WARN)
    Log.set_level(Log.INFO)
    Log.set_level(Log.ERROR)
    return Log.DEBUG + Log.INFO + Log.WARN + Log.ERROR
''')


# -------------------------------------------------------------------- url

URL_DECLS = '''
func url_text(i: Int, k: Int) -> String {
    if k == 0 { return "https://user{i}:secret@example.com:8443/a/b{i}/c.html?q={i}&r=two#frag{i}" }
    if k == 1 { return "http://example.com" }
    if k == 2 { return "ws://127.0.0.1:{9000 + i % 100}/stream?token={text(i)}" }
    if k == 3 { return "http://[2001:db8::{i % 9}]:8080/path/../other/./x" }
    if k == 4 { return "mailto:someone{i}@example.com" }
    if k == 5 { return "file:///var/data/{text(i)}/table.csv" }
    return "https://example.com/a%20b/%E2%82%AC{i}?k=v%26w"
}

func bad_url(i: Int, k: Int) -> String {
    if k == 0 { return "" }
    if k == 1 { return "://no-scheme/{i}" }
    if k == 2 { return "http://host:port{i}/x" }
    if k == 3 { return "http://host:99999999{i}/" }
    if k == 4 { return "1http://bad-scheme/{i}" }
    if k == 5 { return "http://[::1/{i}" }
    if k == 7 { return "http://a{i}:b:80/" }
    if k == 8 { return "http://[::1]x{i}/" }
    if k == 9 { return "http://example.com/{text(i).repeat(9000)}" }
    return "no scheme at all {i}"
}

func url_size(u: Url) -> Int {
    var n = u.scheme.len() + u.userinfo.len() + u.host.len() + u.path.len() + u.query.len() + u.fragment.len()
    val port = u.port
    if port != null {
        n += port % 3
    }
    return n
}

func url_err(e: UrlError) -> Int {
    return match e {
        UrlError.Empty -> 1
        UrlError.TooLong(n) -> 2 + n
        UrlError.BadHost(at) -> 3 + at
        UrlError.BadIpv6(at) -> 4 + at
        UrlError.BadPort(at) -> 5 + at
        UrlError.BadPercent(at) -> 6 + at
    }
}

func url_weight(r: Result[Url, UrlError]) -> Int {
    return match r {
        Result.Ok(u) -> url_size(u)
        Result.Err(e) -> 0 - url_err(e)
    }
}

func text_weight(r: Result[String, UrlError]) -> Int {
    return match r {
        Result.Ok(t) -> t.len()
        Result.Err(e) -> 0 - url_err(e)
    }
}

func parse_and_rebuild(s: String) -> Result[Int, UrlError] {
    val u = try Url.parse(s)
    val again = Url.build(u)
    val v = try Url.parse(again)
    return Result.Ok(again.len() + url_size(v))
}
'''

urlm = module('url', ['url'], URL_DECLS)
URL_KINDS = ['full', 'bare', 'ws_query', 'ipv6_dots', 'mailto', 'file', 'escaped']
for k, kind in enumerate(URL_KINDS):
    urlm.add('parse_%s' % kind, '''
    return url_weight(Url.parse(url_text(i, %d)))
''' % k)
    urlm.add('parse_build_%s' % kind, '''
    return match parse_and_rebuild(url_text(i, %d)) {
        Result.Ok(n) -> n
        Result.Err(e) -> 0 - url_err(e)
    }
''' % k)
for k, kind in enumerate(['empty', 'no_scheme', 'port_text', 'port_range', 'bad_scheme',
                          'open_bracket', 'no_colon', 'host_colon', 'after_bracket', 'too_long']):
    urlm.add('parse_error_%s' % kind, '''
    return url_weight(Url.parse(bad_url(i, %d)))
''' % k)
urlm.add('percent_encode_decode', '''
    val raw = "a b/c?d={i}&e=é€ {text(i)}"
    val enc = Url.percent_encode(raw, false)
    val keep = Url.percent_encode(raw, true)
    var n = enc.len() + keep.len()
    match Url.percent_decode(enc) {
        Result.Ok(dec) -> {
            if dec == raw {
                n += 1
            }
        }
        Result.Err(e) -> { n -= url_err(e) }
    }
    return n
''')
urlm.add('percent_decode_error', '''
    return text_weight(Url.percent_decode("bad%zz{i}")) + text_weight(Url.percent_decode("cut{i}%4")) + text_weight(Url.percent_decode("%")) + text_weight(Url.percent_decode("é{text(i)}%4g"))
''')
urlm.add('builder', '''
    val s = Url.builder().set_scheme("https").set_userinfo("u{i}").set_host("example.com").set_port(8443).set_path("/v1/items/{i}").set_query("limit=10&after={text(i)}").set_fragment("top").build()
    val b = Url.builder().set_host("partial{i}")
    val t = b.set_scheme("http").build()
    val no_port = b.set_port(i).set_port(null).build()
    return s.len() + t.len() + no_port.len()
''')
urlm.add('resolve', '''
    val base = Url.parse("http://example.com/a/b/c/d;p?q#f").expect("the base parses")
    var n = 0
    for ref in ["g", "./g", "g/", "/g", "//other{i}/x", "?y={i}", "#s", "../../g", "../../../../g", "g;x?y#s", "http:g", ""] {
        match Url.resolve(base, ref) {
            Result.Ok(u) -> { n += Url.build(u).len() }
            Result.Err(e) -> { n -= url_err(e) }
        }
    }
    return n
''')
urlm.add('resolve_error', '''
    return url_weight(Url.resolve(Url.empty(), "//host{i}:port/x")) + url_weight(Url.resolve(Url.empty(), "relative/{i}"))
''')
urlm.add('helpers', '''
    val d = Url.remove_dot_segments("/a/./b/../../c{i}/./d/..")
    var n = d.len() + Url.int_to_string(i).len() + Url.byte_to_hex(i % 256).len()
    val known = Url.default_port("https")
    if known != null {
        n += known
    }
    if Url.default_port("x{i}") == null and Url.hex_digit_value(71 + i % 20) == null {
        n += 1
    }
    for port in ["{i % 70000}", "{i}x", "", "99999999999999999999{i}"] {
        match Url.parse_port(port) {
            Result.Ok(v) -> { n += v }
            Result.Err(e) -> { n -= url_err(e) }
        }
    }
    if Url.valid_scheme("h{i}") and Url.all_digits("{i}") {
        n += 1
    }
    return n
''')
urlm.add('urls_in_list_and_map', '''
    var urls: [Url] = []
    var by_host: Map[String, Url] = Map()
    for k in range(5) {
        match Url.parse(url_text(i, k)) {
            Result.Ok(u) -> {
                by_host.put(u.host, u)
                urls.push(u)
            }
            Result.Err(_) -> {}
        }
    }
    var n = by_host.len()
    for u in urls {
        n += url_size(u)
    }
    return n
''')


# ------------------------------------------------------ crypto, encoding

CRYPTO_DECLS = TMP_DECLS + '''
-- The RSA key pair that prepare() wrote, "" when there is none.
func pem(name: String) -> String {
    match IO.read_file("{TMP}/{name}") {
        Result.Ok(t) -> return t
        Result.Err(e) -> return ""
    }
    return ""
}

val RSA_PUBLIC = pem("leak_pub.pem")
val RSA_PRIVATE = pem("leak_key.pem")

-- Reads everything a crypto result holds: the value, or each number and
-- text of the failure.
func cr(r: Result[String, CryptoError]) -> Int {
    return match r {
        Result.Ok(data) -> data.byte_len()
        Result.Err(e) -> match e {
            CryptoError.KeySize(want, have) -> want + have
            CryptoError.NonceSize(want, have) -> want + have
            CryptoError.OutputLength(asked, least, most) -> asked % 7 + least + most % 7
            CryptoError.InputTooLong(have, most) -> have + most
            CryptoError.EmptyKey -> 1
            CryptoError.CostParameter(which, given) -> which.len() + given % 7
            CryptoError.UnsupportedAlgorithm(which) -> which.len()
            CryptoError.InvalidKey(which) -> which.len()
            CryptoError.MessageTooShort(have, least) -> have + least
            CryptoError.AuthenticationFailed -> 2
            CryptoError.MalformedHash(offset) -> offset
            CryptoError.Library(operation, code, detail) -> operation.len() + code % 7 + detail.len()
            CryptoError.Unavailable -> 3
        }
    }
}

-- The value of a crypto result, "" for a failure.
func value(r: Result[String, CryptoError]) -> String {
    return r.value_or("")
}

-- Whether the password verified; a failure counts through cr's cases.
func verified(r: Result[Bool, CryptoError]) -> Bool {
    return match r {
        Result.Ok(matches) -> matches
        Result.Err(e) -> cr(Result.Err(e)) < 0
    }
}

func dr(r: Result[String, DecodeError]) -> Int {
    return match r {
        Result.Ok(data) -> data.byte_len()
        Result.Err(e) -> match e {
            DecodeError.InvalidCharacter(at) -> 9100 + at
            DecodeError.Truncated(n) -> 9101 + n
            DecodeError.InvalidPadding(at) -> 9102 + at
        }
    }
}

func hash_alg(k: Int) -> HashAlgorithm {
    if k == 0 { return HashAlgorithm.Sha1 }
    if k == 1 { return HashAlgorithm.Sha224 }
    if k == 2 { return HashAlgorithm.Sha256 }
    if k == 3 { return HashAlgorithm.Sha384 }
    if k == 4 { return HashAlgorithm.Sha512 }
    if k == 5 { return HashAlgorithm.Sha3_256 }
    if k == 6 { return HashAlgorithm.Sha3_512 }
    return HashAlgorithm.Md5
}
'''

crypto = module('crypto', ['crypto', 'encoding', 'os'], CRYPTO_DECLS, needs=['tmpdir', 'tls'])
crypto.add('digest_shortcuts', '''
    val t = text(i)
    return Crypto.sha1(t).byte_len() + Crypto.sha224(t).byte_len() + Crypto.sha256(t).byte_len() + Crypto.sha384(t).byte_len() + Crypto.sha512(t).byte_len() + Crypto.sha3_256(t).byte_len() + Crypto.sha3_512(t).byte_len() + Crypto.md5(t).byte_len()
''')
crypto.add('digest_by_algorithm', '''
    var n = 0
    for k in range(8) {
        n += Crypto.hash(hash_alg(k), text(i + k)).byte_len() + Crypto.hash_size(hash_alg(k))
    }
    return n
''')
crypto.add('digest_large_input', '''
    return Hex.encode(Crypto.sha256(text(i).repeat(2000))).len()
''')
crypto.add('hmac', '''
    var n = 0
    for k in range(8) {
        n += Crypto.hmac(hash_alg(k), "key {i}", text(i)).byte_len()
    }
    return n + Crypto.hmac(HashAlgorithm.Sha256, "", "").byte_len()
''')
crypto.add('hasher_update_finish', '''
    var h = Hasher.new(HashAlgorithm.Sha256)
    for k in range(4) {
        h.update(text(i + k))
    }
    val first = h.finish()
    h.update("second message {i}")
    return first.byte_len() + h.finish().byte_len()
''')
crypto.add('hasher_hmac', '''
    var h = Hasher.hmac(HashAlgorithm.Sha512, "key {i}")
    h.update(text(i))
    var n = h.finish().byte_len()
    h.update(text(i + 1))
    n += h.finish().byte_len()
    return n
''')
crypto.add('hasher_dropped_unfinished', '''
    var h = Hasher.new(hash_alg(i % 8))
    h.update(text(i))
    var g = Hasher.hmac(hash_alg(i % 5), text(i))
    g.update(text(i))
    val never_used = Hasher.new(HashAlgorithm.Sha1)
    return i % 2
''')
crypto.add('hkdf', '''
    return cr(Crypto.hkdf(HashAlgorithm.Sha256, text(i), "salt", "info {i}", 42)) + cr(Crypto.hkdf(HashAlgorithm.Sha512, text(i), "", "", 64))
''')
crypto.add('hkdf_error', '''
    return cr(Crypto.hkdf(HashAlgorithm.Sha256, text(i), "salt", "info", 0)) + cr(Crypto.hkdf(HashAlgorithm.Sha256, text(i), "salt", "info", 999999))
''')
crypto.add('pbkdf2', '''
    return cr(Crypto.pbkdf2(HashAlgorithm.Sha256, "password {i}", "salt", 50, 32))
''')
crypto.add('pbkdf2_error', '''
    return cr(Crypto.pbkdf2(HashAlgorithm.Sha256, "password {i}", "salt", 0, 32)) + cr(Crypto.pbkdf2(HashAlgorithm.Sha256, "password", "salt", 10, 0))
''')
crypto.add('scrypt', '''
    return cr(Crypto.scrypt("password {i}", "salt", 4, 8, 1, 32))
''')
crypto.add('scrypt_error', '''
    return cr(Crypto.scrypt("password {i}", "salt", 0, 8, 1, 32)) + cr(Crypto.scrypt("password", "salt", 40, 8, 1, 32))
''')
crypto.add('password_scrypt_verify', '''
    val h = Crypto.hash_password_scrypt("hunter{i}", 4, 8, 1)
    var n = cr(h)
    if verified(Crypto.verify_password("hunter{i}", value(h))) {
        n += 1
    }
    if verified(Crypto.verify_password("wrong", value(h))) {
        n += 100
    }
    if Crypto.password_needs_rehash(value(h)) {
        n += 1
    }
    return n
''')
crypto.add('password_pbkdf2_verify', '''
    val h = Crypto.hash_password_pbkdf2("hunter{i}", HashAlgorithm.Sha256, 20)
    var n = cr(h)
    if verified(Crypto.verify_password("hunter{i}", value(h))) {
        n += 1
    }
    return n
''')
crypto.add('password_default_cost', '''
    val made = Crypto.hash_password("hunter{i}")
    val h = value(made)
    var n = cr(made)
    if verified(Crypto.verify_password("hunter{i}", h)) and not Crypto.password_needs_rehash(h) {
        n += 1
    }
    return n
''', slow=True)
crypto.add('password_error', '''
    var n = cr(Crypto.hash_password_scrypt("p", 0, 0, 0)) + cr(Crypto.hash_password_pbkdf2("p", HashAlgorithm.Md5, 10))
    if verified(Crypto.verify_password("p", "not a hash {i}")) or verified(Crypto.verify_password("p", "$scrypt$ln=4,r=8,p=1$bad$bad")) {
        n += 100
    }
    if verified(Crypto.verify_password("p", "$scrypt$ln=40,r=8,p=1$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA")) or verified(Crypto.verify_password("p", "$pbkdf2-sha256$i=0$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA")) {
        n += 100
    }
    if Crypto.password_needs_rehash("garbage {i}") {
        n += 1
    }
    return n
''')
crypto.add('random', '''
    val b = Crypto.random_bytes(32 + i % 8)
    val t = Crypto.random_token(24)
    val none = Crypto.random_bytes(0)
    return b.byte_len() + t.len() + none.byte_len() + Crypto.random_int(0, 10) % 1
''')
crypto.add('compare_xor', '''
    val a = Crypto.sha256(text(i))
    val b = Crypto.xor(a, "key{i}")
    val c = Crypto.xor(b, "key{i}")
    var n = Crypto.xor(a, "").byte_len()
    if Crypto.constant_time_equal(a, c) and not Crypto.constant_time_equal(a, b) {
        n += 1
    }
    return n
''')
for alg in ('Aes256Gcm', 'ChaCha20Poly1305'):
    crypto.add('seal_open_%s' % alg.lower(), '''
    val key = Crypto.sha256("key {i}")
    val nonce = Crypto.random_bytes(Crypto.aead_nonce_size(AeadAlgorithm.%(a)s))
    val sealed = Crypto.seal(AeadAlgorithm.%(a)s, key, nonce, text(i).repeat(3), "aad {i}")
    val opened = Crypto.open(AeadAlgorithm.%(a)s, key, nonce, value(sealed), "aad {i}")
    return cr(sealed) + cr(opened) + Crypto.aead_key_size(AeadAlgorithm.%(a)s) + Crypto.aead_tag_size(AeadAlgorithm.%(a)s)
''' % dict(a=alg))
    crypto.add('encrypt_decrypt_%s' % alg.lower(), '''
    val key = Crypto.sha256("key {i}")
    val message = Crypto.encrypt(AeadAlgorithm.%(a)s, key, text(i), "")
    val plain = Crypto.decrypt(AeadAlgorithm.%(a)s, key, value(message), "")
    return cr(message) + cr(plain)
''' % dict(a=alg))
    crypto.add('open_forged_%s' % alg.lower(), '''
    val key = Crypto.sha256("key {i}")
    val message = Crypto.encrypt(AeadAlgorithm.%(a)s, key, text(i), "aad")
    val wrong_aad = Crypto.decrypt(AeadAlgorithm.%(a)s, key, value(message), "other")
    val wrong_key = Crypto.decrypt(AeadAlgorithm.%(a)s, Crypto.sha256("no"), value(message), "aad")
    val cut = Crypto.decrypt(AeadAlgorithm.%(a)s, key, value(message).byte_slice(0, 20), "aad")
    val empty = Crypto.decrypt(AeadAlgorithm.%(a)s, key, "", "aad")
    return cr(wrong_aad) + cr(wrong_key) + cr(cut) + cr(empty)
''' % dict(a=alg))
    crypto.add('seal_bad_key_nonce_%s' % alg.lower(), '''
    val key = Crypto.sha256("key {i}")
    val short_key = Crypto.seal(AeadAlgorithm.%(a)s, "short", "123456789012", text(i), "")
    val short_nonce = Crypto.seal(AeadAlgorithm.%(a)s, key, "1234", text(i), "")
    val bad_open = Crypto.open(AeadAlgorithm.%(a)s, key, "1234", text(i), "")
    val bad_encrypt = Crypto.encrypt(AeadAlgorithm.%(a)s, "short", text(i), "")
    return cr(short_key) + cr(short_nonce) + cr(bad_open) + cr(bad_encrypt)
''' % dict(a=alg))
# The key pair is the one prepare() wrote; without it these return 0.
crypto.add('rsa_oaep_round_trip', '''
    if RSA_PUBLIC == "" or RSA_PRIVATE == "" {
        return 0
    }
    val sealed = Crypto.rsa_encrypt_oaep(RSA_PUBLIC, HashAlgorithm.Sha256, "secret {i}")
    val opened = Crypto.rsa_decrypt_oaep(RSA_PRIVATE, HashAlgorithm.Sha256, value(sealed))
    return cr(sealed) + cr(opened)
''', slow=True)
crypto.add('rsa_oaep_encrypt', '''
    if RSA_PUBLIC == "" {
        return 0
    }
    return cr(Crypto.rsa_encrypt_oaep(RSA_PUBLIC, HashAlgorithm.Sha1, "secret {i}"))
''')
crypto.add('rsa_oaep_errors', '''
    var n = cr(Crypto.rsa_encrypt_oaep("not a key {i}", HashAlgorithm.Sha256, "secret"))
    n += cr(Crypto.rsa_decrypt_oaep("not a key {i}", HashAlgorithm.Sha256, "ciphertext"))
    if RSA_PUBLIC != "" and RSA_PRIVATE != "" {
        n += cr(Crypto.rsa_encrypt_oaep(RSA_PUBLIC, HashAlgorithm.Sha256, text(i).repeat(40)))
        n += cr(Crypto.rsa_decrypt_oaep(RSA_PRIVATE, HashAlgorithm.Sha256, text(i)))
        n += cr(Crypto.rsa_decrypt_oaep(RSA_PUBLIC, HashAlgorithm.Sha256, text(i)))
    }
    return n
''')
crypto.add('hex_round_trip', '''
    val raw = Crypto.sha256(text(i)) + String.from_byte(0) + text(i)
    val enc = Hex.encode(raw)
    val dec = Hex.decode(enc).expect("hex of an encoder")
    val upper = Hex.decode(enc.upper())
    var n = enc.len() + dec.byte_len() + dr(upper) + Hex.encode("").len()
    if dec == raw {
        n += 1
    }
    return n
''')
crypto.add('hex_decode_error', '''
    return dr(Hex.decode("abc")) + dr(Hex.decode("zz{i}")) + dr(Hex.decode("0g")) + dr(Hex.decode("00 11"))
''')
crypto.add('base64_round_trip', '''
    val raw = Crypto.sha512(text(i)).byte_slice(0, 30 + i % 4)
    val enc = Base64.encode(raw)
    val dec = Base64.decode(enc).expect("base64 of an encoder")
    val url = Base64.url_encode(raw)
    val url_dec = Base64.url_decode(url)
    var n = enc.len() + url.len() + dec.byte_len() + Base64.encode("").len()
    if dec == raw and url_dec.value_or("") == raw {
        n += 1
    }
    return n
''')
crypto.add('base64_decode_error', '''
    return dr(Base64.decode("abc")) + dr(Base64.decode("ab=c")) + dr(Base64.decode("a b c d{i}")) + dr(Base64.url_decode("a+b/{i}")) + dr(Base64.url_decode("abcde===")) + dr(Base64.decode("!!!!"))
''')


# --------------------------------------------------------------- tcp, udp

# What every program that opens a socket does with a Result of net: the
# value when there is one, and the error read to its last field when there
# is not, so that the strings an error holds are made and dropped inside
# the scenario. A failure leaves a socket value that names no socket
# (descriptor -1), on which every operation fails with NetError.Closed.
NET_DECLS = '''
-- An error, read: a number for which failure it was, the lengths of its
-- texts and the bytes written before it.
func net_err(e: NetError) -> Int {
    match e {
        NetError.InvalidArgument(a) -> { return 1 + a.len() }
        NetError.BadAddress(t) -> { return 2 + t.len() }
        NetError.Resolve(h, c, m) -> { return 3 + h.len() + m.len() }
        NetError.Refused(ep, n) -> { return 4 + ep.len() }
        NetError.Unreachable(ep, n) -> { return 5 + ep.len() }
        NetError.AddressInUse(ep, n) -> { return 6 + ep.len() }
        NetError.AddressNotAvailable(ep, n) -> { return 7 + ep.len() }
        NetError.PermissionDenied(ep, n) -> { return 8 + ep.len() }
        NetError.Reset(ep, n, w) -> { return 9 + ep.len() + w }
        NetError.TimedOut(ep, t, w) -> { return 10 + ep.len() + w }
        NetError.Cancelled(ep, w) -> { return 15 + ep.len() + w }
        NetError.MessageTooLarge(ep, n) -> { return 11 + ep.len() }
        NetError.OutOfMemory -> { return 12 }
        NetError.Closed -> { return 13 }
        NetError.Other(ep, n, m) -> { return 14 + ep.len() + m.len() }
    }
    return 0
}

-- The socket of a dial or an accept and 0, or no socket and the error.
func tcp_of(r: Result[TcpSocket, NetError]) -> (TcpSocket, Int) {
    match r {
        Result.Ok(s) -> { return (s, 0) }
        Result.Err(e) -> { return (TcpSocket(-1, 0), net_err(e)) }
    }
    return (TcpSocket(-1, 0), 0)
}

func listener_of(r: Result[TcpListener, NetError]) -> (TcpListener, Int) {
    match r {
        Result.Ok(l) -> { return (l, 0) }
        Result.Err(e) -> { return (TcpListener(-1, 0), net_err(e)) }
    }
    return (TcpListener(-1, 0), 0)
}

func udp_of(r: Result[UdpSocket, NetError]) -> (UdpSocket, Int) {
    match r {
        Result.Ok(s) -> { return (s, 0) }
        Result.Err(e) -> { return (UdpSocket(-1, 0), net_err(e)) }
    }
    return (UdpSocket(-1, 0), 0)
}

-- A write or a send: 0, or the error.
func done(r: Result[Void, NetError]) -> Int {
    match r {
        Result.Ok(_) -> { return 0 }
        Result.Err(e) -> { return net_err(e) }
    }
    return 0
}

-- What a read gave ("" at the end of the stream) and 0, or the error.
func data_of(r: Result[String?, NetError]) -> (String, Int) {
    match r {
        Result.Ok(d) -> {
            if d != null {
                return (d, 0)
            }
            return ("", 0)
        }
        Result.Err(e) -> { return ("", net_err(e)) }
    }
    return ("", 0)
}
'''

# net tells no port of a listener it opened on port 0, so the listeners
# look for a free port from one derived from the process id (programs that
# run side by side start their searches apart).
TCP_DECLS = PORT_DECLS + NET_DECLS + '''
object TcpEnv {
    val listener: TcpListener
    val port: Int
}

-- The listener every scenario connects to: opened once, here, and open
-- until the program exits.
func tcp_open() -> TcpEnv {
    val p = first_port()
    for k in range(200) {
        val (l, e) = listener_of(Net.tcp_listen("127.0.0.1", p + k))
        if e == 0 {
            return TcpEnv(l, p + k)
        }
    }
    println("LEAKSKIP no free port")
    return TcpEnv(TcpListener(-1, 0), 0)
}

val TCP = tcp_open()

-- A connected pair: dialing a listening loopback socket completes before
-- the accept, so one task holds both ends.
func pair_code(de: Int, ae: Int) -> Int {
    return de * 10000 + ae
}

-- A parsed address written out again, or the error of the parse.
func v4_size(r: Result[IPv4Addr, NetError]) -> Int {
    match r {
        Result.Ok(a) -> { return IPv4Addr.format(a).len() }
        Result.Err(e) -> { return net_err(e) }
    }
    return 0
}

func v6_size(r: Result[IPv6Addr, NetError]) -> Int {
    match r {
        Result.Ok(a) -> { return IPv6Addr.format(a).len() + a.zone.len() }
        Result.Err(e) -> { return net_err(e) }
    }
    return 0
}

func address_size(a: Address) -> Int {
    match a {
        Address.V4(x) -> { return IPv4Addr.format(x).len() }
        Address.V6(x) -> { return IPv6Addr.format(x).len() }
    }
    return 0
}
'''

tcp = module('tcp', ['net', 'os'], TCP_DECLS, needs=['net'])
tcp.add('dial_accept_close', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
    val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
    TcpSocket.close(s)
    TcpSocket.close(c)
    return pair_code(de, ae)
''')
tcp.add('send_recv_small', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
    val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
    val we = done(TcpSocket.write(c, text(i), 5000))
    val (got, re) = data_of(TcpSocket.read(s, 4096, 5000))
    val we2 = done(TcpSocket.write(s, "echo " + got, 5000))
    val (back, re2) = data_of(TcpSocket.read(c, 4096, 5000))
    TcpSocket.close(s)
    TcpSocket.close(c)
    return pair_code(de, ae) + back.len() + we + re + we2 + re2
''')
tcp.add('send_recv_many_small', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
    val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
    var n = pair_code(de, ae)
    for k in range(10) {
        val we = done(TcpSocket.write(c, "message {k} of {i}", 5000))
        val (got, re) = data_of(TcpSocket.read(s, 64, 5000))
        n += got.len() + we + re
    }
    TcpSocket.close(c)
    TcpSocket.close(s)
    return n
''')
tcp.add('send_recv_binary', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
    val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
    val data = String.from_byte(0) + text(i) + String.from_byte(0) + String.from_byte(255)
    val we = done(TcpSocket.write(c, data, 5000))
    val (got, re) = data_of(TcpSocket.read(s, 4096, 5000))
    TcpSocket.close(s)
    TcpSocket.close(c)
    var n = pair_code(de, ae) + we + re
    if got == data {
        n += 1
    }
    return n
''')
# The reader is a task of its own: 1 MiB does not fit the socket buffers.
# It reads until the end of the stream, which is a null and no error.
tcp.add('send_recv_large_task', '''
    val drain = spawn("drain") {
        val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
        var total = 0
        var going = ae == 0
        while going {
            match TcpSocket.read(s, 65536, 5000) {
                Result.Ok(d) -> {
                    if d != null {
                        total += d.byte_len()
                    } else {
                        going = false
                    }
                }
                Result.Err(e) -> {
                    total -= net_err(e)
                    going = false
                }
            }
        }
        TcpSocket.close(s)
        return total
    }
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
    val we = done(TcpSocket.write(c, "0123456789abcdef".repeat(65536), 20000))
    TcpSocket.close(c)
    val total = await drain
    return de + we + 1048576 - total
''', slow=True)
tcp.add('echo_task', '''
    val server = spawn("echo") {
        val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
        val (got, re) = data_of(TcpSocket.read(s, 4096, 5000))
        val we = done(TcpSocket.write(s, got, 5000))
        TcpSocket.close(s)
        return ae + re + we
    }
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
    val we = done(TcpSocket.write(c, text(i), 5000))
    val (back, re) = data_of(TcpSocket.read(c, 4096, 5000))
    TcpSocket.close(c)
    val served = await server
    return de + we + re + back.len() + served
''')
tcp.add('read_end_of_stream', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
    val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
    TcpSocket.close(c)
    var n = pair_code(de, ae)
    match TcpSocket.read(s, 4096, 5000) {
        Result.Ok(got) -> {
            if got != null {
                n += 1 + got.len()
            }
        }
        Result.Err(e) -> { n += net_err(e) }
    }
    TcpSocket.close(s)
    return n
''')
tcp.add('read_timeout', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
    val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
    val (got, re) = data_of(TcpSocket.read(s, 4096, 1))
    TcpSocket.close(s)
    TcpSocket.close(c)
    return pair_code(de, ae) + got.len() + re
''', slow=True)
tcp.add('read_zero_bytes_wanted', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
    val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
    val we = done(TcpSocket.write(c, text(i), 5000))
    val (got, re) = data_of(TcpSocket.read(s, 0, 100))
    val (neg, re2) = data_of(TcpSocket.read(s, -5, 100))
    TcpSocket.close(s)
    TcpSocket.close(c)
    return pair_code(de, ae) + we + got.len() + neg.len() + re + re2
''')
tcp.add('write_after_peer_close', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
    val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
    TcpSocket.close(s)
    var n = pair_code(de, ae)
    for k in range(3) {
        n += done(TcpSocket.write(c, text(i), 1000))
    }
    TcpSocket.close(c)
    return n
''')
tcp.add('use_after_close', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
    val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
    TcpSocket.close(c)
    TcpSocket.close(c)
    TcpSocket.close(s)
    val we = done(TcpSocket.write(c, text(i), 100))
    val (got, re) = data_of(TcpSocket.read(c, 64, 100))
    return pair_code(de, ae) + we + got.len() + re
''')
tcp.add('dial_refused', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", 1, 2000))
    TcpSocket.close(c)
    return de
''')
tcp.add('dial_invalid_arguments', '''
    val (a, e1) = tcp_of(Net.tcp_dial("127.0.0.1", 70000, 500))
    val (b, e2) = tcp_of(Net.tcp_dial("127.0.0.1", -1, 500))
    val (c, e3) = tcp_of(Net.tcp_dial("", TCP.port, 500))
    val (d, e4) = tcp_of(Net.tcp_dial("127.0.0.1" + String.from_byte(0) + "x{i}", TCP.port, 500))
    TcpSocket.close(a)
    TcpSocket.close(b)
    TcpSocket.close(c)
    TcpSocket.close(d)
    return e1 + e2 + e3 + e4
''')
tcp.add('listen_close', '''
    var n = 0
    for k in range(3) {
        val (l, e) = listener_of(Net.tcp_listen("127.0.0.1", TCP.port + 300 + (i + k) % 100))
        n += e
        TcpListener.close(l)
    }
    return n
''')
tcp.add('listen_address_in_use', '''
    val (l, e) = listener_of(Net.tcp_listen("127.0.0.1", TCP.port))
    val (m, e2) = listener_of(Net.tcp_listen("127.0.0.1", 70000 + i))
    val (o, e3) = listener_of(Net.tcp_listen("not an address {i}" + String.from_byte(0), 0))
    TcpListener.close(l)
    TcpListener.close(m)
    TcpListener.close(o)
    return e + e2 + e3
''')
tcp.add('accept_timeout', '''
    val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 1))
    TcpSocket.close(s)
    return ae
''', slow=True)
tcp.add('accept_backlog_of_five', '''
    var clients: [TcpSocket] = []
    var n = 0
    for k in range(5) {
        val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
        n += de
        clients.push(c)
    }
    for k in range(5) {
        val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
        n += ae
        TcpSocket.close(s)
    }
    for c in clients {
        TcpSocket.close(c)
    }
    return n
''')
tcp.add('dropped_unread_data', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TCP.port, 5000))
    val (s, ae) = tcp_of(TcpListener.accept(TCP.listener, 5000))
    val we = done(TcpSocket.write(c, text(i).repeat(50), 5000))
    TcpSocket.close(s)
    TcpSocket.close(c)
    return pair_code(de, ae) + we
''')
tcp.add('address_parse_format', '''
    return v4_size(IPv4Addr.parse("192.168.{i % 256}.7")) + v6_size(IPv6Addr.parse("2001:db8::{i % 9}")) + v6_size(IPv6Addr.parse("fe80::1%25eth{i % 4}"))
''')
# An address value that names no address cannot be written out (`format`
# stops the program); a send to one is the error that carries its text.
tcp.add('address_parse_error', '''
    val none = UdpSocket(-1, 0)
    var n = v4_size(IPv4Addr.parse("300.1.1.{i}")) + v6_size(IPv6Addr.parse("::g{i}")) + v6_size(IPv6Addr.parse("fe80::1%")) + v4_size(IPv4Addr.parse(""))
    n += done(Net.udp_sendto_v4(none, "x", IPv4Addr(256, 0, 0, 1 + i % 200), 9, 10))
    n += done(Net.udp_sendto_v6(none, "x", IPv6Addr("short {i}", ""), 9, 10))
    return n
''')
# Address literals and localhost (the hosts file): no resolver is asked.
tcp.add('lookup_host_literal', '''
    var n = 0
    match Net.lookup_host("127.0.0.{1 + i % 200}", 5000) {
        Result.Ok(v4) -> {
            for a in v4 {
                n += address_size(a)
            }
        }
        Result.Err(e) -> { n += net_err(e) }
    }
    match Net.lookup_host("2001:0db8:0000:0000:0000:0000:0000:{1000 + i % 1000}", 5000) {
        Result.Ok(v6) -> {
            for a in v6 {
                n += address_size(a)
            }
        }
        Result.Err(e) -> { n += net_err(e) }
    }
    return n
''')
tcp.add('lookup_host_localhost', '''
    match Net.lookup_host("localhost", 5000) {
        Result.Ok(addrs) -> { return addrs.len() }
        Result.Err(e) -> { return net_err(e) }
    }
    return 0
''')
tcp.add('lookup_host_error', '''
    var n = 0
    match Net.lookup_host("", 1000) {
        Result.Ok(a) -> { n += a.len() }
        Result.Err(e) -> { n += net_err(e) }
    }
    match Net.lookup_host("127.0.0.1" + String.from_byte(0) + "evil{i}", 1000) {
        Result.Ok(b) -> { n += b.len() }
        Result.Err(e) -> { n += net_err(e) }
    }
    return n
''')

UDP_DECLS = PORT_DECLS + NEVER_CAME + NET_DECLS + '''
object UdpEnv {
    val receiver: UdpSocket
    val port: Int
}

-- The socket every scenario sends to: bound once, here.
func udp_open() -> UdpEnv {
    val p = first_port()
    for k in range(200) {
        val (s, e) = udp_of(Net.udp_bind("127.0.0.1", p + k))
        if e == 0 {
            return UdpEnv(s, p + k)
        }
    }
    println("LEAKSKIP no free port")
    return UdpEnv(UdpSocket(-1, 0), 0)
}

val UDP = udp_open()

-- The datagram of a receive and 0, or an empty one and the error.
func packet_of(r: Result[UdpPacket, NetError]) -> (UdpPacket, Int) {
    match r {
        Result.Ok(p) -> { return (p, 0) }
        Result.Err(e) -> { return (UdpPacket("", "", 0, false), net_err(e)) }
    }
    return (UdpPacket("", "", 0, false), 0)
}

func timed_out(e: NetError) -> Bool {
    match e {
        NetError.TimedOut(ep, t, w) -> { return true }
        else -> { return false }
    }
    return false
}

-- A datagram a scenario has just sent to the receiver.
func expect_packet(max_bytes: Int) -> UdpPacket {
    match UdpSocket.recvfrom(UDP.receiver, max_bytes, 1000) {
        Result.Ok(p) -> { return p }
        Result.Err(e) -> {
            if timed_out(e) {
                never_came("recvfrom")
            }
        }
    }
    return UdpPacket("", "", 0, false)
}

func loopback() -> IPv4Addr {
    return IPv4Addr.parse("127.0.0.1").value_or(IPv4Addr(127, 0, 0, 1))
}
'''

udp = module('udp', ['net', 'os'], UDP_DECLS, needs=['net'])
udp.add('bind_close', '''
    val (s, e) = udp_of(Net.udp_bind("127.0.0.1", 0))
    UdpSocket.close(s)
    UdpSocket.close(s)
    return e
''')
udp.add('send_recv', '''
    val (s, e) = udp_of(Net.udp_bind("127.0.0.1", 0))
    val se = done(Net.udp_sendto_v4(s, text(i), loopback(), UDP.port, 1000))
    val p = expect_packet(2048)
    UdpSocket.close(s)
    var n = e + se + p.data.len() + p.address.len() + p.port % 2
    if p.truncated {
        n += 1
    }
    return n
''')
udp.add('send_recv_reply', '''
    val (s, e) = udp_of(Net.udp_bind("127.0.0.1", 0))
    val se = done(Net.udp_sendto_v4(s, "ping {i}", loopback(), UDP.port, 1000))
    val p = expect_packet(2048)
    val from = IPv4Addr.parse(p.address).value_or(IPv4Addr(0, 0, 0, 0))
    val se2 = done(Net.udp_sendto_v4(UDP.receiver, "pong " + p.data, from, p.port, 1000))
    val (q, qe) = packet_of(UdpSocket.recvfrom(s, 2048, 1000))
    UdpSocket.close(s)
    return e + se + se2 + q.data.len() + qe
''')
udp.add('send_recv_burst', '''
    val (s, e) = udp_of(Net.udp_bind("127.0.0.1", 0))
    var n = e
    for k in range(8) {
        n += done(Net.udp_sendto_v4(s, "datagram {k} of {i}", loopback(), UDP.port, 1000))
    }
    for k in range(8) {
        val p = expect_packet(2048)
        n += p.data.len()
    }
    UdpSocket.close(s)
    return n
''')
udp.add('recv_empty_datagram', '''
    val (s, e) = udp_of(Net.udp_bind("127.0.0.1", 0))
    val se = done(Net.udp_sendto_v4(s, "", loopback(), UDP.port, 1000))
    val p = expect_packet(2048)
    UdpSocket.close(s)
    return e + se + p.data.len()
''')
# A datagram longer than the receive asks for is a datagram, cut, and no
# error.
udp.add('recv_truncated', '''
    val (s, e) = udp_of(Net.udp_bind("127.0.0.1", 0))
    val se = done(Net.udp_sendto_v4(s, text(i).repeat(20), loopback(), UDP.port, 1000))
    val p = expect_packet(16)
    UdpSocket.close(s)
    var n = e + se + p.data.len()
    if p.truncated {
        n += 1
    }
    return n
''')
# 8192 bytes: the largest round size every system sends. macOS refuses a
# datagram over 9216 bytes by default (net.inet.udp.maxdgram, docs/networking.md),
# so the 32768 this sent never left there and the receiver waited for a
# peer that was not coming (#2243).
udp.add('recv_large', '''
    val (s, e) = udp_of(Net.udp_bind("127.0.0.1", 0))
    val se = done(Net.udp_sendto_v4(s, "0123456789abcdef".repeat(512), loopback(), UDP.port, 1000))
    val p = expect_packet(65536)
    UdpSocket.close(s)
    return e + se + 8192 - p.data.byte_len()
''')
udp.add('recv_timeout', '''
    val (p, pe) = packet_of(UdpSocket.recvfrom(UDP.receiver, 2048, 1))
    return p.data.len() + p.address.len() + pe
''', slow=True)
udp.add('recv_invalid_size', '''
    val (p, pe) = packet_of(UdpSocket.recvfrom(UDP.receiver, 0, 10))
    val (q, qe) = packet_of(UdpSocket.recvfrom(UdpSocket(-1, 0), 64, 10))
    return pe + qe + p.data.len()
''')
udp.add('send_too_large', '''
    val (s, e) = udp_of(Net.udp_bind("127.0.0.1", 0))
    val se = done(Net.udp_sendto_v4(s, "x".repeat(70000), loopback(), UDP.port, 1000))
    UdpSocket.close(s)
    return e + se
''')
udp.add('send_invalid_arguments', '''
    val (s, e) = udp_of(Net.udp_bind("127.0.0.1", 0))
    val e1 = done(Net.udp_sendto_v4(s, "x{i}", loopback(), 70000, 100))
    val e2 = done(Net.udp_sendto_v4(s, "x{i}", IPv4Addr(127, 0, 0, 300), 9, 100))
    UdpSocket.close(s)
    val e3 = done(Net.udp_sendto_v4(s, "after close {i}", loopback(), UDP.port, 100))
    return e + e1 + e2 + e3
''')
udp.add('bind_error', '''
    -- The receiver's port is in use: NetError.AddressInUse. (The close is
    -- of a value that names no socket, and does nothing.)
    val (a, e) = udp_of(Net.udp_bind("127.0.0.1", UDP.port))
    UdpSocket.close(a)
    val (b, e2) = udp_of(Net.udp_bind("127.0.0.1", 65536 + i))
    val (c, e3) = udp_of(Net.udp_bind("no address {i}" + String.from_byte(0), 0))
    UdpSocket.close(b)
    UdpSocket.close(c)
    return e + e2 + e3
''')
# IPv6 loopback, where the machine has one; an error path where not.
udp.add('send_recv_ipv6', '''
    val (r, e) = udp_of(Net.udp_bind("::1", UDP.port))
    val (s, e2) = udp_of(Net.udp_bind("::1", 0))
    var n = e + e2
    match IPv6Addr.parse("::1") {
        Result.Ok(six) -> {
            val se = done(Net.udp_sendto_v6(s, text(i), six, UDP.port, 1000))
            n += se
            if e == 0 and se == 0 {
                val (p, pe) = packet_of(UdpSocket.recvfrom(r, 2048, 1000))
                n += p.data.len() + p.address.len() + pe
            }
        }
        Result.Err(pe) -> { n += net_err(pe) }
    }
    UdpSocket.close(s)
    UdpSocket.close(r)
    return n
''')
udp.add('packets_in_list', '''
    val (s, e) = udp_of(Net.udp_bind("127.0.0.1", 0))
    var got: [UdpPacket] = []
    var n = e
    for k in range(4) {
        n += done(Net.udp_sendto_v4(s, text(i + k), loopback(), UDP.port, 1000))
        got.push(expect_packet(2048))
    }
    UdpSocket.close(s)
    for p in got {
        n += p.data.len() + p.address.len()
    }
    return n
''')


# ------------------------------------------------------------------- http

# What the HTTP programs do with a Result of http: read every part of the
# error (which failure it was as a number, the lengths of its texts), and
# take the value out where a scenario goes on without it. A server, a
# connection, a request and a response have a stand-in that names nothing
# (the calls on it fail); a client, a poller and the TLS values have none,
# so the helpers for those take the Result.
HTTP_ERR_DECLS = r'''
func tls_err(e: TlsError) -> Int {
    match e {
        TlsError.Unavailable -> { return 1 }
        TlsError.InvalidArgument(a) -> { return 2 + a.len() }
        TlsError.Context(_, t) -> { return 3 + t.len() }
        TlsError.TrustStore(f, _, t) -> { return 4 + f.len() + t.len() }
        TlsError.Certificate(f, _, t) -> { return 5 + f.len() + t.len() }
        TlsError.PrivateKey(f, _, t) -> { return 6 + f.len() + t.len() }
        TlsError.Handshake(_, t, _) -> { return 7 + t.len() }
        TlsError.Verify(name, _, t) -> { return 8 + name.len() + t.len() }
        TlsError.Read(_, t, _) -> { return 9 + t.len() }
        TlsError.Write(_, t, _) -> { return 10 + t.len() }
        TlsError.ClosedByPeer(phase) -> { return 11 + phase.len() }
        TlsError.TimedOut(phase) -> { return 12 + phase.len() }
        TlsError.OutOfMemory -> { return 13 }
    }
    return 0
}

func http_err(e: HttpError) -> Int {
    match e {
        HttpError.InvalidArgument(a) -> { return 101 + a.len() }
        HttpError.BadUrl(u, _) -> { return 102 + u.len() }
        HttpError.UnsupportedScheme(s) -> { return 103 + s.len() }
        HttpError.Resolve(h, _, m) -> { return 104 + h.len() + m.len() }
        HttpError.Connect(h, _, _, m) -> { return 105 + h.len() + m.len() }
        HttpError.Tls(t) -> { return 106 + tls_err(t) }
        HttpError.Send(_, m, _) -> { return 107 + m.len() }
        HttpError.Receive(_, _, m) -> { return 108 + m.len() }
        HttpError.TimedOut(phase, _, _) -> { return 109 + phase.len() }
        HttpError.Cancelled(phase, _) -> { return 118 + phase.len() }
        HttpError.Truncated(_, _) -> { return 110 }
        HttpError.Malformed(_, part) -> { return 111 + part.len() }
        HttpError.UnsupportedTransfer(_) -> { return 112 }
        HttpError.HeadersTooLarge(_) -> { return 113 }
        HttpError.BodyTooLarge(_, _, _) -> { return 114 }
        HttpError.File(path, _, m) -> { return 115 + path.len() + m.len() }
        HttpError.Closed -> { return 116 }
        HttpError.OutOfMemory -> { return 117 }
    }
    return 0
}

-- Why a listener did not open, for the LEAKSKIP line.
func why(e: HttpError) -> String {
    match e {
        HttpError.Connect(_, _, _, m) -> { return m }
        HttpError.Resolve(_, _, m) -> { return m }
        else -> { return "{e}" }
    }
    return ""
}

func timed_out(e: HttpError) -> Bool {
    match e {
        HttpError.TimedOut(_, _, _) -> { return true }
        else -> { return false }
    }
    return false
}

-- 0, or the error.
func err_of[T](r: Result[T, HttpError]) -> Int {
    match r {
        Result.Ok(_) -> { return 0 }
        Result.Err(e) -> { return http_err(e) }
    }
    return 0
}

-- The library makes every HttpServer and HttpConnection (#1970): no value
-- written by hand stands for the one a failed listen or accept did not
-- give. What stands for it is a server and a connection the library made
-- and this program closed: a call on one is HttpError.Closed and a close
-- of one does nothing. `ok` is false when they could not be made (no
-- listener: the LEAKSKIP line says why); the scenarios then do nothing.
object HttpStandIns {
    val server: Result[HttpServer, HttpError]
    val connection: Result[HttpConnection, HttpError]
    val ok: Bool
}

func stand_ins() -> HttpStandIns {
    var listening = Http.listen("127.0.0.1", 0)
    var tries = 0
    while listening.is_err() and tries < 90 {
        Time.sleep(1000)
        listening = Http.listen("127.0.0.1", 0)
        tries += 1
    }
    match listening {
        Result.Ok(server) -> {
            val dialed = Net.tcp_dial("127.0.0.1", HttpServer.port(server).value_or(0), 5000)
            val accepted = HttpServer.accept(server, 5000)
            match accepted {
                Result.Ok(connection) -> { HttpConnection.close(connection) }
                Result.Err(e) -> { println("LEAKSKIP no connection: {why(e)}") }
            }
            match dialed {
                Result.Ok(c) -> { TcpSocket.close(c) }
                Result.Err(_) -> {}
            }
            HttpServer.close(server)
            return HttpStandIns(listening, accepted, accepted.is_ok())
        }
        Result.Err(e) -> { println("LEAKSKIP no listener: {why(e)}") }
    }
    return HttpStandIns(listening, Result.Err(HttpError.Closed), false)
}

val STAND_INS = stand_ins()

func no_server() -> HttpServer {
    return STAND_INS.server.expect("the stand-in for a server")
}

func no_connection() -> HttpConnection {
    return STAND_INS.connection.expect("the stand-in for a connection")
}

-- The server of a listen and 0, or a server that names nothing and the
-- error.
func server_of(r: Result[HttpServer, HttpError]) -> (HttpServer, Int) {
    match r {
        Result.Ok(s) -> { return (s, 0) }
        Result.Err(e) -> { return (no_server(), http_err(e)) }
    }
    return (no_server(), 0)
}

func conn_of(r: Result[HttpConnection, HttpError]) -> (HttpConnection, Int) {
    match r {
        Result.Ok(c) -> { return (c, 0) }
        Result.Err(e) -> { return (no_connection(), http_err(e)) }
    }
    return (no_connection(), 0)
}

-- The request and 0, or an empty request and the error.
func request_of(r: Result[HttpRequest, HttpError]) -> (HttpRequest, Int) {
    match r {
        Result.Ok(q) -> { return (q, 0) }
        Result.Err(e) -> { return (HttpRequest("", "", "", "", "", "", "", false), http_err(e)) }
    }
    return (HttpRequest("", "", "", "", "", "", "", false), 0)
}

-- The port, 0 when the server has none.
func port_of(r: Result[Int, HttpError]) -> Int {
    match r {
        Result.Ok(p) -> { return p }
        Result.Err(_) -> { return 0 }
    }
    return 0
}

-- A send or a park: 0, or the error.
func sent(r: Result[Void, HttpError]) -> Int {
    match r {
        Result.Ok(_) -> { return 0 }
        Result.Err(e) -> { return http_err(e) }
    }
    return 0
}

-- A response, read; or the error.
func resp(r: Result[HttpResponse, HttpError]) -> Int {
    match r {
        Result.Ok(a) -> { return a.status + a.reason.len() + a.headers.len() + a.body.byte_len() }
        Result.Err(e) -> { return http_err(e) }
    }
    return 0
}

-- Sends what a handler made; 0, or the error of the making or of the
-- sending (a response that was not made is not sent).
func respond(connection: HttpConnection, made: Result[HttpResponse, HttpError], keep: Bool, timeout: Int) -> Int {
    match made {
        Result.Ok(response) -> { return sent(HttpConnection.send_response_keep_alive(connection, response, keep, timeout)) }
        Result.Err(e) -> { return http_err(e) }
    }
    return 0
}

-- The value of a header, "" when there is none of that name.
func header_text(headers: String, name: String) -> String {
    val value = Http.header(headers, name)
    if value != null {
        return value
    }
    return ""
}

-- A request on a client that may not have opened: the response read, or
-- the error of the request, or the error of the open.
func client_request(opened: Result[HttpClient, HttpError], method: String, target: String, headers: String, body: String, max_body_bytes: Int, timeout: Int) -> Int {
    match opened {
        Result.Ok(client) -> { return resp(HttpClient.request(client, method, target, headers, body, max_body_bytes, timeout)) }
        Result.Err(e) -> { return http_err(e) }
    }
    return 0
}

func client_close(opened: Result[HttpClient, HttpError]) {
    match opened {
        Result.Ok(client) -> { HttpClient.close(client) }
        Result.Err(_) -> {}
    }
}
'''

# The server side of the HTTP programs. `serve_connection` is what a
# scenario runs as its bound task: one accepted connection, answered until
# the client closes it or asks for no keep-alive.
HTTP_SERVER_DECLS = TMP_DECLS + NEVER_CAME + NET_DECLS + HTTP_ERR_DECLS + r'''
-- The environment keeps what the listen returned; `ok` says whether it
-- is a listener, and the scenarios do nothing when it is not.
object HttpEnv {
    val listening: Result[HttpServer, HttpError]
    val port: Int
    val base: String
    val ok: Bool
}

-- The listener of every scenario: opened once, here, on a port the system
-- chose, and open until the program exits.
func http_open() -> HttpEnv {
    var listening = Http.listen("127.0.0.1", 0)
    var tries = 0
    while listening.is_err() and tries < 90 {
        Time.sleep(1000)
        listening = Http.listen("127.0.0.1", 0)
        tries += 1
    }
    match listening {
        Result.Ok(server) -> {
            val port = port_of(HttpServer.port(server))
            return HttpEnv(listening, port, "http://127.0.0.1:{port}", STAND_INS.ok)
        }
        Result.Err(e) -> {
            println("LEAKSKIP no listener: {why(e)}")
        }
    }
    return HttpEnv(listening, 0, "", false)
}

val HTTP = http_open()

-- The listener; the scenarios ask for it only when HTTP.ok.
func http_server() -> HttpServer {
    return HTTP.listening.expect("the listener")
}

-- What the server answers: a response, or why it could not make one (the
-- file of /no-file is not there).
func route(request: HttpRequest) -> Result[HttpResponse, HttpError] {
    if request.method == "HEAD" {
        -- (a kept connection must carry no body after the answer to a HEAD)
        return Http.response(200, "X-Head: {request.path}", "")
    }
    if request.path == "/text" {
        return Result.Ok(Http.text_response(200, "plain text for {request.query}"))
    }
    if request.path == "/json" {
        return Result.Ok(Http.json_response(200, "\{\"method\": \"{request.method}\", \"length\": {request.body.byte_len()}}"))
    }
    if request.path == "/html" {
        return Result.Ok(Http.html_response(200, "<html><body><h1>{request.target}</h1></body></html>"))
    }
    if request.path == "/echo" {
        return Http.response(201, "Content-Type: application/octet-stream\r\nX-Echo-Agent: {header_text(request.headers, "user-agent")}\r\nX-Token: {header_text(request.headers, "X-Token")}", request.body)
    }
    if request.path == "/big" {
        return Result.Ok(Http.text_response(200, "0123456789abcdef".repeat(16384)))
    }
    if request.path == "/empty" {
        return Http.response(204, "", "")
    }
    if request.path == "/file" {
        return Http.file_response(200, tmp_path("served.txt"), "text/plain", 1048576)
    }
    if request.path == "/no-file" {
        return Http.file_response(200, tmp_path("not-there.txt"), "text/plain", 1048576)
    }
    return Result.Ok(Http.json_response(404, "\{\"error\": \"no route {request.path}\"}"))
}

-- Answers the requests of one connection; the number answered, or the
-- accept error negated.
func serve_connection(limit: Int) -> Int {
    val (connection, ae) = conn_of(HttpServer.accept(http_server(), 5000))
    if ae != 0 {
        never_came("accept")
        return 0 - ae
    }
    var served = 0
    var running = true
    while running {
        val (request, re) = request_of(HttpConnection.read_request(connection, 16384, 1048576, 5000))
        if re != 0 {
            running = false
        } else {
            served += 1
            val keep = request.keep_alive and served < limit
            running = respond(connection, route(request), keep, 5000) == 0 and keep
        }
    }
    HttpConnection.close(connection)
    return served
}
'''

# A second listener, a plain TCP one, for the answers no HttpServer sends:
# chunked, delimited by the close, cut short, not HTTP at all.
RAW_SERVER_DECLS = PORT_DECLS + r'''
object RawEnv {
    val listener: TcpListener
    val port: Int
}

func raw_open() -> RawEnv {
    val p = first_port()
    for k in range(200) {
        val (l, e) = listener_of(Net.tcp_listen("127.0.0.1", p + k))
        if e == 0 {
            return RawEnv(l, p + k)
        }
    }
    println("LEAKSKIP no free port")
    return RawEnv(TcpListener(-1, 0), 0)
}

val RAW = raw_open()

-- Reads one request off a TCP connection and writes `answer` as it is.
func raw_answer(answer: String) -> Int {
    val (s, ae) = tcp_of(TcpListener.accept(RAW.listener, 5000))
    if ae != 0 {
        never_came("accept")
        return 0 - ae
    }
    val (request, re) = data_of(TcpSocket.read(s, 16384, 5000))
    val we = done(TcpSocket.write(s, answer, 5000))
    TcpSocket.close(s)
    return request.len() + re + we
}
'''

http = module('http', ['http', 'net', 'os'], HTTP_SERVER_DECLS + RAW_SERVER_DECLS,
              needs=['net', 'tmpdir'])
http.guard = '''    if not HTTP.ok {
        return 0
    }
'''

for name, path in (('text', '/text?q={i}'), ('json', '/json'), ('html', '/html?page={i}'),
                   ('not_found', '/nothing/{i}'), ('big_body', '/big'), ('empty_body', '/empty')):
    http.add('get_%s' % name, '''
    val server = spawn("server") {
        return serve_connection(1)
    }
    val r = Http.get("{HTTP.base}%s", 5000)
    val served = await server
    return resp(r) + served
''' % path)
http.add('post_json', r'''
    val server = spawn("server") {
        return serve_connection(1)
    }
    val r = Http.post_json("{HTTP.base}/json", "\{\"name\": \"{text(i)}\"}", 5000)
    val served = await server
    return resp(r) + served
''')
http.add('request_put_with_headers', r'''
    val server = spawn("server") {
        return serve_connection(1)
    }
    val r = Http.request("PUT", "{HTTP.base}/echo", "X-Token: {text(i)}\r\nUser-Agent: leak/{i}\r\nContent-Type: text/plain", text(i).repeat(10), 1048576, 5000)
    val served = await server
    var n = resp(r) + served
    match r {
        Result.Ok(answer) -> { n += header_text(answer.headers, "x-token").len() + header_text(answer.headers, "X-Absent").len() }
        Result.Err(_) -> {}
    }
    return n
''')
http.add('request_head', '''
    val server = spawn("server") {
        return serve_connection(1)
    }
    val r = Http.request("HEAD", "{HTTP.base}/big", "", "", 1048576, 5000)
    val served = await server
    return resp(r) + served
''')
http.add('request_large_body', '''
    val server = spawn("server") {
        return serve_connection(1)
    }
    val r = Http.request("POST", "{HTTP.base}/echo", "", "0123456789abcdef".repeat(8192), 1048576, 5000)
    val served = await server
    return resp(r) + served
''')
http.add('response_over_body_limit', '''
    val server = spawn("server") {
        return serve_connection(1)
    }
    val r = Http.request("GET", "{HTTP.base}/big", "", "", 1000, 5000)
    val served = await server
    return resp(r) + served
''')
http.add('request_body_over_server_limit', '''
    val server = spawn("server") {
        val (connection, ae) = conn_of(HttpServer.accept(http_server(), 5000))
        if ae != 0 {
            return 0 - ae
        }
        val (request, re) = request_of(HttpConnection.read_request(connection, 16384, 100, 5000))
        val se = sent(HttpConnection.send_response(connection, Http.text_response(413, "too large"), 5000))
        HttpConnection.close(connection)
        return re + se
    }
    val r = Http.request("POST", "{HTTP.base}/echo", "", text(i).repeat(100), 1048576, 5000)
    val served = await server
    return resp(r) + served
''')
http.add('serve_file', '''
    var n = 0
    if IO.write_file(tmp_path("served.txt"), text(i).repeat(30)).is_ok() {
        n += 1
    }
    val server = spawn("server") {
        return serve_connection(1)
    }
    val r = Http.get("{HTTP.base}/file", 5000)
    val served = await server
    if IO.delete_file(tmp_path("served.txt")).is_ok() {
        n += 1
    }
    return n + resp(r) + served
''')
http.add('serve_missing_file', '''
    val server = spawn("server") {
        return serve_connection(1)
    }
    val r = Http.get("{HTTP.base}/no-file", 5000)
    val served = await server
    return resp(r) + served
''')
http.add('response_constructors_unsent', r'''
    val a = Http.response(200, "X-A: {i}\r\nX-B: two", text(i))
    val b = Http.json_response(200, "\{\"i\": {i}}")
    val c = Http.html_response(500, "<p>{text(i)}</p>")
    val d = Http.text_response(404, text(i))
    val e = Http.file_response(200, tmp_path("not-there.txt"), "text/plain", 100)
    val f = Http.response(200, "Bad Header Line {i}", "")
    val g = Http.response(99, "", text(i))
    return resp(a) + b.status + b.headers.len() + b.body.byte_len() + c.status + c.reason.len() + c.body.byte_len() + d.status + d.body.byte_len() + resp(e) + resp(f) + resp(g)
''')
http.add('header_lookup', r'''
    val block = "Content-Type: application/json\r\nX-Request-Id: {text(i)}\r\nSet-Cookie: a={i}\r\nSet-Cookie: b=2"
    return header_text(block, "content-type").len() + header_text(block, "X-REQUEST-ID").len() + header_text(block, "set-cookie").len() + header_text(block, "absent").len() + header_text("", "x").len()
''')
http.add('get_connection_refused', '''
    val r = Http.get("http://127.0.0.1:1/x{i}", 2000)
    return resp(r)
''')
http.add('get_bad_url', '''
    val a = Http.get("not a url {i}", 500)
    val b = Http.get("ftp://127.0.0.1/{i}", 500)
    val c = Http.get("http://127.0.0.1:99999/{i}", 500)
    val d = Http.get("", 500)
    val e = Http.get("http://", 500)
    return resp(a) + resp(b) + resp(c) + resp(d) + resp(e)
''')
http.add('request_rejected_headers', r'''
    val a = Http.request("GET", "{HTTP.base}/text", "Host: evil{i}", "", 1000, 500)
    val b = Http.request("GET", "{HTTP.base}/text", "X-A: 1\r\nContent-Length: 5", "", 1000, 500)
    val c = Http.request("GET", "{HTTP.base}/text", "no colon here {i}", "", 1000, 500)
    val d = Http.request("BAD METHOD", "{HTTP.base}/text", "", "", 1000, 500)
    return resp(a) + resp(b) + resp(c) + resp(d)
''')
http.add('client_times_out', '''
    val server = spawn("server") {
        val (connection, ae) = conn_of(HttpServer.accept(http_server(), 5000))
        if ae != 0 {
            return 0 - ae
        }
        val (request, re) = request_of(HttpConnection.read_request(connection, 16384, 1024, 5000))
        Time.sleep(30)
        HttpConnection.close(connection)
        return re
    }
    val r = Http.get("{HTTP.base}/text", 10)
    val served = await server
    return resp(r) + served
''', slow=True)
http.add('server_accept_times_out', '''
    val (connection, ae) = conn_of(HttpServer.accept(http_server(), 1))
    if ae == 0 {
        HttpConnection.close(connection)
    }
    return ae
''', slow=True)
http.add('server_read_times_out', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", HTTP.port, 5000))
    val (connection, ae) = conn_of(HttpServer.accept(http_server(), 5000))
    val we = done(TcpSocket.write(c, "GET /partial HTTP/1.1\\r\\nHost: x", 1000))
    val (request, re) = request_of(HttpConnection.read_request(connection, 16384, 1024, 2))
    HttpConnection.close(connection)
    TcpSocket.close(c)
    return de + ae + we + re
''', slow=True)
# A request written on a plain socket; the accept completes after the dial
# on loopback, so one task plays both sides.
for name, raw in (
        ('garbage', 'this is not http {i}\\r\\n\\r\\n'),
        ('no_host', 'GET /text HTTP/1.1\\r\\nX-A: {i}\\r\\n\\r\\n'),
        ('two_lengths', 'POST /echo HTTP/1.1\\r\\nHost: x\\r\\nContent-Length: 3\\r\\nContent-Length: 4\\r\\n\\r\\nabcd'),
        ('bad_chunk', 'POST /echo HTTP/1.1\\r\\nHost: x\\r\\nTransfer-Encoding: chunked\\r\\n\\r\\nzz\\r\\nabc'),
        ('cut_body', 'POST /echo HTTP/1.1\\r\\nHost: x\\r\\nContent-Length: 300\\r\\n\\r\\nonly this {i}'),
        ('header_too_long', 'GET /text HTTP/1.1\\r\\nHost: x\\r\\nX-Long: {"x".repeat(20000)}\\r\\n\\r\\n'),
        ('closed_at_once', ''),
):
    http.add('server_reads_%s' % name, '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", HTTP.port, 5000))
    val (connection, ae) = conn_of(HttpServer.accept(http_server(), 5000))
    val we = done(TcpSocket.write(c, "%s", 1000))
    TcpSocket.close(c)
    val (request, re) = request_of(HttpConnection.read_request(connection, 16384, 1024, 1000))
    HttpConnection.close(connection)
    return de + ae + we + re + request.method.len() + request.body.len()
''' % raw)
http.add('server_reads_chunked_request', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", HTTP.port, 5000))
    val (connection, ae) = conn_of(HttpServer.accept(http_server(), 5000))
    val we = done(TcpSocket.write(c, "POST /echo?k={i} HTTP/1.1\\r\\nHost: x\\r\\nTransfer-Encoding: chunked\\r\\n\\r\\n5\\r\\nhello\\r\\n6\\r\\n world\\r\\n0\\r\\nX-Trailer: {i}\\r\\n\\r\\n", 1000))
    val (request, qe) = request_of(HttpConnection.read_request(connection, 16384, 1024, 1000))
    val se = respond(connection, route(request), false, 1000)
    val (answer, re) = data_of(TcpSocket.read(c, 4096, 1000))
    HttpConnection.close(connection)
    TcpSocket.close(c)
    return de + ae + we + qe + request.body.len() + request.query.len() + request.version.len() + request.headers.len() + se + answer.len() + re
''', slow=True)
http.add('server_sends_to_closed_client', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", HTTP.port, 5000))
    val (connection, ae) = conn_of(HttpServer.accept(http_server(), 5000))
    val we = done(TcpSocket.write(c, "GET /big HTTP/1.1\\r\\nHost: x\\r\\n\\r\\n", 1000))
    val (request, qe) = request_of(HttpConnection.read_request(connection, 16384, 1024, 1000))
    TcpSocket.close(c)
    val se = respond(connection, route(request), false, 1000)
    val again = respond(connection, route(request), false, 1000)
    HttpConnection.close(connection)
    return de + ae + we + qe + se % 2 + again % 2
''')
# Answers written by hand on the TCP listener.
for name, answer in (
        ('chunked', 'HTTP/1.1 200 OK\\r\\nTransfer-Encoding: chunked\\r\\nX-I: {i}\\r\\n\\r\\n5\\r\\nhello\\r\\n10\\r\\n0123456789abcdef\\r\\n0\\r\\nX-Trailer: t\\r\\n\\r\\n'),
        ('close_delimited', 'HTTP/1.0 200 OK\\r\\nContent-Type: text/plain\\r\\n\\r\\nbody until the close {i}'),
        ('bad_status_line', 'HTTP/9 banana {i}\\r\\n\\r\\n'),
        ('not_http', 'SSH-2.0-OpenSSH {i}\\r\\n'),
        ('cut_body', 'HTTP/1.1 200 OK\\r\\nContent-Length: 500\\r\\n\\r\\nshort {i}'),
        ('bad_chunk', 'HTTP/1.1 200 OK\\r\\nTransfer-Encoding: chunked\\r\\n\\r\\nzz\\r\\nhello\\r\\n'),
        ('two_lengths', 'HTTP/1.1 200 OK\\r\\nContent-Length: 2\\r\\nContent-Length: 3\\r\\n\\r\\nabc'),
        ('empty_answer', ''),
        ('redirect', 'HTTP/1.1 302 Found\\r\\nLocation: http://127.0.0.1:1/elsewhere{i}\\r\\nContent-Length: 0\\r\\n\\r\\n'),
):
    http.add('client_reads_%s' % name, '''
    val server = spawn("raw") {
        return raw_answer("%s")
    }
    val r = Http.get("http://127.0.0.1:{RAW.port}/raw/{i}", 5000)
    val served = await server
    return resp(r) + served
''' % answer)
http.add('listen_close', '''
    val (server, le) = server_of(Http.listen("127.0.0.1", 0))
    val port = port_of(HttpServer.port(server))
    HttpServer.close(server)
    return le + port % 2
''', slow=True)
http.add('listen_error', '''
    val a = Http.listen("127.0.0.1", HTTP.port)
    val b = Http.listen("127.0.0.1", 70000 + i)
    val c = Http.listen("not an address {i}" + String.from_byte(0), 0)
    return err_of(a) + err_of(b) + err_of(c)
''')
http.add('accept_then_close_unread', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", HTTP.port, 5000))
    val (connection, ae) = conn_of(HttpServer.accept(http_server(), 5000))
    TcpSocket.close(c)
    HttpConnection.close(connection)
    return de + ae

''')


# --------------------------------------------------------- http_keepalive

keep = module('http_keepalive', ['http', 'net', 'os'], HTTP_SERVER_DECLS, needs=['net', 'tmpdir'])
keep.guard = http.guard
keep.add('client_five_requests_one_connection', r'''
    val server = spawn("server") {
        return serve_connection(100)
    }
    val opened = HttpClient.open(HTTP.base, "", false, 1, 30000)
    var n = err_of(opened)
    for k in range(5) {
        n += client_request(opened, "GET", "/text?k={k}&i={i}", "", "", 1048576, 5000)
    }
    client_close(opened)
    val served = await server
    return n + served
''')
keep.add('client_mixed_methods', r'''
    val server = spawn("server") {
        return serve_connection(100)
    }
    val opened = HttpClient.open(HTTP.base + "/", "", false, 2, 30000)
    var n = err_of(opened)
    n += client_request(opened, "POST", "/json", "Content-Type: application/json", "\{\"i\": {i}}", 1048576, 5000)
    n += client_request(opened, "PUT", "/echo", "X-Token: {text(i)}", text(i), 1048576, 5000)
    n += client_request(opened, "HEAD", "/big", "", "", 1048576, 5000)
    n += client_request(opened, "GET", "/big", "", "", 1048576, 5000)
    n += client_request(opened, "DELETE", "/nothing", "", "", 1048576, 5000)
    n += client_request(opened, "GET", "/empty", "", "", 1048576, 5000)
    client_close(opened)
    val served = await server
    return n + served
''')
keep.add('client_open_close_unused', '''
    val opened = HttpClient.open(HTTP.base, "", false, 4, 30000)
    client_close(opened)
    return err_of(opened)
''')
keep.add('client_open_error', '''
    val a = HttpClient.open(HTTP.base + "/path/{i}", "", false, 1, 1000)
    val b = HttpClient.open(HTTP.base, "/no/such/ca.pem", false, 1, 1000)
    val c = HttpClient.open(HTTP.base, "", true, 1, 1000)
    val d = HttpClient.open("gopher://127.0.0.1:{i % 1000}", "", false, 1, 1000)
    val e = HttpClient.open(HTTP.base, "", false, 0, 1000)
    val f = HttpClient.open("", "", false, 1, 1000)
    val n = err_of(a) + err_of(b) + err_of(c) + err_of(d) + err_of(e) + err_of(f)
    client_close(a)
    client_close(b)
    client_close(c)
    client_close(d)
    client_close(e)
    client_close(f)
    return n
''')
keep.add('client_request_refused', '''
    val opened = HttpClient.open("http://127.0.0.1:1", "", false, 1, 1000)
    var n = err_of(opened)
    n += client_request(opened, "GET", "/x{i}", "", "", 1000, 1000)
    n += client_request(opened, "POST", "/x{i}", "", text(i), 1000, 1000)
    client_close(opened)
    return n
''')
keep.add('client_bad_target_and_headers', r'''
    val opened = HttpClient.open(HTTP.base, "", false, 1, 1000)
    var n = err_of(opened)
    n += client_request(opened, "GET", "no-slash/{i}", "", "", 1000, 500)
    n += client_request(opened, "GET", "", "", "", 1000, 500)
    n += client_request(opened, "GET", "/x", "Host: evil{i}", "", 1000, 500)
    n += client_request(opened, "GET", "/x", "Connection: close\r\nX-A: 1", "", 1000, 500)
    client_close(opened)
    return n
''')
# The server closes after one answer that promised keep-alive: the client
# finds its idle connection stale and retries the GET on a new one.
keep.add('client_retries_stale_connection', '''
    val server = spawn("server") {
        var served = 0
        for k in range(2) {
            val (connection, ae) = conn_of(HttpServer.accept(http_server(), 5000))
            if ae == 0 {
                val (request, re) = request_of(HttpConnection.read_request(connection, 16384, 1024, 5000))
                if re == 0 and respond(connection, route(request), true, 5000) == 0 {
                    served += 1
                }
                HttpConnection.close(connection)
            }
        }
        return served
    }
    val opened = HttpClient.open(HTTP.base, "", false, 1, 30000)
    var n = err_of(opened)
    n += client_request(opened, "GET", "/text?first={i}", "", "", 1048576, 5000)
    Time.sleep(2)
    n += client_request(opened, "GET", "/text?second={i}", "", "", 1048576, 5000)
    client_close(opened)
    val served = await server
    return n + served
''', slow=True)
keep.add('client_server_says_close', '''
    val server = spawn("server") {
        return serve_connection(1) + serve_connection(1)
    }
    val opened = HttpClient.open(HTTP.base, "", false, 1, 30000)
    var n = err_of(opened)
    n += client_request(opened, "GET", "/text?first={i}", "", "", 1048576, 5000)
    n += client_request(opened, "GET", "/json", "", "", 1048576, 5000)
    client_close(opened)
    val served = await server
    return n + served
''')
keep.add('client_closed_with_idle_connection', '''
    val server = spawn("server") {
        return serve_connection(100)
    }
    val opened = HttpClient.open(HTTP.base, "", false, 4, 30000)
    val n = err_of(opened) + client_request(opened, "GET", "/big", "", "", 1048576, 5000)
    client_close(opened)
    val served = await server
    return n + served
''')
keep.add('client_response_over_limit', '''
    val server = spawn("server") {
        return serve_connection(100)
    }
    val opened = HttpClient.open(HTTP.base, "", false, 1, 30000)
    var n = err_of(opened)
    n += client_request(opened, "GET", "/big", "", "", 100, 5000)
    client_close(opened)
    val served = await server
    return n + served
''')
keep.add('server_keep_alive_by_hand', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", HTTP.port, 5000))
    val (connection, ae) = conn_of(HttpServer.accept(http_server(), 5000))
    var n = de + ae
    for k in range(4) {
        val we = done(TcpSocket.write(c, "GET /text?k={k} HTTP/1.1\\r\\nHost: x\\r\\n\\r\\n", 1000))
        val (request, qe) = request_of(HttpConnection.read_request(connection, 16384, 1024, 1000))
        val se = respond(connection, route(request), request.keep_alive, 1000)
        val (answer, re) = data_of(TcpSocket.read(c, 4096, 1000))
        n += we + qe + se + answer.len() + re
    }
    val we = done(TcpSocket.write(c, "GET /text HTTP/1.0\\r\\n\\r\\n", 1000))
    val (last, le) = request_of(HttpConnection.read_request(connection, 16384, 1024, 1000))
    if last.keep_alive {
        n += 1000
    }
    n += le + respond(connection, route(last), false, 1000)
    HttpConnection.close(connection)
    val (answer, re) = data_of(TcpSocket.read(c, 4096, 1000))
    TcpSocket.close(c)
    return n + we + answer.len() + re
''', slow=True)


# ------------------------------------------------------------ http_poller

# Http.poller takes over the accepting of its listener, so this program
# has a listener that only pollers accept from: opened once, like the
# others, with a poller of its own for every scenario. (A listener for
# every scenario would use up the ports of the machine: a closed
# connection keeps its port for a minute.)
POLLER_DECLS = NEVER_CAME + NET_DECLS + HTTP_ERR_DECLS + r'''
object PollEnv {
    val server: HttpServer
    val poller: HttpPoller
    val port: Int
    val base: String
}

func poll_listen() -> Result[HttpServer, HttpError] {
    var listening = Http.listen("127.0.0.1", 0)
    var tries = 0
    while listening.is_err() and tries < 90 {
        Time.sleep(1000)
        listening = Http.listen("127.0.0.1", 0)
        tries += 1
    }
    match listening {
        Result.Ok(_) -> {}
        Result.Err(e) -> { println("LEAKSKIP no listener: {why(e)}") }
    }
    return listening
}

val LISTENED = poll_listen()

-- Without a listener there is no poller, and no value to stand in for
-- one: the scenarios do nothing (the LEAKSKIP line says why).
val LISTENING = LISTENED.is_ok() and STAND_INS.ok

-- The listener; the scenarios ask for it only when LISTENING.
func listener() -> HttpServer {
    return LISTENED.expect("the listener")
}

func poll_open(idle_timeout: Int) -> PollEnv {
    val poller = Http.poller(listener(), idle_timeout).expect("a poller on the open listener")
    val port = port_of(HttpServer.port(listener()))
    return PollEnv(listener(), poller, port, "http://127.0.0.1:{port}")
}

func poll_close(env: PollEnv) {
    env.poller.close()
}

-- Answers `count` requests as the poller hands their connections out, on
-- this task (the scenarios have one client at a time).
func poll_serve(poller: HttpPoller, count: Int, park: Bool) -> Int {
    var served = 0
    var tries = 0
    while served < count and tries < 200 {
        tries += 1
        match poller.next(100) {
            Result.Ok(connection) -> {
                val (request, re) = request_of(HttpConnection.read_request(connection, 16384, 65536, 5000))
                if re != 0 {
                    poller.discard(connection)
                } else {
                    val body = "\{\"len\": {request.body.len()}, \"path\": \"{request.path}\"}"
                    val se = sent(HttpConnection.send_response_keep_alive(connection, Http.json_response(200, body), request.keep_alive and park, 5000))
                    if se == 0 and request.keep_alive and park {
                        -- (a connection the poller cannot take back is closed by park)
                        val pe = sent(poller.park(connection))
                    } else {
                        poller.discard(connection)
                    }
                    served += 1
                }
            }
            Result.Err(_) -> {}
        }
    }
    if served < count {
        never_came("poller.next")
    }
    return served
}
'''

poll = module('http_poller', ['http', 'net', 'os'], POLLER_DECLS, needs=['net'])
POLL_GUARD = '''    if not LISTENING {
        return 0
    }
'''


def poll_add(name, body, slow=False):
    poll.add(name, POLL_GUARD + body.strip('\n'), slow)


poll_add('poller_open_close_unused', '''
    val env = poll_open(1000)
    var n = env.poller.parked() + env.poller.waiting() + env.poller.accepted() + env.poller.expired()
    if not env.poller.closed() {
        n += 1
    }
    poll_close(env)
    if env.poller.closed() {
        n += 1
    }
    return n
''')
poll_add('poller_keep_alive_six_requests', '''
    val env = poll_open(60000)
    val poller = env.poller
    val server = spawn("server") {
        return poll_serve(poller, 6, true)
    }
    val opened = HttpClient.open(env.base, "", false, 1, 30000)
    var n = err_of(opened)
    for k in range(6) {
        n += client_request(opened, "POST", "/echo/{k}", "Content-Type: text/plain", text(i + k), 65536, 5000)
    }
    val served = await server
    n += env.poller.parked() + env.poller.accepted()
    client_close(opened)
    poll_close(env)
    return n + served
''')
poll_add('poller_one_shot_clients', '''
    val env = poll_open(60000)
    val poller = env.poller
    val server = spawn("server") {
        return poll_serve(poller, 3, true)
    }
    var n = 0
    for k in range(3) {
        n += resp(Http.get("{env.base}/one/{k}/{i}", 5000))
    }
    val served = await server
    poll_close(env)
    return n + served
''')
poll_add('poller_discard_after_answer', '''
    val env = poll_open(60000)
    val poller = env.poller
    val server = spawn("server") {
        return poll_serve(poller, 2, false)
    }
    val opened = HttpClient.open(env.base, "", false, 1, 30000)
    var n = err_of(opened)
    n += client_request(opened, "GET", "/a/{i}", "", "", 65536, 5000)
    n += client_request(opened, "GET", "/b/{i}", "", "", 65536, 5000)
    val served = await server
    client_close(opened)
    poll_close(env)
    return n + served
''')
poll_add('poller_closed_with_parked_connections', '''
    val env = poll_open(60000)
    val poller = env.poller
    val server = spawn("server") {
        return poll_serve(poller, 3, true)
    }
    var clients: [Result[HttpClient, HttpError]] = []
    var n = 0
    for k in range(3) {
        val opened = HttpClient.open(env.base, "", false, 1, 30000)
        n += err_of(opened) + client_request(opened, "GET", "/parked/{k}", "", "", 65536, 5000)
        clients.push(opened)
    }
    val served = await server
    n += env.poller.parked()
    poll_close(env)
    for c in clients {
        client_close(c)
    }
    return n + served
''')
poll_add('poller_closed_with_waiting_connections', '''
    val env = poll_open(60000)
    var n = 0
    var socks: [TcpSocket] = []
    for k in range(3) {
        val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", env.port, 5000))
        n += de
        socks.push(c)
    }
    val (none, ne) = conn_of(env.poller.next(5))
    if ne == 0 {
        env.poller.discard(none)
    }
    n += ne + env.poller.waiting()
    poll_close(env)
    for c in socks {
        TcpSocket.close(c)
    }
    return n
''', slow=True)
poll_add('poller_malformed_request_discarded', '''
    val env = poll_open(60000)
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", env.port, 5000))
    val we = done(TcpSocket.write(c, "not http at all {i}\\r\\n\\r\\n", 1000))
    val (ready, pe) = conn_of(env.poller.next(2000))
    var n = de + we + pe
    if pe == 0 {
        val (request, re) = request_of(HttpConnection.read_request(ready, 16384, 1024, 1000))
        n += re
        env.poller.discard(ready)
    }
    TcpSocket.close(c)
    poll_close(env)
    return n
''')
poll_add('poller_next_times_out', '''
    val env = poll_open(60000)
    val a = err_of(env.poller.next(1))
    val b = err_of(env.poller.next(0))
    poll_close(env)
    val c = err_of(env.poller.next(1))
    return a + b + c
''', slow=True)
poll_add('poller_idle_connection_expires', '''
    val env = poll_open(5)
    val opened = HttpClient.open(env.base, "", false, 1, 30000)
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", env.port, 5000))
    val (a, ae) = conn_of(env.poller.next(30))
    if ae == 0 {
        env.poller.discard(a)
    }
    val n = err_of(opened) + de + ae + env.poller.expired() + env.poller.accepted()

    TcpSocket.close(c)
    client_close(opened)
    poll_close(env)
    return n
''', slow=True)
poll_add('poller_handle_copies', '''
    val env = poll_open(1000)
    val a = env.poller
    var held: [HttpPoller] = []
    for k in range(4) {
        held.push(a)
    }
    var n = 0
    for p in held {
        n += p.accepted()
    }
    poll_close(env)
    return n
''')


# -------------------------------------------------------------- websocket

# What every program with a WebSocket reads a result with (after NET_DECLS:
# a failed connect holds a NetError).
WS_RESULTS = r'''
-- A failure as a number, with everything the error carries read once.
func ws_error(e: WebSocketError) -> Int {
    match e {
        WebSocketError.InvalidArgument(name) -> { return 1 + name.len() }
        WebSocketError.BadUrl(url, at) -> { return 2 + url.len() + at }
        WebSocketError.Connect(cause) -> { return 3 + net_err(cause) }
        WebSocketError.Tls(cause) -> {
            match cause {
                TlsError.Handshake(code, what, number) -> { return 4 + what.len() }
                TlsError.Verify(name, result, what) -> { return 4 + name.len() + what.len() }
                TlsError.TrustStore(file, code, what) -> { return 4 + file.len() + what.len() }
                TlsError.Read(code, what, number) -> { return 4 + what.len() }
                TlsError.Write(code, what, number) -> { return 4 + what.len() }
                else -> { return 4 }
            }
        }
        WebSocketError.Handshake(status, what) -> { return 5 + status + what.len() }
        WebSocketError.Protocol(what, code) -> { return 6 + what.len() + code }
        WebSocketError.MessageTooLarge(limit, announced) -> { return 7 + limit + announced }
        WebSocketError.InvalidUtf8 -> { return 8 }
        WebSocketError.ClosedByPeer(code, reason) -> { return 9 + code + reason.len() }
        WebSocketError.Closed -> { return 10 }
        WebSocketError.Transport(number, what, inside) -> {
            if inside {
                return 12 + number + what.len()
            }
            return 11 + number + what.len()
        }
        WebSocketError.TimedOut(usable) -> {
            if usable {
                return 14
            }
            return 13
        }
        WebSocketError.Failed -> { return 15 }
        WebSocketError.Cancelled(usable) -> { return 17 }
        WebSocketError.OutOfMemory -> { return 16 }
    }
    return 0
}

-- 0 when the operation succeeded.
func ws_done(r: Result[Void, WebSocketError]) -> Int {
    match r {
        Result.Ok(_) -> { return 0 }
        Result.Err(e) -> { return ws_error(e) }
    }
    return 0
}

-- 0 when the connect or the upgrade gave a socket.
func ws_opened(r: Result[WebSocket, WebSocketError]) -> Int {
    match r {
        Result.Ok(socket) -> { return 0 }
        Result.Err(e) -> { return ws_error(e) }
    }
    return 0
}

-- The socket of a connect; when it failed, a handle that names no
-- socket, on which every operation fails as closed.
func ws_socket(r: Result[WebSocket, WebSocketError]) -> WebSocket {
    match r {
        Result.Ok(socket) -> { return socket }
        Result.Err(e) -> { return WebSocket(0) }
    }
    return WebSocket(0)
}

func msg(r: Result[WebSocketMessage, WebSocketError]) -> Int {
    match r {
        Result.Ok(m) -> {
            match m {
                WebSocketMessage.Text(data) -> { return 1 + data.byte_len() }
                WebSocketMessage.Binary(data) -> { return 2 + data.byte_len() }
                WebSocketMessage.Ping(data) -> { return 9 + data.byte_len() }
                WebSocketMessage.Pong(data) -> { return 10 + data.byte_len() }
                WebSocketMessage.Close(code, reason) -> { return 8 + code + reason.byte_len() }
            }
        }
        Result.Err(e) -> { return ws_error(e) }
    }
    return 0
}
'''

WS_DECLS = NEVER_CAME + NET_DECLS + HTTP_ERR_DECLS + WS_RESULTS + r'''
object WsEnv {
    val listening: Result[HttpServer, HttpError]
    val port: Int
    val url: String
    val ok: Bool
}

-- The listener of every scenario: opened once, here.
func ws_open() -> WsEnv {
    var listening = Http.listen("127.0.0.1", 0)
    var tries = 0
    while listening.is_err() and tries < 90 {
        Time.sleep(1000)
        listening = Http.listen("127.0.0.1", 0)
        tries += 1
    }
    match listening {
        Result.Ok(server) -> {
            val port = port_of(HttpServer.port(server))
            return WsEnv(listening, port, "ws://127.0.0.1:{port}/stream", STAND_INS.ok)
        }
        Result.Err(e) -> {
            println("LEAKSKIP no listener: {why(e)}")
        }
    }
    return WsEnv(listening, 0, "", false)
}

val WS = ws_open()

-- The listener; the scenarios ask for it only when WS.ok.
func ws_server() -> HttpServer {
    return WS.listening.expect("the listener")
}

func ws_upgrade(connection: HttpConnection, request: HttpRequest, mode: Int) -> Result[WebSocket, WebSocketError] {
    if mode == 2 {
        return HttpConnection.upgrade_websocket_protocol(connection, request, "v2", 65536, 5000)
    }
    return HttpConnection.upgrade_websocket(connection, request, 65536, 5000)
}

-- What the server does on its socket, by mode (ws_serve).
func ws_session(socket: WebSocket, mode: Int) -> Int {
    if mode == 6 {
        WebSocket.abort(socket)
        return 1
    }
    if mode == 3 {
        return ws_done(WebSocket.close(socket, 1001, "going away", 2000)) + 1
    }
    var n = 0
    if mode == 4 {
        n += ws_done(WebSocket.ping(socket, "are you there", 5000))
    }
    if mode == 5 {
        n += ws_done(WebSocket.send_text(socket, "x".repeat(8000), 5000))
    }
    var running = true
    while running {
        match WebSocket.receive(socket, 5000) {
            Result.Ok(m) -> {
                match m {
                    WebSocketMessage.Text(data) -> { n += 1 + ws_done(WebSocket.send_text(socket, data, 5000)) }
                    WebSocketMessage.Binary(data) -> { n += 1 + ws_done(WebSocket.send_bytes(socket, data, 5000)) }
                    WebSocketMessage.Close(code, reason) -> { running = false }
                    else -> {}
                }
            }
            Result.Err(e) -> { running = false }
        }
    }
    WebSocket.abort(socket)
    return n
}

-- The server side of one connection, run as the scenario's bound task.
--   0  echo text and binary messages until the client closes
--   1  answer 200 without upgrading
--   2  select the subprotocol "v2", then echo
--   3  send a close first
--   4  send a ping, then echo
--   5  send 8000 bytes, then echo
--   6  abort straight after the upgrade
func ws_serve(mode: Int) -> Int {
    val (connection, ae) = conn_of(HttpServer.accept(ws_server(), 5000))
    if ae != 0 {
        never_came("accept")
        return 0 - ae
    }
    val (request, re) = request_of(HttpConnection.read_request(connection, 16384, 1024, 5000))
    if re != 0 {
        HttpConnection.close(connection)
        return 0 - re
    }
    if mode == 1 {
        val se = sent(HttpConnection.send_response(connection, Http.text_response(200, "not a websocket"), 5000))
        HttpConnection.close(connection)
        return se
    }
    match ws_upgrade(connection, request, mode) {
        Result.Ok(socket) -> { return ws_session(socket, mode) }
        Result.Err(e) -> {
            -- the connection stays the server's to close
            HttpConnection.close(connection)
            return 0 - ws_error(e)
        }
    }
    return 0
}
'''

# A message costs tens of milliseconds on loopback (the sockets of this
# module do not set TCP_NODELAY), so the long scenarios run rarely.
# A round is 0.32 s on loopback, nearly all of it waiting: an echo is 82 to
# 84 ms until WebSocket sockets have TCP_NODELAY and a frame is one write
# (#1948). The 20000 rounds of the nightly size are 107 minutes, more than
# the runner allows one run, so this program gets a quarter of the rounds
# (5000, 27 minutes). Take rounds_divisor out with the fix of #1948.
ws = module('websocket', ['http', 'websocket', 'net', 'os'], WS_DECLS, needs=['net'], fast_per_slow=16,
            rounds_divisor=4)
ws.guard = '''    if not WS.ok {
        return 0
    }
'''
ws.add('ws_echo_text', '''
    val server = spawn("server") {
        return ws_serve(0)
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c) + WebSocket.protocol(socket).len()
    n += ws_done(WebSocket.send_text(socket, text(i), 5000))
    n += msg(WebSocket.receive(socket, 5000))
    n += ws_done(WebSocket.close(socket, 1000, "done", 5000))
    return n + await server
''')
ws.add('ws_echo_binary', '''
    val server = spawn("server") {
        return ws_serve(0)
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += ws_done(WebSocket.send_bytes(socket, String.from_byte(0) + text(i) + String.from_byte(255), 5000))
    n += msg(WebSocket.receive(socket, 5000))
    n += ws_done(WebSocket.close(socket, 1000, "", 5000))
    return n + await server
''', slow=True)
ws.add('ws_echo_twenty_messages', '''
    val server = spawn("server") {
        return ws_serve(0)
    }
    val c = WebSocket.connect(WS.url, "X-Client: leak-{i}", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    for k in range(20) {
        n += ws_done(WebSocket.send_text(socket, "tick {k} {text(i)}", 5000))
        n += msg(WebSocket.receive(socket, 5000))
    }
    n += ws_done(WebSocket.close(socket, 1000, "done", 5000))
    return n + await server
''', slow=True)
ws.add('ws_echo_large_message', '''
    val server = spawn("server") {
        return ws_serve(0)
    }
    val c = WebSocket.connect(WS.url, "", 1048576, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += ws_done(WebSocket.send_bytes(socket, "0123456789abcdef".repeat(3750), 5000))
    n += msg(WebSocket.receive(socket, 5000))
    n += ws_done(WebSocket.close(socket, 1000, "done", 5000))
    return n + await server
''', slow=True)
ws.add('ws_client_ping', '''
    val server = spawn("server") {
        return ws_serve(0)
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += ws_done(WebSocket.ping(socket, "ping {i}", 5000))
    n += msg(WebSocket.receive(socket, 5000))
    if WebSocket.is_open(socket) {
        n += 1
    }
    n += ws_done(WebSocket.close(socket, 1000, "done", 5000))
    if WebSocket.is_open(socket) {
        n += 100
    }
    return n + await server
''', slow=True)
ws.add('ws_server_ping', '''
    val server = spawn("server") {
        return ws_serve(4)
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += msg(WebSocket.receive(socket, 5000))
    n += ws_done(WebSocket.send_text(socket, text(i), 5000))
    n += msg(WebSocket.receive(socket, 5000))
    n += ws_done(WebSocket.close(socket, 1000, "done", 5000))
    return n + await server
''', slow=True)
ws.add('ws_client_aborts', '''
    val server = spawn("server") {
        return ws_serve(0)
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += ws_done(WebSocket.send_text(socket, text(i), 5000))
    WebSocket.abort(socket)
    return n + await server
''', slow=True)
ws.add('ws_client_aborts_unread_messages', '''
    val server = spawn("server") {
        return ws_serve(5)
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    for k in range(5) {
        n += ws_done(WebSocket.send_text(socket, text(i + k), 5000))
    }
    Time.sleep(1)
    WebSocket.abort(socket)
    val served = await server
    return n + served % 2
''', slow=True)
# After the peer's close frame the receives and the sends fail with
# ClosedByPeer, which carries its code and reason.
ws.add('ws_server_closes_first', '''
    val server = spawn("server") {
        return ws_serve(3)
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += msg(WebSocket.receive(socket, 5000))
    n += msg(WebSocket.receive(socket, 5000)) % 2
    n += ws_done(WebSocket.send_text(socket, text(i), 1000)) % 2
    n += ws_done(WebSocket.close(socket, 1000, "bye", 5000)) % 2
    return n + await server
''', slow=True)
ws.add('ws_server_aborts', '''
    val server = spawn("server") {
        return ws_serve(6)
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += msg(WebSocket.receive(socket, 5000)) % 2
    n += msg(WebSocket.receive(socket, 5000)) % 2
    n += ws_done(WebSocket.send_text(socket, text(i), 1000)) % 2
    WebSocket.abort(socket)
    return n + await server
''', slow=True)
ws.add('ws_connect_not_a_websocket', '''
    val server = spawn("server") {
        return ws_serve(1)
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5000)
    val n = ws_opened(c)
    WebSocket.abort(ws_socket(c))
    return n + await server
''', slow=True)
ws.add('ws_message_over_client_limit', '''
    val server = spawn("server") {
        return ws_serve(5)
    }
    val c = WebSocket.connect(WS.url, "", 1024, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += msg(WebSocket.receive(socket, 5000))
    n += msg(WebSocket.receive(socket, 1000))
    WebSocket.abort(socket)
    return n + await server
''', slow=True)
ws.add('ws_message_over_server_limit', '''
    val server = spawn("server") {
        return ws_serve(0)
    }
    val c = WebSocket.connect(WS.url, "", 1048576, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += ws_done(WebSocket.send_text(socket, "y".repeat(100000), 5000))
    n += msg(WebSocket.receive(socket, 5000))
    WebSocket.abort(socket)
    return n + await server
''', slow=True)
ws.add('ws_invalid_utf8_text', '''
    val server = spawn("server") {
        return ws_serve(0)
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    -- (send_text refuses text that is not UTF-8; binary frames carry it)
    val refused = ws_done(WebSocket.send_text(socket, "bad " + String.from_byte(255) + text(i), 5000))
    if refused == 0 {
        n += msg(WebSocket.receive(socket, 5000)) % 2
    }
    n += refused % 2
    WebSocket.abort(socket)
    val served = await server
    return n + served
''', slow=True)
ws.add('ws_protocol_selected', '''
    val server = spawn("server") {
        return ws_serve(2)
    }
    val c = WebSocket.connect_with_protocols(WS.url, "", ["v1", "v2", "x{i}"], 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c) + WebSocket.protocol(socket).len()
    n += ws_done(WebSocket.send_text(socket, text(i), 5000))
    n += msg(WebSocket.receive(socket, 5000))
    n += ws_done(WebSocket.close(socket, 1000, "done", 5000))
    return n + await server
''', slow=True)
ws.add('ws_protocol_not_offered', '''
    val server = spawn("server") {
        return ws_serve(2)
    }
    val c = WebSocket.connect_with_protocols(WS.url, "", ["only-this-{i}"], 65536, 5000)
    val n = ws_opened(c)
    WebSocket.abort(ws_socket(c))
    val served = await server
    return n + served
''', slow=True)
# An ordinary GET where the server expects an upgrade request: the upgrade
# fails and the connection stays the server's to close.
ws.add('ws_upgrade_of_plain_request', '''
    val server = spawn("server") {
        return ws_serve(0)
    }
    val r = Http.get("http://127.0.0.1:{WS.port}/stream", 5000)
    val served = await server
    return resp(r) + served
''')
ws.add('ws_connect_refused', '''
    val c = WebSocket.connect("ws://127.0.0.1:1/x{i}", "", 65536, 2000)
    return ws_opened(c)
''')
# A host too long for a short string: the connect holds it on the heap
# (#1912). Nothing listens on port 1.
ws.add('ws_connect_refused_long_host', '''
    val c = WebSocket.connect("ws://[0000:0000:0000:0000:0000:0000:0000:0001]:1/x{i}", "", 65536, 2000)
    return ws_opened(c)
''')
ws.add('ws_connect_bad_arguments', r'''
    val a = WebSocket.connect("http://127.0.0.1:{WS.port}/", "", 65536, 500)
    val b = WebSocket.connect("not a url {i}", "", 65536, 500)
    val c = WebSocket.connect(WS.url, "Sec-WebSocket-Key: mine{i}", 65536, 500)
    val d = WebSocket.connect(WS.url, "Upgrade: other\r\nX-A: {i}", 65536, 500)
    val e = WebSocket.connect(WS.url, "", 0, 500)
    val f = WebSocket.connect_with_protocols(WS.url, "", ["bad protocol name {i}", ""], 65536, 500)
    val g = WebSocket.connect("", "", 65536, 500)
    return ws_opened(a) + ws_opened(b) + ws_opened(c) + ws_opened(d) + ws_opened(e) + ws_opened(f) + ws_opened(g)
''')
# On a handle that names no socket every operation fails as closed.
ws.add('ws_no_socket', '''
    val none = WebSocket(0)
    var n = ws_done(WebSocket.send_text(none, text(i), 100)) + ws_done(WebSocket.send_bytes(none, text(i), 100))
    n += ws_done(WebSocket.ping(none, "p", 100)) + msg(WebSocket.receive(none, 100))
    n += ws_done(WebSocket.close(none, 1000, text(i), 100)) + WebSocket.protocol(none).len()
    WebSocket.abort(none)
    return n
''')
ws.add('ws_receive_times_out', '''
    val server = spawn("server") {
        return ws_serve(0)
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += msg(WebSocket.receive(socket, 2))
    n += ws_done(WebSocket.send_text(socket, text(i), 5000))
    n += msg(WebSocket.receive(socket, 5000))
    n += ws_done(WebSocket.close(socket, 1000, "done", 5000))
    return n + await server
''', slow=True)
ws.add('ws_connect_times_out', '''
    val (raw, de) = tcp_of(Net.tcp_dial("127.0.0.1", WS.port, 5000))
    val (accepted, ae) = conn_of(HttpServer.accept(ws_server(), 5000))
    val server = spawn("silent") {
        val (late, le) = conn_of(HttpServer.accept(ws_server(), 5000))
        Time.sleep(20)
        HttpConnection.close(late)
        return le
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5)
    val n = ws_opened(c) + de + ae
    WebSocket.abort(ws_socket(c))
    HttpConnection.close(accepted)
    TcpSocket.close(raw)
    return n + await server
''', slow=True)
# The results of the receives, kept: each holds its message.
ws.add('ws_messages_in_list', '''
    val server = spawn("server") {
        return ws_serve(0)
    }
    val c = WebSocket.connect(WS.url, "", 65536, 5000)
    val socket = ws_socket(c)
    var got: [Result[WebSocketMessage, WebSocketError]] = []
    var n = ws_opened(c)
    for k in range(6) {
        n += ws_done(WebSocket.send_text(socket, text(i + k), 5000))
        got.push(WebSocket.receive(socket, 5000))
    }
    n += ws_done(WebSocket.close(socket, 1000, "done", 5000))
    -- and after the close: an error in the list
    got.push(WebSocket.receive(socket, 100))
    for m in got {
        n += msg(m)
    }
    return n + await server
''', slow=True)


# -------------------------------------------------------------------- tls

# HTTPS and secure WebSocket. The certificate is the one prepare() wrote
# into LEAK_TMP: it names localhost and 127.0.0.1 and is its own root, so
# it is also the CA file the clients are given.
TLS_DECLS = TMP_DECLS + NEVER_CAME + NET_DECLS + HTTP_ERR_DECLS + WS_RESULTS + r'''
val CERT = "{TMP}/leak_cert.pem"
val KEY = "{TMP}/leak_key.pem"

-- An HttpsServer has no stand-in, so the environment keeps what the listen
-- returned; `ok` says whether it is a listener.
object TlsEnv {
    val listening: Result[HttpsServer, HttpError]
    val port: Int
    val base: String
    val ok: Bool
}

-- Whether the listen failed for want of an address (every port of the
-- machine is in TIME_WAIT), which a later try may not.
func no_address(r: Result[HttpsServer, HttpError]) -> Bool {
    match r {
        Result.Ok(_) -> { return false }
        Result.Err(e) -> {
            match e {
                HttpError.Connect(_, _, _, _) -> { return true }
                else -> { return false }
            }
        }
    }
    return false
}

-- The listener of every scenario: opened once, here.
func tls_open() -> TlsEnv {
    var listening = Http.listen_tls("127.0.0.1", 0, CERT, KEY)
    var tries = 0
    while no_address(listening) and tries < 90 {
        Time.sleep(1000)
        listening = Http.listen_tls("127.0.0.1", 0, CERT, KEY)
        tries += 1
    }
    match listening {
        Result.Ok(server) -> {
            val port = port_of(HttpsServer.port(server))
            return TlsEnv(listening, port, "https://127.0.0.1:{port}", true)
        }
        Result.Err(e) -> {
            if IO.file_exists(CERT) and IO.file_exists(KEY) {
                println("LEAKSKIP no TLS listener: {why(e)}")
            } else {
                println("LEAKSKIP no certificate")
            }
        }
    }
    return TlsEnv(listening, 0, "", false)
}

val TLS = tls_open()

-- The listener; the scenarios ask for it only when TLS.ok.
func tls_server() -> HttpsServer {
    return TLS.listening.expect("the TLS listener")
}

func tls_answer(connection: HttpsConnection, limit: Int) -> Int {
    var served = 0
    var running = true
    while running {
        val (request, re) = request_of(HttpsConnection.read_request(connection, 16384, 1048576, 5000))
        if re != 0 {
            running = false
        } else {
            served += 1
            val keep = request.keep_alive and served < limit
            var body = "\{\"path\": \"{request.path}\", \"length\": {request.body.byte_len()}}"
            if request.path == "/big" {
                body = "0123456789abcdef".repeat(8192)
            }
            val se = sent(HttpsConnection.send_response_keep_alive(connection, Http.json_response(200, body), keep, 5000))
            running = se == 0 and keep
        }
    }
    HttpsConnection.close(connection)
    return served
}

-- One connection, accepted and shaken hands with in one step.
func tls_serve(limit: Int) -> Int {
    match HttpsServer.accept(tls_server(), 5000) {
        Result.Ok(connection) -> { return tls_answer(connection, limit) }
        Result.Err(e) -> {
            if timed_out(e) {
                -- (a handshake that failed is what some scenarios are for)
                never_came("accept")
            }
            return 0 - http_err(e)
        }
    }
    return 0
}

-- The same in two steps: the TCP accept, then the handshake.
func tls_serve_two_step(limit: Int) -> Int {
    match HttpsServer.accept_tcp(tls_server(), 5000) {
        Result.Ok(pending) -> {
            match HttpsPendingConnection.handshake(pending, 5000) {
                Result.Ok(secure) -> { return tls_answer(secure, limit) }
                Result.Err(e) -> { return 0 - http_err(e) }
            }
        }
        Result.Err(e) -> {
            never_came("accept_tcp")
            return 0 - http_err(e)
        }
    }
    return 0
}

-- Closes a connection that was accepted; 0, or why none was.
func drop_pending(r: Result[HttpsPendingConnection, HttpError]) -> Int {
    match r {
        Result.Ok(pending) -> { HttpsPendingConnection.close(pending) }
        Result.Err(e) -> { return http_err(e) }
    }
    return 0
}

func drop_secure(r: Result[HttpsConnection, HttpError]) -> Int {
    match r {
        Result.Ok(secure) -> { HttpsConnection.close(secure) }
        Result.Err(e) -> { return http_err(e) }
    }
    return 0
}

func drop_listener(r: Result[HttpsServer, HttpError]) -> Int {
    match r {
        Result.Ok(server) -> { HttpsServer.close(server) }
        Result.Err(e) -> { return http_err(e) }
    }
    return 0
}

-- The handshake of a connection that was accepted, or why none was.
func handshake_of(r: Result[HttpsPendingConnection, HttpError], timeout: Int) -> Result[HttpsConnection, HttpError] {
    match r {
        Result.Ok(pending) -> { return HttpsPendingConnection.handshake(pending, timeout) }
        Result.Err(e) -> { return Result.Err(e) }
    }
    return Result.Err(HttpError.Closed)
}

-- Closes the connections waiting at the listener (a client that got as
-- far as connecting leaves one behind); how many there were.
func drain_pending() -> Int {
    var n = 0
    var more = true
    while more {
        match HttpsServer.accept_tcp(tls_server(), 1) {
            Result.Ok(pending) -> {
                HttpsPendingConnection.close(pending)
                n += 1
            }
            Result.Err(_) -> { more = false }
        }
    }
    return n
}

-- A secure WebSocket echo of one connection.
func wss_serve() -> Int {
    match HttpsServer.accept(tls_server(), 5000) {
        Result.Ok(connection) -> { return wss_echo(connection) }
        Result.Err(e) -> {
            if timed_out(e) {
                -- (a handshake that failed is what some scenarios are for)
                never_came("accept")
            }
            return 0 - http_err(e)
        }
    }
    return 0
}

func wss_echo(connection: HttpsConnection) -> Int {
    val (request, re) = request_of(HttpsConnection.read_request(connection, 16384, 1024, 5000))
    if re != 0 {
        HttpsConnection.close(connection)
        return 0 - re
    }
    val upgraded = HttpsConnection.upgrade_websocket(connection, request, 65536, 5000)
    if upgraded.is_err() {
        HttpsConnection.close(connection)
        return 0 - ws_opened(upgraded)
    }
    val socket = ws_socket(upgraded)
    var n = 0
    var running = true
    while running {
        match WebSocket.receive(socket, 5000) {
            Result.Ok(m) -> {
                match m {
                    WebSocketMessage.Text(data) -> { n += 1 + ws_done(WebSocket.send_text(socket, data, 5000)) }
                    WebSocketMessage.Binary(data) -> { n += 1 + ws_done(WebSocket.send_bytes(socket, data, 5000)) }
                    WebSocketMessage.Close(code, reason) -> { running = false }
                    else -> {}
                }
            }
            Result.Err(e) -> { running = false }
        }
    }
    WebSocket.abort(socket)
    return n
}

'''

# A handshake costs about a millisecond: 8 iterations of the others for one
# of the slow ones keeps a long run within minutes.
tls = module('tls', ['http', 'websocket', 'net', 'os'], TLS_DECLS, needs=['net', 'tmpdir', 'tls'],
             fast_per_slow=16)
TLS_GUARD = '''    if not TLS.ok or not STAND_INS.ok {
        return 0
    }
'''


def tls_add(name, body, slow=False):
    tls.add(name, TLS_GUARD + body.strip('\n'), slow)


tls_add('https_get_with_ca', '''
    val server = spawn("server") {
        return tls_serve(1)
    }
    val r = Http.get_with_ca("{TLS.base}/item/{i}", CERT, 5000)
    return resp(r) + await server
''')
tls_add('https_get_with_ca_by_name', '''
    val server = spawn("server") {
        return tls_serve(1)
    }
    val r = Http.get_with_ca("https://localhost:{TLS.port}/item/{i}", CERT, 5000)
    val served = await server
    return resp(r) % 2 + served % 2
''', slow=True)
tls_add('https_get_insecure', '''
    val server = spawn("server") {
        return tls_serve(1)
    }
    val r = Http.get_insecure("{TLS.base}/item/{i}", 5000)
    return resp(r) + await server
''', slow=True)
tls_add('https_post_with_ca', r'''
    val server = spawn("server") {
        return tls_serve(1)
    }
    val r = Http.request_with_ca("POST", "{TLS.base}/items", "Content-Type: application/json\r\nX-Token: {text(i)}", "\{\"name\": \"{text(i)}\"}", 1048576, CERT, 5000)
    return resp(r) + await server
''')
tls_add('https_request_insecure_big_body', '''
    val server = spawn("server") {
        return tls_serve(1)
    }
    val r = Http.request_insecure("GET", "{TLS.base}/big", "", "", 1048576, 5000)
    return resp(r) + await server
''', slow=True)
tls_add('https_get_untrusted_certificate', '''
    val server = spawn("server") {
        return tls_serve(1)
    }
    val r = Http.get("{TLS.base}/item/{i}", 5000)
    val served = await server
    return resp(r) + served % 2
''', slow=True)
tls_add('https_get_bad_ca_file', '''
    val a = Http.get_with_ca("{TLS.base}/item/{i}", "{TMP}/no_such_ca_{i % 3}.pem", 1000)
    val b = Http.get_with_ca("{TLS.base}/item/{i}", KEY, 1000)
    return resp(a) + resp(b) + drain_pending()
''', slow=True)
tls_add('https_response_over_limit', '''
    val server = spawn("server") {
        return tls_serve(1)
    }
    val r = Http.request_with_ca("GET", "{TLS.base}/big", "", "", 100, CERT, 5000)
    val served = await server
    return resp(r) + served
''', slow=True)
tls_add('https_two_step_accept', '''
    val server = spawn("server") {
        return tls_serve_two_step(1)
    }
    val r = Http.get_with_ca("{TLS.base}/two-step/{i}", CERT, 5000)
    return resp(r) + await server
''')
tls_add('https_pending_connection_closed', '''
    val server = spawn("server") {
        return drop_pending(HttpsServer.accept_tcp(tls_server(), 5000))
    }
    val r = Http.get_with_ca("{TLS.base}/never", CERT, 5000)
    val served = await server
    return resp(r) + served
''')
tls_add('https_plain_client_fails_handshake', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TLS.port, 5000))
    val we = done(TcpSocket.write(c, "GET / HTTP/1.1\\r\\nHost: plain{i}\\r\\n\\r\\n", 1000))
    val n = de + we + drop_secure(HttpsServer.accept(tls_server(), 2000))
    TcpSocket.close(c)
    return n
''')
tls_add('https_client_closes_before_handshake', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TLS.port, 5000))
    val pending = HttpsServer.accept_tcp(tls_server(), 2000)
    TcpSocket.close(c)
    return de + err_of(pending) + drop_secure(handshake_of(pending, 2000))
''')
tls_add('https_handshake_times_out', '''
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", TLS.port, 5000))
    val pending = HttpsServer.accept_tcp(tls_server(), 2000)
    val n = de + err_of(pending) + drop_secure(handshake_of(pending, 2))
    TcpSocket.close(c)
    return n
''', slow=True)
tls_add('https_accept_times_out', '''
    return drop_secure(HttpsServer.accept(tls_server(), 1)) + drop_pending(HttpsServer.accept_tcp(tls_server(), 1))
''', slow=True)
tls_add('https_client_keep_alive', r'''
    val server = spawn("server") {
        return tls_serve(100)
    }
    val opened = HttpClient.open(TLS.base, CERT, false, 1, 30000)
    var n = err_of(opened)
    for k in range(4) {
        n += client_request(opened, "POST", "/order/{k}", "Content-Type: application/json", "\{\"i\": {i}}", 1048576, 5000)
    }
    client_close(opened)
    return n + await server
''', slow=True)
tls_add('https_client_keep_alive_insecure', '''
    val server = spawn("server") {
        return tls_serve(100)
    }
    val opened = HttpClient.open(TLS.base, "", true, 2, 30000)
    var n = err_of(opened)
    n += client_request(opened, "GET", "/a/{i}", "", "", 1048576, 5000)
    n += client_request(opened, "GET", "/big", "", "", 1048576, 5000)
    client_close(opened)
    return n + await server
''', slow=True)
tls_add('https_client_untrusted', '''
    val server = spawn("server") {
        return tls_serve(100)
    }
    val opened = HttpClient.open(TLS.base, "", false, 1, 30000)
    var n = err_of(opened)
    n += client_request(opened, "GET", "/a/{i}", "", "", 1048576, 5000)
    client_close(opened)
    val served = await server
    return n + served % 2
''', slow=True)
tls_add('https_client_open_bad_ca', '''
    val opened = HttpClient.open(TLS.base, "{TMP}/no_such_ca_{i % 3}.pem", false, 1, 1000)
    val n = err_of(opened)
    if opened.is_ok() {
        val r = client_request(opened, "GET", "/a", "", "", 1000, 1000)
        client_close(opened)
        return n + r + drain_pending() % 1
    }
    return n
''', slow=True)
tls_add('https_to_plain_http_port', '''
    val (plain, pe) = server_of(Http.listen("127.0.0.1", 0))
    val port = port_of(HttpServer.port(plain))
    val server = spawn("plain") {
        val (connection, ae) = conn_of(HttpServer.accept(plain, 5000))
        val (request, re) = request_of(HttpConnection.read_request(connection, 16384, 1024, 100))
        HttpConnection.close(connection)
        return ae + re
    }
    val r = Http.get_insecure("https://127.0.0.1:{port}/x{i}", 3000)
    val served = await server
    HttpServer.close(plain)
    return pe + resp(r) + served
''', slow=True)
tls_add('listen_tls_close', '''
    match Http.listen_tls("127.0.0.1", 0, CERT, KEY) {
        Result.Ok(own) -> {
            val port = port_of(HttpsServer.port(own))
            HttpsServer.close(own)
            return port % 2
        }
        Result.Err(e) -> { return http_err(e) }
    }
    return 0
''', slow=True)
tls_add('listen_tls_served_once_then_closed', '''
    val listening = Http.listen_tls("127.0.0.1", 0, CERT, KEY)
    if listening.is_err() {
        return 0 - err_of(listening)
    }
    val own = listening.expect("listener")
    val server = spawn("server") {
        match HttpsServer.accept(own, 5000) {
            Result.Ok(connection) -> { return tls_answer(connection, 1) }
            Result.Err(e) -> { return 0 - http_err(e) }
        }
        return 0
    }
    val r = Http.get_with_ca("https://127.0.0.1:{port_of(HttpsServer.port(own))}/x{i}", CERT, 5000)
    val served = await server
    HttpsServer.close(own)
    return resp(r) + served
''', slow=True)
tls_add('listen_tls_error', '''
    val a = Http.listen_tls("127.0.0.1", 0, "{TMP}/no_cert_{i % 3}.pem", KEY)
    val b = Http.listen_tls("127.0.0.1", 0, CERT, "{TMP}/no_key_{i % 3}.pem")
    val c = Http.listen_tls("127.0.0.1", 0, KEY, CERT)
    val d = Http.listen_tls("127.0.0.1", TLS.port, CERT, KEY)
    val e = Http.listen_tls("127.0.0.1", 70000, CERT, KEY)
    return drop_listener(a) + drop_listener(b) + drop_listener(c) + drop_listener(d) + drop_listener(e)
''')
tls_add('wss_echo_with_ca', '''
    val server = spawn("server") {
        return wss_serve()
    }
    val c = WebSocket.connect_with_ca("wss://127.0.0.1:{TLS.port}/stream", "", CERT, 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += ws_done(WebSocket.send_text(socket, "tick {text(i)}", 5000))
    n += msg(WebSocket.receive(socket, 5000))
    n += ws_done(WebSocket.send_bytes(socket, String.from_byte(0) + text(i), 5000))
    n += msg(WebSocket.receive(socket, 5000))
    n += ws_done(WebSocket.close(socket, 1000, "done", 5000))
    return n + await server
''', slow=True)
tls_add('wss_echo_insecure', '''
    val server = spawn("server") {
        return wss_serve()
    }
    val c = WebSocket.connect_insecure("wss://127.0.0.1:{TLS.port}/stream", "X-I: {i}", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += ws_done(WebSocket.send_text(socket, text(i), 5000))
    n += msg(WebSocket.receive(socket, 5000))
    n += ws_done(WebSocket.close(socket, 1000, "done", 5000))
    return n + await server
''', slow=True)
tls_add('wss_with_ca_and_protocols', '''
    val server = spawn("server") {
        return wss_serve()
    }
    val c = WebSocket.connect_with_ca_and_protocols("wss://127.0.0.1:{TLS.port}/stream", "", CERT, ["v1", "w{i}"], 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c) + WebSocket.protocol(socket).len()
    n += ws_done(WebSocket.send_text(socket, text(i), 5000))
    n += msg(WebSocket.receive(socket, 5000))
    n += ws_done(WebSocket.close(socket, 1000, "done", 5000))
    return n + await server
''', slow=True)
tls_add('wss_client_aborts', '''
    val server = spawn("server") {
        return wss_serve()
    }
    val c = WebSocket.connect_insecure_with_protocols("wss://127.0.0.1:{TLS.port}/stream", "", ["v1"], 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c)
    n += ws_done(WebSocket.send_text(socket, text(i), 5000))
    WebSocket.abort(socket)
    return n + await server
''', slow=True)
tls_add('wss_untrusted_certificate', '''
    val server = spawn("server") {
        return wss_serve()
    }
    val c = WebSocket.connect("wss://127.0.0.1:{TLS.port}/stream", "", 65536, 5000)
    val n = ws_opened(c)
    WebSocket.abort(ws_socket(c))
    val served = await server
    return n + served % 2
''', slow=True)
tls_add('wss_upgrade_of_plain_request', '''
    val server = spawn("server") {
        return wss_serve()
    }
    val r = Http.get_with_ca("{TLS.base}/stream", CERT, 5000)
    val served = await server
    return resp(r) + served

''', slow=True)


# ----------------------------------------------------------------- ml_cpu

# Tensors on the CPU. A failed step ends a scenario with a negative
# number, so a wrong program shows in `acc`, not as a leak. After every
# scenario the count of live native tensors, which must be zero, is added
# to `made`: a handle that outlives its last Tensor shows as made != dropped.
ML_DECLS = TMP_DECLS + r'''
func must[T](r: MlResult[T]) -> T? {
    match r {
        MlResult.Ok(x) -> return x
        MlResult.Err(e) -> return null
    }
    return null
}

-- The value of a one-element tensor, as an Int.
func num(r: MlResult[Tensor]) -> Int {
    match r {
        MlResult.Ok(x) -> {
            match x.item() {
                MlResult.Ok(s) -> return Int(s.to_float())
                MlResult.Err(e) -> return -1000 - e.message.len()
            }
        }
        MlResult.Err(e) -> return -2000 - e.message.len()
    }
    return 0
}

-- 0 for success, the size of the message for an error.
func fail(e: MlError?) -> Int {
    if e != null {
        return e.to_string().len()
    }
    return 0
}

-- An n by n Float64 tensor that differs with i.
func square(i: Int, n: Int) -> MlResult[Tensor] {
    var values: [Float] = []
    for k in range(n * n) {
        values.push(Float((i + k) % 17) * 0.25 + 0.5)
    }
    return Ml.from_floats(values, [n, n], MlDevice.cpu())
}

-- The same in Float32, the element type of the layers.
func batch(i: Int, n: Int) -> MlResult[Tensor] {
    var values: [Float32] = []
    for k in range(n * n) {
        values.push(Float32(Float((i + k) % 17) * 0.25 + 0.5))
    }
    return Ml.from_float32s(values, [n, n], MlDevice.cpu())
}

-- A model written in Iron: two linear layers and a ReLU between them.
object Net impl MlLayer {
    val core: MlModule
    val fc1: MlLinear
    val fc2: MlLinear

    readonly func module() -> MlModule {
        return self.core
    }

    readonly func forward(x: Tensor) -> MlResult[Tensor] {
        match self.fc1.forward(x) {
            MlResult.Ok(h) -> {
                match h.relu() {
                    MlResult.Ok(a) -> return self.fc2.forward(a)
                    MlResult.Err(e) -> {
                        val err: MlResult[Tensor] = MlResult.Err(e)
                        return err
                    }
                }
            }
            MlResult.Err(e) -> {
                val err: MlResult[Tensor] = MlResult.Err(e)
                return err
            }
        }
    }
}

func net(inputs: Int, hidden: Int) -> Net? {
    val fc1 = must(MlLinear.new(inputs, hidden))
    val fc2 = must(MlLinear.new(hidden, 1))
    if fc1 == null or fc2 == null {
        return null
    }
    val core = MlModule.new("net")
    if fail(core.register_module("fc1", fc1.module())) + fail(core.register_module("fc2", fc2.module())) != 0 {
        return null
    }
    return Net(core, fc1, fc2)
}
'''

ml = module('ml_cpu', ['ml', 'os'], ML_DECLS, needs=['ml', 'tmpdir'])
ml.after = '    made.add(Ml.live_tensors())'

for label, n in (('4x4', 4), ('64x64', 64)):
    for op in ('relu', 'sigmoid', 'tanh', 'exp', 'neg', 'abs', 'sqrt', 'log', 'clone', 'detach',
               'contiguous', 'squeeze'):
        ml.add('unary_%s_%s' % (op, label), '''
    val x = must(square(i, %(n)d))
    if x == null {
        return -1
    }
    val y = must(x.%(op)s())
    if y == null {
        return -2
    }
    return num(y.sum()) %% 1000 + y.numel()
''' % dict(op=op, n=n))
    for op in ('add_tensor', 'sub_tensor', 'mul_tensor', 'div_tensor', 'matmul'):
        ml.add('binary_%s_%s' % (op, label), '''
    val x = must(square(i, %(n)d))
    val w = must(square(i + 3, %(n)d))
    if x == null or w == null {
        return -1
    }
    val y = must(x.%(op)s(w))
    if y == null {
        return -2
    }
    return num(y.mean()) %% 1000 + y.dim()
''' % dict(op=op, n=n))
    for op in ('sum', 'mean', 'max', 'min', 'argmax'):
        ml.add('reduce_%s_%s' % (op, label), '''
    val x = must(square(i, %(n)d))
    if x == null {
        return -1
    }
    return num(x.%(op)s()) %% 1000
''' % dict(op=op, n=n))
    ml.add('shape_ops_%s' % label, '''
    val x = must(square(i, %(n)d))
    if x == null {
        return -1
    }
    val a = must(x.reshape([%(n)d * %(n)d]))
    val b = must(x.transpose_int(0, 1))
    val c = must(x.view([1, %(n)d, %(n)d]))
    val d = must(x.unsqueeze(0))
    val e = must(x.narrow(0, 1, 2))
    val f = must(x.permute([1, 0]))
    if a == null or b == null or c == null or d == null or e == null or f == null {
        return -2
    }
    var n = a.numel() + b.sizes().len() + c.dim() + d.strides().len() + e.numel() + f.storage_offset()
    if b.is_alias_of(x) and not b.is_contiguous() {
        n += 1
    }
    return n
''' % dict(n=n))
    ml.add('cat_stack_%s' % label, '''
    val x = must(square(i, %(n)d))
    val w = must(square(i + 1, %(n)d))
    if x == null or w == null {
        return -1
    }
    val joined = must(Ml.cat([x, w, x]))
    val piled = must(Ml.stack([x, w]))
    if joined == null or piled == null {
        return -2
    }
    return joined.numel() + piled.dim()
''' % dict(n=n))
    ml.add('scalar_ops_%s' % label, '''
    val x = must(square(i, %(n)d))
    if x == null {
        return -1
    }
    val a = must(x.add_scalar(MlScalar.float(1.5)))
    val b = must(x.mul_scalar(MlScalar.int(i %% 5)))
    val c = must(x.pow_tensor_scalar(MlScalar.float(2.0)))
    if a == null or b == null or c == null {
        return -2
    }
    return num(a.sum()) %% 100 + num(b.sum()) %% 100 + num(c.sum()) %% 100
''' % dict(n=n))
    ml.add('read_back_%s' % label, '''
    val x = must(square(i, %(n)d))
    if x == null {
        return -1
    }
    var n = 0
    match x.to_floats() {
        MlResult.Ok(values) -> n += values.len()
        MlResult.Err(e) -> n -= 1000
    }
    match x.to_ints() {
        MlResult.Ok(values) -> n += values.len()
        MlResult.Err(e) -> n -= 1000
    }
    match x.host_floats() {
        MlResult.Ok(view) -> n += view.len() + Int(view.get(1))
        MlResult.Err(e) -> n -= 1000
    }
    match x.host_ints() {
        MlResult.Ok(view) -> n += 100000
        MlResult.Err(e) -> n += e.message.len() %% 2
    }
    return n + x.dtype_name().len() + x.device().to_string().len()
''' % dict(n=n))
    ml.add('factories_%s' % label, '''
    val a = must(Ml.zeros([%(n)d, %(n)d]))
    val b = must(Ml.ones([%(n)d, %(n)d]))
    val c = must(Ml.full([%(n)d], MlScalar.float(2.5)))
    val d = must(Ml.rand([%(n)d, %(n)d]))
    val e = must(Ml.randn([%(n)d]))
    val f = must(Ml.arange(MlScalar.int(%(n)d)))
    val g = must(Ml.eye(%(n)d))
    val h = must(Ml.linspace(MlScalar.float(0.0), MlScalar.float(1.0), %(n)d))
    if a == null or b == null or c == null or d == null or e == null or f == null or g == null or h == null {
        return -1
    }
    val like = must(Ml.zeros_like(d))
    val noise = must(Ml.randn_like(d))
    if like == null or noise == null {
        return -2
    }
    return a.numel() + b.numel() + c.numel() + d.numel() + e.numel() + f.numel() + g.numel() + h.numel() + like.numel() + noise.numel()
''' % dict(n=n))
    ml.add('host_view_outlives_tensor_%s' % label, '''
    var views: [MlFloatView] = []
    for k in range(3) {
        val x = must(square(i + k, %(n)d))
        if x != null {
            match x.host_floats() {
                MlResult.Ok(view) -> views.push(view)
                MlResult.Err(e) -> return -1
            }
        }
    }
    var n = 0
    for v in views {
        n += v.len() + Int(v.get(0))
    }
    return n
''' % dict(n=n))

ml.add('from_ints_bools_float32s', '''
    val a = must(Ml.from_ints([i, 2, 3, 4, 5, 6], [2, 3], MlDevice.cpu()))
    val b = must(Ml.from_bools([true, false, i % 2 == 0], [3], MlDevice.cpu()))
    val c = must(Ml.from_float32s([Float32(1.5), Float32(2.5)], [2], MlDevice.cpu()))
    if a == null or b == null or c == null {
        return -1
    }
    var n = a.dtype_name().len() + b.dtype_name().len() + c.dtype_name().len()
    match b.to_bools() {
        MlResult.Ok(values) -> n += values.len()
        MlResult.Err(e) -> n -= 1000
    }
    match c.to_float32s() {
        MlResult.Ok(values) -> n += values.len()
        MlResult.Err(e) -> n -= 1000
    }
    match a.host_ints() {
        MlResult.Ok(view) -> n += view.get(1)
        MlResult.Err(e) -> n -= 1000
    }
    return n
''')
ml.add('dtype_conversion', '''
    val x = must(square(i, 8))
    if x == null {
        return -1
    }
    val f32 = must(x.to_dtype(MlDtype.Float32))
    val i64 = must(x.to_dtype(MlDtype.Int64))
    val same = must(x.to(MlDevice.cpu()))
    if f32 == null or i64 == null or same == null {
        return -2
    }
    return f32.dtype_name().len() + i64.dtype_name().len() + same.numel()
''')
ml.add('scalars_and_item', '''
    val x = must(Ml.from_floats([Float(i) + 0.5], [1], MlDevice.cpu()))
    if x == null {
        return -1
    }
    var n = 0
    match x.item() {
        MlResult.Ok(s) -> n += s.to_int() % 7 + s.to_string().len()
        MlResult.Err(e) -> n -= 1000
    }
    return n + MlScalar.bool(true).to_string().len() + MlScalar.int(i).to_string().len()
''')
ml.add('error_shape_mismatch', '''
    val x = must(square(i, 4))
    val w = must(Ml.from_floats([1.0, 2.0, 3.0], [3], MlDevice.cpu()))
    if x == null or w == null {
        return -1
    }
    var n = 0
    match x.matmul(w) {
        MlResult.Ok(bad) -> n += 100000
        MlResult.Err(e) -> n += e.to_string().len() % 2 + e.op.len()
    }
    match x.add_tensor(w) {
        MlResult.Ok(bad) -> n += 100000
        MlResult.Err(e) -> n += e.message.len() % 2
    }
    match x.reshape([5, 5]) {
        MlResult.Ok(bad) -> n += 100000
        MlResult.Err(e) -> n += e.message.len() % 2
    }
    match Ml.cat([x, w]) {
        MlResult.Ok(bad) -> n += 100000
        MlResult.Err(e) -> n += e.message.len() % 2
    }
    return n
''')
ml.add('error_bad_sizes', '''
    var n = 0
    match Ml.from_floats([1.0, 2.0, Float(i)], [2, 2], MlDevice.cpu()) {
        MlResult.Ok(bad) -> n += 100000
        MlResult.Err(e) -> n += e.to_string().len() % 2 + 1
    }
    match Ml.from_ints([1, 2, 3], [-1], MlDevice.cpu()) {
        MlResult.Ok(bad) -> n += 100000
        MlResult.Err(e) -> n += e.message.len() % 2 + 1
    }
    match Ml.zeros([-3, i]) {
        MlResult.Ok(bad) -> n += 100000
        MlResult.Err(e) -> n += e.message.len() % 2 + 1
    }
    return n
''')
ml.add('error_item_of_many', '''
    val x = must(square(i, 4))
    if x == null {
        return -1
    }
    match x.item() {
        MlResult.Ok(s) -> return 100000
        MlResult.Err(e) -> return e.message.len() % 2 + 1
    }
    return 0
''')
ml.add('error_no_cuda_device', '''
    var n = 0
    match Ml.from_floats([1.0, Float(i)], [2], MlDevice.cuda(7)) {
        MlResult.Ok(t) -> n += 1
        MlResult.Err(e) -> n += e.to_string().len() % 2 + 2
    }
    val x = must(square(i, 4))
    if x != null {
        match x.to(MlDevice.cuda(7)) {
            MlResult.Ok(t) -> n += 1
            MlResult.Err(e) -> n += e.message.len() % 2 + 2
        }
    }
    return n + Ml.backend_kind().len()
''')
ml.add('tensors_in_list_and_map', '''
    var held: [Tensor] = []
    var by_name: Map[String, Tensor] = Map()
    for k in range(6) {
        val x = must(square(i + k, 4))
        if x != null {
            held.push(x)
            by_name.put("t{k % 3}", x)
        }
    }
    var n = by_name.len()
    for t in held {
        n += t.numel()
    }
    val first = held[0]
    held.clear()
    return n + first.numel()
''')
ml.add('tensor_shared_with_task', '''
    val x = must(square(i, 16))
    if x == null {
        return -1
    }
    val worker = spawn("sum") {
        return num(x.sum())
    }
    val here = num(x.mean())
    return here % 100 + await worker % 100
''')
ml.add('in_place_ops', '''
    val x = must(square(i, 8))
    val w = must(square(i + 1, 8))
    if x == null or w == null {
        return -1
    }
    val a = must(x.copy_(w))
    val b = must(x.zero_())
    if a == null or b == null {
        return -2
    }
    return num(x.sum())
''')
ml.add('generator_and_seed', '''
    Ml.manual_seed(i)
    val g = must(MlGenerator.new(MlDevice.cpu(), i))
    val r = must(Ml.rand([4]))
    if g == null or r == null {
        return -1
    }
    return r.numel()
''')
ml.add('autograd_backward', '''
    val x = must(square(i, 4))
    if x == null {
        return -1
    }
    val leaf = must(x.requires_grad_())
    val sq = must(x.mul_tensor(x))
    if leaf == null or sq == null {
        return -2
    }
    val total = must(sq.sum())
    if total == null {
        return -3
    }
    var n = fail(total.backward())
    val g = x.grad()
    if g != null {
        n += num(g.sum()) % 100
    }
    val name = total.grad_fn_name()
    if name != null {
        n += name.len()
    }
    if x.requires_grad() {
        n += 1
    }
    return n
''')
ml.add('autograd_backward_twice_error', '''
    val x = must(square(i, 4))
    if x == null {
        return -1
    }
    val leaf = must(x.requires_grad_())
    val y = must(x.exp())
    if leaf == null or y == null {
        return -2
    }
    val total = must(y.sum())
    if total == null {
        return -3
    }
    return fail(total.backward()) + fail(total.backward()) % 2
''')
ml.add('autograd_retain_graph', '''
    val x = must(square(i, 4))
    if x == null {
        return -1
    }
    val leaf = must(x.requires_grad_())
    val y = must(x.tanh())
    if leaf == null or y == null {
        return -2
    }
    val total = must(y.sum())
    if total == null {
        return -3
    }
    var o = MlBackwardOptions.defaults()
    o.retain_graph = true
    return fail(total.backward_with(o)) + fail(total.backward_with(o)) + fail(x.set_grad(null))
''')
ml.add('autograd_grad_function', '''
    val x = must(square(i, 4))
    if x == null {
        return -1
    }
    val leaf = must(x.requires_grad_())
    val y = must(x.mul_tensor(x))
    if leaf == null or y == null {
        return -2
    }
    val total = must(y.sum())
    if total == null {
        return -3
    }
    match Ml.grad([total], [x]) {
        MlResult.Ok(gs) -> {
            val g = gs[0]
            if g != null {
                return gs.len() + num(g.sum()) % 100
            }
            return gs.len()
        }
        MlResult.Err(e) -> return -4
    }
    return 0
''')
ml.add('autograd_second_order', '''
    val x = must(square(i, 4))
    if x == null {
        return -1
    }
    val leaf = must(x.requires_grad_())
    val y = must(x.pow_tensor_scalar(MlScalar.float(3.0)))
    if leaf == null or y == null {
        return -2
    }
    val total = must(y.sum())
    if total == null {
        return -3
    }
    var o = MlGradOptions.defaults()
    o.create_graph = true
    match Ml.grad_with([total], [x], o) {
        MlResult.Ok(gs) -> {
            val g = gs[0]
            if g != null {
                val again = must(g.sum())
                if again != null {
                    return fail(again.backward()) + 1
                }
            }
            return -5
        }
        MlResult.Err(e) -> return -4
    }
    return 0
''')
ml.add('autograd_no_grad_guard', '''
    val x = must(square(i, 4))
    if x == null {
        return -1
    }
    val leaf = must(x.requires_grad_())
    var n = 0
    if true {
        val guard = MlNoGradGuard.new()
        val y = must(x.exp())
        if y != null and not y.requires_grad() and not Ml.is_grad_enabled() {
            n += 1
        }
    }
    if Ml.is_grad_enabled() {
        n += 1
    }
    return n
''')
ml.add('autograd_graph_dropped_unused', '''
    val x = must(square(i, 16))
    if x == null {
        return -1
    }
    val leaf = must(x.requires_grad_())
    var y = must(x.matmul(x))
    for k in range(5) {
        if y != null {
            y = must(y.tanh())
        }
    }
    if y == null {
        return -2
    }
    return y.numel()
''')
ml.add('linear_forward', '''
    val layer = must(MlLinear.new(4, 3))
    val x = must(batch(i, 4))
    if layer == null or x == null {
        return -1
    }
    val y = must(layer.forward(x))
    if y == null {
        return -2
    }
    return y.numel() + layer.parameters().len()
''')
ml.add('sequential_forward', '''
    val l1 = must(MlLinear.new(8, 16))
    val act = must(MlReLU.new())
    val l2 = must(MlLinear.new(16, 2))
    val x = must(batch(i, 8))
    if l1 == null or act == null or l2 == null or x == null {
        return -1
    }
    var model = MlSequential.new()
    val n = fail(model.push(l1)) + fail(model.push(act)) + fail(model.push(l2))
    val y = must(model.forward(x))
    if y == null {
        return -2
    }
    return n + y.numel() + model.len() + model.parameters().len()
''')
ml.add('module_inspection', '''
    val model = net(4, 8)
    if model == null {
        return -1
    }
    var n = model.parameters().len()
    for p in model.named_parameters() {
        n += p.name.len() + p.tensor.numel()
    }
    val m = model.module()
    n += m.to_string().len() % 2 + m.name().len() + m.buffers().len()
    val w = m.parameter("fc1.weight")
    if w != null {
        n += w.numel()
    }
    if m.parameter("no.such") == null {
        n += 1
    }
    n += fail(model.eval()) + fail(model.train()) + fail(model.zero_grad())
    if model.is_training() {
        n += 1
    }
    return n
''')
ml.add('module_built_and_dropped', '''
    val model = net(16, 32)
    if model == null {
        return -1
    }
    return 1
''')
ml.add('custom_layer_forward_backward', '''
    val model = net(4, 8)
    val x = must(batch(i, 4))
    if model == null or x == null {
        return -1
    }
    val y = must(model.forward(x))
    if y == null {
        return -2
    }
    val total = must(y.sum())
    if total == null {
        return -3
    }
    var n = fail(total.backward())
    for p in model.parameters() {
        val g = p.grad()
        if g != null {
            n += g.numel()
        }
    }
    return n + fail(model.zero_grad())
''')
ml.add('loss_modules', '''
    val x = must(square(i, 4))
    val target = must(square(i + 5, 4))
    val mse = must(MlMSELoss.new())
    val l1 = must(MlL1Loss.new())
    if x == null or target == null or mse == null or l1 == null {
        return -1
    }
    return num(mse.forward(x, target)) % 100 + num(l1.forward(x, target)) % 100 + num(Ml.mse_loss(x, target)) % 100 + num(Ml.l1_loss(x, target)) % 100
''')
for opt, make in (('sgd', 'MlOptimizer.sgd(model.parameters(), MlSGDOptions.of(0.01))'),
                  ('adam', 'MlOptimizer.adam(model.parameters(), MlAdamOptions.defaults())')):
    ml.add('train_three_steps_%s' % opt, '''
    val model = net(4, 8)
    val x = must(batch(i, 4))
    val target = must(Ml.ones([4, 1]))
    if model == null or x == null or target == null {
        return -1
    }
    val opt = must(%s)
    if opt == null {
        return -2
    }
    var n = 0
    for k in range(3) {
        n += fail(opt.zero_grad())
        val y = must(model.forward(x))
        if y == null {
            return -3
        }
        val loss = must(Ml.mse_loss(y, target))
        if loss == null {
            return -4
        }
        n += fail(loss.backward()) + fail(opt.step())
    }
    return n + opt.group_count()
''' % make)
ml.add('optimizer_step_with_closure', '''
    val model = net(4, 8)
    val x = must(batch(i, 4))
    val target = must(Ml.ones([4, 1]))
    if model == null or x == null or target == null {
        return -1
    }
    val opt = must(MlOptimizer.sgd(model.parameters(), MlSGDOptions.of(0.01)))
    if opt == null {
        return -2
    }
    val stepped = opt.step_with(func() -> MlResult[Tensor] {
        val cleared = opt.zero_grad()
        match model.forward(x) {
            MlResult.Ok(y) -> {
                match Ml.mse_loss(y, target) {
                    MlResult.Ok(loss) -> {
                        val e = loss.backward()
                        return Ml.mse_loss(y, target)
                    }
                    MlResult.Err(e) -> {
                        val err: MlResult[Tensor] = MlResult.Err(e)
                        return err
                    }
                }
            }
            MlResult.Err(e) -> {
                val err: MlResult[Tensor] = MlResult.Err(e)
                return err
            }
        }
    })
    match stepped {
        MlResult.Ok(loss) -> return 1
        MlResult.Err(e) -> return -3
    }
    return 0
''')
ml.add('optimizer_and_scheduler', '''
    val layer = must(MlLinear.new(4, 2))
    if layer == null {
        return -1
    }
    val opt = must(MlOptimizer.sgd(layer.parameters(), MlSGDOptions.of(0.1)))
    if opt == null {
        return -2
    }
    val sched = must(MlScheduler.step_lr(opt, 1, 0.5))
    if sched == null {
        return -3
    }
    var n = fail(opt.step()) + fail(sched.step()) + fail(sched.step())
    match opt.lr(0) {
        MlResult.Ok(lr) -> {
            if lr < 0.1 {
                n += 1
            }
        }
        MlResult.Err(e) -> n -= 1000
    }
    match opt.group_params(0) {
        MlResult.Ok(params) -> n += params.len()
        MlResult.Err(e) -> n -= 1000
    }
    n += fail(opt.set_lr(0, 0.05)) + fail(opt.set_lr(9, 0.05)) % 2
    return n
''')
ml.add('optimizer_built_and_dropped', '''
    val layer = must(MlLinear.new(8, 8))
    if layer == null {
        return -1
    }
    val a = must(MlOptimizer.adam(layer.parameters(), MlAdamOptions.defaults()))
    val b = must(MlOptimizer.sgd(layer.parameters(), MlSGDOptions.of(0.5)))
    if a == null or b == null {
        return -2
    }
    return a.group_count() + b.group_count()
''')
ml.add('clip_and_flatten_parameters', '''
    val model = net(4, 8)
    val x = must(batch(i, 4))
    if model == null or x == null {
        return -1
    }
    val y = must(model.forward(x))
    if y == null {
        return -2
    }
    val total = must(y.sum())
    if total == null {
        return -3
    }
    var n = fail(total.backward())
    match Ml.clip_grad_norm(model.parameters(), 0.5, 2.0) {
        MlResult.Ok(norm) -> n += 1
        MlResult.Err(e) -> n -= 1000
    }
    val flat = must(Ml.parameters_to_vector(model.parameters()))
    if flat != null {
        n += flat.numel()
    }
    return n
''')
ml.add('save_load_tensors', '''
    val p = tmp_path("tensors.pt")
    val x = must(square(i, 8))
    val w = must(square(i + 1, 4))
    if x == null or w == null {
        return -1
    }
    var n = fail(Ml.save_tensors(p, [x, w]))
    match Ml.load_tensors(p) {
        MlResult.Ok(back) -> n += back.len() + back[0].numel()
        MlResult.Err(e) -> n -= 1000
    }
    if IO.delete_file(p).is_ok() {
        n += 1
    }
    return n
''', slow=True)
ml.add('save_load_module', '''
    val p = tmp_path("model.pt")
    val model = net(4, 8)
    val other = net(4, 8)
    if model == null or other == null {
        return -1
    }
    var n = fail(model.save_to(p)) + fail(other.load_from(p))
    if IO.delete_file(p).is_ok() {
        n += 1
    }
    return n
''', slow=True)
ml.add('load_missing_file_error', '''
    val model = net(4, 8)
    if model == null {
        return -1
    }
    var n = fail(model.load_from(tmp_path("no_such_model_{i % 3}.pt"))) % 2
    match Ml.load_tensors(tmp_path("no_such_tensors.pt")) {
        MlResult.Ok(back) -> n += 100000
        MlResult.Err(e) -> n += e.message.len() % 2 + 1
    }
    match MlInputArchive.load_from(tmp_path("no_such_archive.pt")) {
        MlResult.Ok(a) -> n += 100000
        MlResult.Err(e) -> n += e.message.len() % 2 + 1
    }
    return n
''')
ml.add('archive_write_read', '''
    val p = tmp_path("archive.pt")
    val x = must(square(i, 4))
    if x == null {
        return -1
    }
    val out = MlOutputArchive.new()
    var n = fail(out.write_tensor("x", x)) + fail(out.write_int("i", i)) + fail(out.write_string("name", text(i))) + fail(out.save_to(p))
    match MlInputArchive.load_from(p) {
        MlResult.Ok(a) -> {
            val back = must(a.read_tensor("x"))
            if back != null {
                n += back.numel()
            }
            match a.read_string("name") {
                MlResult.Ok(s) -> n += s.len()
                MlResult.Err(e) -> n -= 1000
            }
            match a.read_tensor("absent") {
                MlResult.Ok(t) -> n += 100000
                MlResult.Err(e) -> n += 1
            }
        }
        MlResult.Err(e) -> n -= 2000
    }
    if IO.delete_file(p).is_ok() {
        n += 1
    }
    return n
''', slow=True)
ml.add('data_loader_epoch', '''
    val data = must(square(i, 8))
    val target = must(Ml.ones([8, 1]))
    val sampler = must(MlSampler.sequential(8))
    if data == null or target == null or sampler == null {
        return -1
    }
    var loader = MlDataLoader.new(MlTensorDataset(data, target), sampler, MlDataLoaderOptions.of(3))
    var n = 0
    var batch = loader.next()
    while batch != null {
        match batch {
            MlResult.Ok(examples) -> {
                n += examples.len()
                match MlExample.stack(examples) {
                    MlResult.Ok(stacked) -> n += stacked.data.numel()
                    MlResult.Err(e) -> n -= 1000
                }
            }
            MlResult.Err(e) -> n -= 2000
        }
        batch = loader.next()
    }
    return n
''')


# --------------------------------------------------------- closed_handles

# What the handles of the network modules do after they were closed: a
# second close, a use after the close. The values are plain copies of a
# descriptor or of a native handle, so nothing in the language stops a
# program from writing these; they must be errors, not memory errors.
# This program is kept apart from the others because a failure here ends
# the process (a double free) rather than growing it.
CLOSED_DECLS = TMP_DECLS + NET_DECLS + HTTP_ERR_DECLS + WS_RESULTS + r'''
val CERT = "{TMP}/leak_cert.pem"
val KEY = "{TMP}/leak_key.pem"

-- One WebSocket connection served until the client closes it.
func ws_echo(server: HttpServer) -> Int {
    val (connection, ae) = conn_of(HttpServer.accept(server, 5000))
    if ae != 0 {
        return 0 - ae
    }
    val (request, re) = request_of(HttpConnection.read_request(connection, 16384, 1024, 5000))
    val upgraded = HttpConnection.upgrade_websocket(connection, request, 65536, 5000)
    if upgraded.is_err() {
        HttpConnection.close(connection)
        return 0 - ws_opened(upgraded)
    }
    val socket = ws_socket(upgraded)
    var n = 0
    var running = true
    while running {
        match WebSocket.receive(socket, 5000) {
            Result.Ok(m) -> {
                match m {
                    WebSocketMessage.Text(data) -> { n += 1 + ws_done(WebSocket.send_text(socket, data, 5000)) }
                    WebSocketMessage.Binary(data) -> { n += 1 + ws_done(WebSocket.send_bytes(socket, data, 5000)) }
                    else -> { running = false }
                }
            }
            Result.Err(e) -> { running = false }
        }
    }
    WebSocket.abort(socket)
    -- The handle is stale now: every call must say so.
    n += ws_done(WebSocket.send_text(socket, "late", 100)) % 2
    n += msg(WebSocket.receive(socket, 100)) % 2
    WebSocket.abort(socket)
    return n
}
'''

closed = module('closed_handles', ['http', 'websocket', 'net', 'os'], CLOSED_DECLS,
                needs=['net', 'tmpdir', 'tls'])
closed.guard = '''    if not STAND_INS.ok {
        return 0
    }
'''
closed.add('tcp_socket_closed_twice_then_used', '''
    val (l, le) = listener_of(Net.tcp_listen("127.0.0.1", 20000 + (OS.pid() + i) % 20000))
    TcpListener.close(l)
    TcpListener.close(l)
    val (s, ae) = tcp_of(TcpListener.accept(l, 10))
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", 1, 200))
    TcpSocket.close(c)
    TcpSocket.close(c)
    val we = done(TcpSocket.write(c, text(i), 10))
    val (got, re) = data_of(TcpSocket.read(c, 64, 10))
    return ae + de + we + re + got.len() + le % 2
''')
closed.add('udp_socket_closed_twice_then_used', '''
    val (s, e) = udp_of(Net.udp_bind("127.0.0.1", 0))
    UdpSocket.close(s)
    UdpSocket.close(s)
    var n = e
    match UdpSocket.recvfrom(s, 64, 10) {
        Result.Ok(p) -> { n += p.data.len() }
        Result.Err(re) -> { n += net_err(re) }
    }
    val lo = IPv4Addr.parse("127.0.0.1").value_or(IPv4Addr(127, 0, 0, 1))
    return n + done(Net.udp_sendto_v4(s, text(i), lo, 9, 10))
''')
closed.add('http_server_closed_twice_then_used', '''
    val (server, le) = server_of(Http.listen("127.0.0.1", 0))
    HttpServer.close(server)
    HttpServer.close(server)
    val (late, ae) = conn_of(HttpServer.accept(server, 10))
    return le + ae + err_of(HttpServer.port(server)) % 2
''', slow=True)
closed.add('http_connection_closed_twice_then_used', '''
    val (server, le) = server_of(Http.listen("127.0.0.1", 0))
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", port_of(HttpServer.port(server)), 5000))
    val (connection, ae) = conn_of(HttpServer.accept(server, 5000))
    HttpConnection.close(connection)
    HttpConnection.close(connection)
    val (request, re) = request_of(HttpConnection.read_request(connection, 16384, 1024, 10))
    val se = sent(HttpConnection.send_response(connection, Http.text_response(200, text(i)), 10))
    TcpSocket.close(c)
    HttpServer.close(server)
    return le + de + ae + re + se % 2
''', slow=True)
closed.add('http_client_request_after_close', '''
    val opened = HttpClient.open("http://127.0.0.1:1", "", false, 2, 1000)
    client_close(opened)
    return err_of(opened) + client_request(opened, "GET", "/x{i}", "", "", 1000, 200)
''')
closed.add('http_client_closed_twice', '''
    val opened = HttpClient.open("http://127.0.0.1:1", "", false, 2, 1000)
    client_close(opened)
    client_close(opened)
    return err_of(opened)
''')
closed.add('http_poller_used_after_close', '''
    val (server, le) = server_of(Http.listen("127.0.0.1", 0))
    val polling = Http.poller(server, 1000)
    if polling.is_err() {
        -- (no listener, so no poller, and nothing to use after its close)
        HttpServer.close(server)
        return le + err_of(polling)
    }
    val poller = polling.expect("poller")
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", port_of(HttpServer.port(server)), 5000))
    val we = done(TcpSocket.write(c, "GET / HTTP/1.1\\r\\nHost: x\\r\\n\\r\\n", 1000))
    val (ready, pe) = conn_of(poller.next(2000))
    poller.close()
    poller.close()
    var n = le + de + we + pe
    if pe == 0 {
        n += sent(poller.park(ready)) % 2
        poller.discard(ready)
        poller.discard(ready)
    }
    n += err_of(poller.next(10)) + poller.parked() + poller.waiting() + poller.accepted()
    TcpSocket.close(c)
    HttpServer.close(server)
    return n
''', slow=True)
closed.add('websocket_used_after_close', '''
    val (own, le) = server_of(Http.listen("127.0.0.1", 0))
    val server = spawn("server") {
        return ws_echo(own)
    }
    val c = WebSocket.connect("ws://127.0.0.1:{port_of(HttpServer.port(own))}/x", "", 65536, 5000)
    val socket = ws_socket(c)
    var n = ws_opened(c) + ws_done(WebSocket.send_text(socket, text(i), 5000)) + msg(WebSocket.receive(socket, 5000))
    val second = socket
    n += ws_done(WebSocket.close(socket, 1000, "done", 5000))
    n += ws_done(WebSocket.close(socket, 1000, "again", 100)) % 2
    n += ws_done(WebSocket.send_text(second, "late", 100)) % 2
    n += ws_done(WebSocket.send_bytes(second, "late", 100)) % 2
    n += ws_done(WebSocket.ping(second, "late", 100)) % 2
    n += msg(WebSocket.receive(second, 100)) % 2
    WebSocket.abort(second)
    WebSocket.abort(socket)
    if WebSocket.is_open(second) {
        n += 1000
    }
    val served = await server
    HttpServer.close(own)
    return n + served
''', slow=True)
closed.add('websocket_never_connected', '''
    val c = WebSocket.connect("ws://127.0.0.1:1/x{i}", "", 65536, 500)
    val socket = ws_socket(c)
    var n = ws_opened(c) + ws_done(WebSocket.send_text(socket, "x", 100)) % 2 + msg(WebSocket.receive(socket, 100)) % 2
    n += ws_done(WebSocket.close(socket, 1000, "", 100)) % 2
    WebSocket.abort(socket)
    if WebSocket.is_open(socket) {
        n += 1000
    }
    return n
''')
closed.add('https_server_closed_twice_then_used', '''
    val listening = Http.listen_tls("127.0.0.1", 0, CERT, KEY)
    if listening.is_err() {
        return 0
    }
    val own = listening.expect("listener")
    HttpsServer.close(own)
    HttpsServer.close(own)
    var n = 0
    match HttpsServer.accept(own, 10) {
        Result.Ok(connection) -> { HttpsConnection.close(connection) }
        Result.Err(e) -> { n += http_err(e) }
    }
    match HttpsServer.accept_tcp(own, 10) {
        Result.Ok(pending) -> { HttpsPendingConnection.close(pending) }
        Result.Err(e) -> { n += http_err(e) }
    }
    return n + err_of(HttpsServer.port(own)) % 2
''', slow=True)
closed.add('https_connection_closed_twice_then_used', '''
    val listening = Http.listen_tls("127.0.0.1", 0, CERT, KEY)
    if listening.is_err() {
        return 0
    }
    val own = listening.expect("listener")
    val server = spawn("server") {
        match HttpsServer.accept(own, 5000) {
            Result.Ok(connection) -> {
                val (request, re) = request_of(HttpsConnection.read_request(connection, 16384, 1024, 5000))
                val se = sent(HttpsConnection.send_response(connection, Http.text_response(200, "ok"), 5000))
                HttpsConnection.close(connection)
                HttpsConnection.close(connection)
                val (late, le) = request_of(HttpsConnection.read_request(connection, 16384, 1024, 10))
                val late_sent = sent(HttpsConnection.send_response(connection, Http.text_response(200, "late"), 10))
                return re + se + le % 2 + late_sent % 2
            }
            Result.Err(e) -> { return 0 - http_err(e) }
        }
        return 0
    }
    val r = Http.get_with_ca("https://127.0.0.1:{port_of(HttpsServer.port(own))}/x{i}", CERT, 5000)
    val served = await server
    HttpsServer.close(own)
    return resp(r) + served
''', slow=True)
closed.add('https_pending_closed_twice_then_handshake', '''
    val listening = Http.listen_tls("127.0.0.1", 0, CERT, KEY)
    if listening.is_err() {
        return 0
    }
    val own = listening.expect("listener")
    val (c, de) = tcp_of(Net.tcp_dial("127.0.0.1", port_of(HttpsServer.port(own)), 5000))
    var n = de
    match HttpsServer.accept_tcp(own, 5000) {
        Result.Ok(pending) -> {
            HttpsPendingConnection.close(pending)
            HttpsPendingConnection.close(pending)
            match HttpsPendingConnection.handshake(pending, 10) {
                Result.Ok(secure) -> { HttpsConnection.close(secure) }
                Result.Err(e) -> { n += http_err(e) }
            }
        }
        Result.Err(e) -> { n += http_err(e) }
    }
    TcpSocket.close(c)
    HttpsServer.close(own)
    return n

''', slow=True)


# ------------------------------------------------------------- the driver


def program(name):
    """The text of the program NAME and its manifest."""
    m = MODS[name]
    imports = ''.join('import %s\n' % x for x in m.imports if x not in ('atomic', 'io', 'os'))
    out = [imports + leak_gen.PRELUDE]
    if m.decls:
        out.append(m.decls)
    for n, (sname, body, slow) in enumerate(m.scen):
        if m.after:
            out.append('// %s\nfunc run%d(i: Int) -> Int {\n%s\n}\n\nfunc s%d(i: Int) -> Int {\n'
                       '    val n = run%d(i)\n%s\n    return n\n}' % (sname, n, body, n, n, m.after))
        else:
            out.append('// %s\nfunc s%d(i: Int) -> Int {\n%s\n}' % (sname, n, body))
    fast = ['    t += s%d(i)' % n for n, s in enumerate(m.scen) if not s[2]]
    slow = ['    t += s%d(i)' % n for n, s in enumerate(m.scen) if s[2]]
    for fname, calls in (('all_fast', fast), ('all_slow', slow)):
        if calls:
            out.append('func %s(i: Int) -> Int {\n    var t = 0\n%s\n    return t\n}' % (fname, '\n'.join(calls)))
        else:
            out.append('func %s(i: Int) -> Int {\n    return 0\n}' % fname)
    one = ['    if which == %d {\n        return s%d(i)\n    }' % (n, n) for n in range(len(m.scen))]
    out.append('func one(which: Int, i: Int) -> Int {\n%s\n    return 0\n}' % '\n'.join(one))
    out.append(leak_gen.MAIN.replace('%(per)d', str(m.fast_per_slow)))
    manifest = {
        'kind': name,
        'type': 'module',
        'fast_per_slow': m.fast_per_slow,
        'rounds_divisor': m.rounds_divisor,
        'scenarios': [{'index': n, 'name': s[0], 'slow': s[2]} for n, s in enumerate(m.scen)],
        'needs': m.needs,
    }
    return '\n\n'.join(out) + '\n', manifest


def prepare(name, tmpdir):
    """Writes what the program NAME needs into tmpdir (the LEAK_TMP of its
    runs). Returns a text saying what is missing, or None."""
    m = MODS[name]
    if 'tls' not in m.needs:
        return None
    cert = os.path.join(tmpdir, 'leak_cert.pem')
    key = os.path.join(tmpdir, 'leak_key.pem')
    pub = os.path.join(tmpdir, 'leak_pub.pem')
    if os.path.exists(cert) and os.path.exists(key) and os.path.exists(pub):
        return None
    try:
        p = subprocess.run(
            ['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-sha256', '-nodes',
             '-days', '2', '-subj', '/CN=localhost',
             '-addext', 'subjectAltName=DNS:localhost,IP:127.0.0.1',
             '-addext', 'basicConstraints=critical,CA:TRUE',
             '-keyout', key, '-out', cert],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
        if p.returncode == 0:
            p = subprocess.run(['openssl', 'pkey', '-in', key, '-pubout', '-out', pub],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
    except (OSError, subprocess.TimeoutExpired) as e:
        return 'no certificate: openssl did not run (%s)' % e
    if p.returncode != 0:
        return 'no certificate: openssl failed: %s' % p.stderr.decode('utf-8', 'replace')[-300:]
    return None


def main(argv):
    if not argv or argv[0] in ('-h', '--help'):
        print(__doc__)
        return 0
    if argv[0] == '--list':
        print('\n'.join(MODULES))
        return 0
    if argv[0] == '--prepare':
        problem = prepare(argv[1], argv[2])
        if problem:
            print(problem)
            return 1
        return 0
    want_manifest = '--manifest' in argv
    argv = [a for a in argv if a != '--manifest']
    if argv[0] not in MODS:
        print('unknown program %s (see --list)' % argv[0])
        return 2
    text, manifest = program(argv[0])
    if want_manifest:
        print(json.dumps(manifest, indent=1))
    else:
        sys.stdout.write(text)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
