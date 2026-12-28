"""The io, os and FileHandle modules (manual 9.5, 9.6.1, 9.9): random
sequences of file system calls in a sandbox directory, against a model of
the tree.

Each program makes a fresh directory under /tmp and works inside it:
write_file / append_file of random binary data with zero bytes and of
large generated blobs, read_file, read_file_max with limits around the
size, read_lines, file_info, copy_file and move_file with and without
overwrite, file_exists, is_dir, create_dir, delete_file, list_files,
unicode, quoted and 255-byte names, paths through a file, missing parents,
directories used as files, the empty path and paths holding a zero byte,
the path helpers (basename, dirname, extension, join_path) on arbitrary
bytes, FileHandle open / close / drop (many handles, close twice, an
existing file keeps its contents), and OS.env / env_or / has_env on
variables the harness sets (empty, unicode, '=' in the value, 5000 bytes)
and on names that cannot exist. When the fuzzer does not run as root it
also prepares files and directories without permissions and expects
PermissionDenied for them. The program removes everything it made, and
the last line checks the sandbox is gone.

Every operation that can fail returns a Result; the model gives the
IOError variant and the path it carries (the path the call was given; for
a copy or a move, the one of the two that failed):

  NotFound          the file or a directory on its path does not exist
  NotDirectory      a part of the path that must be a directory is a file
  IsDirectory       a directory where a file is needed
  AlreadyExists     the destination of a copy or move without overwrite,
                    create_dir on a file
  InvalidPath       the empty path, a zero byte, a name over 255 bytes,
                    a copy or move onto its own source
  TooLarge(limit)   read_file_max of a file that holds more than the limit
                    (a negative limit is the limit 0)
  PermissionDenied  the files prepared without permissions
  Other             delete_file of a directory that is not empty (the
                    system's number is not compared)

file_info of a path that does not exist is Ok with `exists` false;
create_dir of a directory that is already there is Ok; delete_file of a
missing file is NotFound. The probes print results through the helpers
below (rv, ri, rs, rl, fi, fh), a path as "<root>" and the rest of it.
"""
import os
import random

from stdfz_common import StdGen, Probe, lit, qtext, b2s
from pf_lang import Expected

# Variables every program may read; set here, in the process that runs the
# programs (prog_fuzz imports the generator in the worker that runs them).
ENV = {
    'IRONFZ_EMPTY': '',
    'IRONFZ_UNI': '日本 é',
    'IRONFZ_EQ': 'a=b=c',
    'IRONFZ_SP': ' spaced  out ',
    'IRONFZ_LONG': 'x' * 5000,
    'IRONFZ_NL': 'line1\nline2',
}
os.environ.update(ENV)

ROOT_USER = hasattr(os, 'geteuid') and os.geteuid() == 0
PERM_DIR = '/tmp/ironfz_perm_%d' % (os.getuid() if hasattr(os, 'getuid') else 0)


def _prepare_perm():
    """Files the programs cannot read or write (only meaningful when not
    root: root bypasses the permission bits)."""
    if ROOT_USER:
        return
    try:
        os.makedirs(PERM_DIR, exist_ok=True)
        for name, mode, body in (('noread', 0o000, b'secret'), ('nowrite', 0o444, b'ro')):
            p = os.path.join(PERM_DIR, name)
            if not os.path.exists(p):
                with open(p, 'wb') as f:
                    f.write(body)
            os.chmod(p, mode)
        d = os.path.join(PERM_DIR, 'rodir')
        os.makedirs(d, exist_ok=True)
        if not os.path.exists(os.path.join(d, 'inside')):
            with open(os.path.join(d, 'inside'), 'wb') as f:
                f.write(b'in')
        os.chmod(d, 0o555)
    except OSError:
        pass


_prepare_perm()


NAMES = ['a', 'b', 'c.txt', 'é', '日本.dat', 'x y', 'q"t', "it's", '.hid', 'tab\tn',
         'L' * 200, '%41', 'a.b.c', '-dash', 'ü', 'back\\slash', 'n' * 255, '{br}', 'z']
LONGNAME = 'm' * 256

HELPERS = '''func rp(p: String, root: String) -> String {
    if p.starts_with(root) {
        return "<root>" + q(p.byte_slice(root.byte_len(), p.byte_len()))
    }
    return q(p)
}

func ioe(e: IOError, root: String) -> String {
    match e {
        IOError.NotFound(p) -> return "NotFound[" + rp(p, root) + "]"
        IOError.PermissionDenied(p) -> return "PermissionDenied[" + rp(p, root) + "]"
        IOError.IsDirectory(p) -> return "IsDirectory[" + rp(p, root) + "]"
        IOError.NotDirectory(p) -> return "NotDirectory[" + rp(p, root) + "]"
        IOError.AlreadyExists(p) -> return "AlreadyExists[" + rp(p, root) + "]"
        IOError.InvalidPath(p) -> return "InvalidPath[" + rp(p, root) + "]"
        IOError.TooLarge(p, limit) -> return "TooLarge[" + rp(p, root) + "|{limit}]"
        IOError.DiskFull(p, written) -> return "DiskFull[" + rp(p, root) + "|{written}]"
        IOError.Closed(p) -> return "Closed[" + rp(p, root) + "]"
        IOError.Changed(p) -> return "Changed[" + rp(p, root) + "]"
        IOError.Unsupported(p) -> return "Unsupported[" + rp(p, root) + "]"
        IOError.Other(p, number, message) -> return "Other[" + rp(p, root) + "]"
    }
}

func rv(r: Result[Void, IOError], root: String) -> String {
    match r {
        Result.Ok(_) -> return "ok"
        Result.Err(e) -> return ioe(e, root)
    }
}

func ri(r: Result[Int, IOError], root: String) -> String {
    match r {
        Result.Ok(n) -> return "ok:{n}"
        Result.Err(e) -> return ioe(e, root)
    }
}

func rs(r: Result[String, IOError], root: String, a: Int, b: Int) -> String {
    match r {
        Result.Ok(data) -> return "ok:{data.byte_len()}:{digest(data)}:" + q(data.byte_slice(a, b))
        Result.Err(e) -> return ioe(e, root)
    }
}

func rl(r: Result[[String], IOError], root: String) -> String {
    match r {
        Result.Ok(lines) -> return "ok:{lines.len()}:" + q("|".join(lines))
        Result.Err(e) -> return ioe(e, root)
    }
}

func fi(r: Result[FileInfo, IOError], root: String) -> String {
    match r {
        Result.Ok(i) -> return "ok:{i.exists} {i.is_file} {i.is_dir} {i.size} {i.modified_unix > 1000000000}"
        Result.Err(e) -> return ioe(e, root)
    }
}

func fh(r: Result[shared FileHandle, IOError], root: String) -> String {
    match r {
        Result.Ok(h) -> return "ok:{h.fd >= 0}"
        Result.Err(e) -> return ioe(e, root)
    }
}

func listing(p: String, root: String) -> String {
    match IO.list_files(p) {
        Result.Ok(names) -> {
            var xs = names.split("\\n")
            xs.sort()
            var o = "ok:"
            for x in xs {
                if x != "" {
                    o += q(x) + "|"
                }
            }
            return o
        }
        Result.Err(e) -> return ioe(e, root)
    }
}

func blob(n: Int, seed: Int) -> String {
    -- a 997-byte pseudo-random chunk repeated (an append per byte would
    -- be quadratic, #597)
    var x = seed
    var chunk = ""
    for i in range(min(n, 997)) {
        x = (x * 1103515245 + 12345) % 2147483648
        chunk += String.from_byte(x / 65536 % 256)
    }
    if n <= 997 {
        return chunk
    }
    return chunk.repeat(n / 997) + chunk.byte_slice(0, n % 997)
}

func digest(s: String) -> Int {
    var h = 7
    var i = 0
    while i < s.byte_len() {
        h = (h * 31 + s.byte_at(i)) % 1000000007
        i += 1
    }
    return h
}

func sandbox() -> String {
    Math.seed(Time.now_ns())
    val root = "/tmp/ironfz_io_{Time.now_ns()}_{Math.random_int(0, 1000000000)}"
    IO.create_dir(root).expect("the sandbox directory can be made")
    return root
}'''


def blob(n, seed):
    """The bytes the Iron blob(n, seed) helper makes."""
    x = seed
    chunk = bytearray()
    for _ in range(min(n, 997)):
        x = (x * 1103515245 + 12345) % 2147483648
        chunk.append(x // 65536 % 256)
    chunk = bytes(chunk)
    if n <= 997:
        return chunk
    return chunk * (n // 997) + chunk[:n % 997]


def digest(b):
    h = 7
    for x in b:
        h = (h * 31 + x) % 1000000007
    return h


def is_long(rel):
    return any(len(c.encode()) > 255 for c in rel.split('/'))


class FS:
    """The sandbox tree: files (rel path -> bytes) and dirs (rel paths;
    '' is the sandbox itself)."""

    def __init__(self):
        self.files = {}
        self.dirs = {''}

    @staticmethod
    def join(a, b):
        return b if a == '' else a + '/' + b

    def lookup(self, rel):
        """'file', 'dir', 'missing' (the parent exists), 'ENOENT',
        'ENOTDIR' or 'ENAMETOOLONG'."""
        if rel == '':
            return 'dir'
        comps = rel.split('/')
        cur = ''
        for c in comps[:-1]:
            if len(c.encode()) > 255:
                return 'ENAMETOOLONG'
            nxt = self.join(cur, c)
            if nxt in self.files:
                return 'ENOTDIR'
            if nxt not in self.dirs:
                return 'ENOENT'
            cur = nxt
        if len(comps[-1].encode()) > 255:
            return 'ENAMETOOLONG'
        full = self.join(cur, comps[-1])
        if full in self.files:
            return 'file'
        if full in self.dirs:
            return 'dir'
        return 'missing'

    def children(self, rel):
        pre = '' if rel == '' else rel + '/'
        out = set()
        for p in list(self.files) + list(self.dirs):
            if p and p.startswith(pre) and '/' not in p[len(pre):]:
                out.add(p[len(pre):])
        return sorted(out, key=lambda s: s.encode())


# The state of a path (FS.lookup) that makes an operation on a file fail,
# and the IOError variant for it.
ERRNO = {'ENOENT': 'NotFound', 'missing': 'NotFound', 'ENOTDIR': 'NotDirectory',
         'ENAMETOOLONG': 'InvalidPath', 'dir': 'IsDirectory'}

# close() leaves the handle as it was made (`fd` keeps the number, #2209):
# that the file is closed shows in what an operation answers.


def ptext(rel):
    """What rp() prints for the sandbox path of rel."""
    return '<root>' if rel == '' else '<root>' + qtext('/' + rel)


def err(variant, shown, extra=None):
    """What ioe() prints."""
    return f'{variant}[{shown}]' if extra is None else f'{variant}[{shown}|{extra}]'


class IoGen(StdGen):
    NPROBES = (8, 18)

    def __init__(self, rng):
        super().__init__(rng)
        for m in ('io', 'os', 'time', 'math'):
            self.need_import(m)
        self.need('io', HELPERS)
        self.fs = FS()
        self.perm = not ROOT_USER and os.path.isdir(PERM_DIR)

    # ------------------------------------------------------------ paths
    def rel_target(self, want='any'):
        """A path relative to the sandbox and its expression."""
        r = self.r
        fs = self.fs
        k = r.random()
        dirs = sorted(fs.dirs)
        files = sorted(fs.files)
        if want == 'existing_file' and files:
            return r.choice(files)
        if k < 0.35 and files and want != 'new':
            return r.choice(files)
        if k < 0.45 and len(dirs) > 1 and want != 'new':
            return r.choice(dirs[1:])
        if k < 0.52 and files:
            return r.choice(files) + '/' + r.choice(NAMES[:6])
        if k < 0.58:
            return 'nodir/' + r.choice(NAMES[:6])
        base = r.choice(dirs)
        name = r.choice(NAMES) if r.random() > 0.02 else LONGNAME
        if len(base.encode()) + len(name.encode()) > 700:
            base, name = '', r.choice(NAMES[:6])
        return FS.join(base, name)

    def pexpr(self, rel):
        return 'root' if rel == '' else f'root + {lit("/" + rel)}'

    def data(self):
        """(Iron expression, bytes)."""
        r = self.r
        k = r.random()
        if k < 0.45:
            b = bytes(r.choice([0, 10, 13, 65, 97, 200, 255, 0xc3, 0xa9, 32, 9])
                      for _ in range(r.randint(0, 12)))
            return lit(b), b
        if k < 0.7:
            s = r.choice(['', 'hello', 'one\ntwo\n', 'no newline', '\n\n', 'café 日本',
                          'a\r\nb\r\n', 'x\x00y', '\x00'])
            return lit(s), s.encode()
        n = r.choice([0, 1, 255, 4095, 4096, 4097, 20000, 65539])
        seed = r.randint(1, 10**6)
        return f'blob({n}, {seed})', blob(n, seed)

    # ------------------------------------------------------------ probes
    def p_write(self):
        r = self.r
        fs = self.fs
        rel = self.rel_target()
        de, data = self.data()
        fn = r.choice(['write_file', 'append_file'])
        st = fs.lookup(rel)
        if st in ('file', 'missing'):
            text = 'ok'
            if fn == 'append_file' and st == 'file':
                fs.files[rel] = fs.files[rel] + data
            else:
                fs.files[rel] = data
        else:
            text = err(ERRNO[st], ptext(rel))
        code, out = [], []
        self.raw(code, out, [f'rv(IO.{fn}({self.pexpr(rel)}, {de}), root)'], [text])
        return Probe(code, out)

    def read_expect(self, rel, mx):
        """(error text or None, data) of a read with the limit mx (None: no limit)."""
        st = self.fs.lookup(rel)
        if mx is not None and mx < 0:
            mx = 0
        if st == 'file':
            d = self.fs.files[rel]
            if mx is not None and len(d) > mx:
                return err('TooLarge', ptext(rel), mx), b''
            return None, d
        return err(ERRNO[st], ptext(rel)), b''

    def p_read(self):
        r = self.r
        rel = self.rel_target() if r.random() < 0.9 else ''
        size = len(self.fs.files.get(rel, b''))
        mx = r.choice([-1, 0, size - 1, size, size + 1, 1 << 40, 9223372036854775807, 4096, None, None])
        e, d = self.read_expect(rel, mx)
        call = f'IO.read_file({self.pexpr(rel)})' if mx is None else f'IO.read_file_max({self.pexpr(rel)}, {mx})'
        code, out = [], []
        a = r.randint(0, max(0, len(d)))
        b = r.randint(a, min(len(d), a + 40))
        k = r.random()
        if k < 0.7:
            self.raw(code, out, [f'rs({call}, root, {a}, {b})'],
                     [e if e else f'ok:{len(d)}:{digest(d)}:{qtext(d[a:b])}'])
        elif k < 0.85:
            self.raw(code, out, [f'{call}.is_ok()', f'{call}.is_err()', f'digest({call}.value_or("none"))'],
                     [b2s(e is None), b2s(e is not None), digest(d if e is None else b'none')])
        else:
            n = self.fresh('r')
            tag = self.fresh('t')
            code += [f'match {call} {{',
                     f'    Result.Ok({n}) -> println("{tag} {{{n}.byte_len()}} {{digest({n})}}")',
                     f'    Result.Err({n}) -> println("{tag} " + ioe({n}, root))', '}']
            out.append(f'{tag} ' + (e if e else f'{len(d)} {digest(d)}'))
        return Probe(code, out)

    def p_info(self):
        r = self.r
        rel = self.rel_target() if r.random() < 0.9 else ''
        st = self.fs.lookup(rel)
        if st == 'file':
            txt = f'ok:true true false {len(self.fs.files[rel])} true'
        elif st == 'dir':
            txt = 'ok:true false true 0 true'
        elif st in ('missing', 'ENOENT'):
            txt = 'ok:false false false 0 false'
        else:
            txt = err(ERRNO[st], ptext(rel))
        code, out = [], []
        self.raw(code, out, [f'fi(IO.file_info({self.pexpr(rel)}), root)'], [txt])
        return Probe(code, out)

    def p_copy_move(self):
        r = self.r
        fs = self.fs
        mv = r.random() < 0.5
        ow = r.random() < 0.5
        src = self.rel_target('existing_file' if r.random() < 0.7 else 'any')
        dst = self.rel_target()
        alias = False
        if r.random() < 0.1 and fs.lookup(src) == 'file':
            dst, alias = src, True
        ss, ds = fs.lookup(src), fs.lookup(dst)
        dshown = '<root>' + qtext('/./' + dst) if alias else ptext(dst)
        e = None
        if ss != 'file':
            e = err(ERRNO[ss], ptext(src))
        elif ds in ('file', 'dir'):
            if dst == src:
                e = err('InvalidPath', dshown)
            elif not ow:
                e = err('AlreadyExists', dshown)
            elif ds == 'dir':
                e = err('IsDirectory', dshown)
        elif ds != 'missing':
            e = err(ERRNO[ds], dshown)
        nbytes = 0
        if e is None:
            nbytes = len(fs.files[src])
            fs.files[dst] = fs.files[src]
            if mv:
                del fs.files[src]
        dexpr = self.pexpr(dst)
        if alias:
            dexpr = f'root + {lit("/./" + dst)}'
        code, out = [], []
        if mv:
            self.raw(code, out, [f'rv(IO.move_file({self.pexpr(src)}, {dexpr}, {b2s(ow)}), root)'],
                     [e if e else 'ok'])
        else:
            self.raw(code, out, [f'ri(IO.copy_file({self.pexpr(src)}, {dexpr}, {b2s(ow)}), root)'],
                     [e if e else f'ok:{nbytes}'])
        return Probe(code, out)

    def p_simple(self):
        r = self.r
        fs = self.fs
        k = r.choice(['write_stmt', 'append_stmt', 'file_exists', 'is_dir',
                      'create_dir', 'delete_file', 'list_files', 'read_lines', 'create_dir'])
        rel = self.rel_target()
        st = fs.lookup(rel)
        pe = self.pexpr(rel)
        code, out = [], []
        if k in ('write_stmt', 'append_stmt'):
            # the Result of a write need not be used
            de, data = self.data()
            fn = 'write_file' if k == 'write_stmt' else 'append_file'
            code.append(f'IO.{fn}({pe}, {de})')
            if st in ('file', 'missing'):
                fs.files[rel] = (fs.files[rel] if st == 'file' and fn == 'append_file' else b'') + data
            self.raw(code, out, [f'IO.file_exists({pe})'], [b2s(st in ('file', 'missing', 'dir'))])
        elif k == 'file_exists':
            self.raw(code, out, [f'IO.file_exists({pe})'], [b2s(st in ('file', 'dir'))])
        elif k == 'is_dir':
            self.raw(code, out, [f'IO.is_dir({pe})'], [b2s(st == 'dir')])
        elif k == 'create_dir':
            if st == 'missing':
                fs.dirs.add(rel)
                txt = 'ok'
            elif st == 'dir':
                txt = 'ok'
            elif st == 'file':
                txt = err('AlreadyExists', ptext(rel))
            else:
                txt = err(ERRNO[st], ptext(rel))
            self.raw(code, out, [f'rv(IO.create_dir({pe}), root)', f'IO.is_dir({pe})'],
                     [txt, b2s(fs.lookup(rel) == 'dir')])
        elif k == 'delete_file':
            if st == 'file':
                del fs.files[rel]
                txt = 'ok'
            elif st == 'dir' and rel and not fs.children(rel):
                fs.dirs.discard(rel)
                txt = 'ok'
            elif st == 'dir':
                txt = err('Other', ptext(rel))
            else:
                txt = err(ERRNO[st], ptext(rel))
            self.raw(code, out, [f'rv(IO.delete_file({pe}), root)', f'IO.file_exists({pe})'],
                     [txt, b2s(fs.lookup(rel) in ('file', 'dir'))])
        elif k == 'list_files':
            if r.random() < 0.5:
                dirs = sorted(fs.dirs)
                rel = r.choice(dirs)
                st = 'dir'
                pe = self.pexpr(rel)
            if st == 'dir':
                txt = 'ok:' + ''.join(qtext(x) + '|' for x in fs.children(rel))
            elif st == 'file':
                txt = err('NotDirectory', ptext(rel))
            else:
                txt = err(ERRNO[st], ptext(rel))
            self.raw(code, out, [f'listing({pe}, root)'], [txt])
        else:
            if st == 'file':
                lines = fs.files[rel].split(b'\n')
                if lines and lines[-1] == b'':
                    lines.pop()
                txt = f'ok:{len(lines)}:' + qtext(b'|'.join(lines))
            else:
                txt = err(ERRNO[st], ptext(rel))
            self.raw(code, out, [f'rl(IO.read_lines({pe}), root)'], [txt])
        return Probe(code, out)

    def p_badpath(self):
        """The empty path and paths holding a zero byte name no file."""
        r = self.r
        fs = self.fs
        files = sorted(fs.files)
        if files and r.random() < 0.7:
            victim = r.choice(files)
            pe = f'root + {lit("/" + victim + chr(0) + "x")}'
            shown = '<root>' + qtext('/' + victim + chr(0) + 'x')
        else:
            victim = None
            pe, shown = r.choice([('""', ''), ('String.from_byte(0)', qtext(chr(0))),
                                  (f'root + {lit("/" + chr(0))}', '<root>' + qtext('/' + chr(0)))])
        bad = err('InvalidPath', shown)
        code, out = [], []
        k = r.choice(['read', 'write', 'info', 'copy', 'append', 'exists', 'handle', 'delete', 'lines',
                      'list', 'mkdir', 'move'])
        if k == 'read':
            self.raw(code, out, [f'rs(IO.read_file_max({pe}, 100), root, 0, 0)'], [bad])
        elif k == 'write':
            self.raw(code, out, [f'rv(IO.write_file({pe}, "zz"), root)'], [bad])
        elif k == 'info':
            self.raw(code, out, [f'fi(IO.file_info({pe}), root)'], [bad])
        elif k in ('copy', 'move'):
            src = files[0] if files else 'nofile'
            if k == 'copy':
                self.raw(code, out, [f'ri(IO.copy_file({self.pexpr(src)}, {pe}, true), root)'], [bad])
            else:
                self.raw(code, out, [f'rv(IO.move_file({self.pexpr(src)}, {pe}, true), root)'], [bad])
        elif k == 'append':
            self.raw(code, out, [f'rv(IO.append_file({pe}, "clobbered"), root)'], [bad])
        elif k == 'exists':
            self.raw(code, out, [f'IO.file_exists({pe})', f'IO.is_dir({pe})'], ['false', 'false'])
        elif k == 'handle':
            self.raw(code, out, [f'fh(FileHandle.open({pe}, OpenMode.ReadWrite), root)'], [bad])
        elif k == 'lines':
            self.raw(code, out, [f'rl(IO.read_lines({pe}), root)'], [bad])
        elif k == 'list':
            self.raw(code, out, [f'listing({pe}, root)'], [bad])
        elif k == 'mkdir':
            self.raw(code, out, [f'rv(IO.create_dir({pe}), root)'], [bad])
        else:
            self.raw(code, out, [f'rv(IO.delete_file({pe}), root)'], [bad])
        if victim is not None:
            d = fs.files[victim]
            self.raw(code, out, [f'rs(IO.read_file({self.pexpr(victim)}), root, 0, 0)'],
                     [f'ok:{len(d)}:{digest(d)}:'])
        return Probe(code, out)

    def p_pathfn(self):
        r = self.r
        pieces = ['a', 'b', '/', '//', '.', '..', '.x', 'f.txt', 'é', '\x00', 'a.b', '', 'tar.gz',
                  ' ', '\\']
        code, out = [], []
        for _ in range(r.randint(1, 4)):
            s = ''.join(r.choice(pieces) for _ in range(r.randint(0, 5)))
            b = s.encode()
            k = r.choice(['basename', 'dirname', 'extension', 'join_path'])
            if k == 'basename':
                i = b.rfind(b'/')
                v = b[i + 1:]
                self.line(code, out, [f'IO.basename({lit(b)})'], [v])
            elif k == 'dirname':
                i = b.rfind(b'/')
                v = b'.' if i < 0 else b'/' if i == 0 else b[:i]
                self.line(code, out, [f'IO.dirname({lit(b)})'], [v])
            elif k == 'extension':
                i = b.rfind(b'/')
                base = b[i + 1:]
                d = base.rfind(b'.')
                v = b'' if d <= 0 else base[d + 1:]
                self.line(code, out, [f'IO.extension({lit(b)})'], [v])
            else:
                t = ''.join(r.choice(pieces) for _ in range(r.randint(0, 3))).encode()
                v = t if b == b'' else b.rstrip(b'/') + b'/' + t
                self.line(code, out, [f'IO.join_path({lit(b)}, {lit(t)})'], [v])
        return Probe(code, out)

    def p_handle(self):
        r = self.r
        fs = self.fs
        code, out = [], []
        k = r.choice(['existing', 'new', 'many', 'twice', 'bad', 'reuse'])
        if k == 'existing' and fs.files:
            rel = r.choice(sorted(fs.files))
            d = fs.files[rel]
            self.raw(code, out, [f'fh(FileHandle.open({self.pexpr(rel)}, OpenMode.ReadWrite), root)',
                                 f'rs(IO.read_file({self.pexpr(rel)}), root, 0, 0)'],
                     ['ok:true', f'ok:{len(d)}:{digest(d)}:'])
        elif k == 'new':
            rel = self.rel_target('new')
            st = fs.lookup(rel)
            if st == 'missing':
                fs.files[rel] = b''
            txt = 'ok:true' if st in ('missing', 'file') else err(ERRNO[st], ptext(rel))
            self.raw(code, out, [f'fh(FileHandle.open({self.pexpr(rel)}, OpenMode.ReadWrite), root)',
                                 f'IO.file_exists({self.pexpr(rel)})'],
                     [txt, b2s(fs.lookup(rel) in ('file', 'dir'))])
        elif k == 'many':
            # the handles stay in the Results that hold them
            rel = self.rel_target('existing_file') if fs.files else ''
            if not fs.files or fs.lookup(rel) != 'file':
                return None
            cnt = r.choice([10, 100, 300])
            hs, ok = self.fresh('hs'), self.fresh('ok')
            code += [f'var {ok} = true', '{', f'    var {hs}: [Result[shared FileHandle, IOError]] = []',
                     f'    for i in range({cnt}) {{',
                     f'        {hs}.push(FileHandle.open({self.pexpr(rel)}, OpenMode.ReadWrite))',
                     f'        match {hs}[{hs}.len() - 1] {{',
                     '            Result.Ok(h) -> {', '                if h.fd < 0 {',
                     f'                    {ok} = false', '                }', '            }',
                     f'            Result.Err(_) -> {ok} = false', '        }',
                     '    }', '}']
            self.raw(code, out, [ok], ['true'])
        elif k == 'twice':
            rel = self.rel_target('new')
            st = fs.lookup(rel)
            if st not in ('missing', 'file'):
                return None
            if st == 'missing':
                fs.files[rel] = b''
            tag = self.fresh('t')
            shown = '{h.fd >= 0} {h.size().is_err()}'
            code += [f'match FileHandle.open({self.pexpr(rel)}, OpenMode.ReadWrite) {{', '    Result.Ok(h) -> {',
                     '        h.close()', '        h.close()', f'        println("{tag} {shown}")', '    }',
                     f'    Result.Err(e) -> println("{tag} " + ioe(e, root))', '}']
            out.append(f'{tag} true true')
        elif k == 'bad':
            rel = r.choice(['nodir/x'] + [d for d in sorted(fs.dirs)])
            self.raw(code, out, [f'fh(FileHandle.open({self.pexpr(rel)}, OpenMode.ReadWrite), root)'],
                     [err('NotFound' if rel == 'nodir/x' else 'IsDirectory', ptext(rel))])
        else:
            # a dropped handle is closed: the next open gets its descriptor
            rel = self.rel_target('new')
            st = fs.lookup(rel)
            if st not in ('missing', 'file'):
                return None
            if st == 'missing':
                fs.files[rel] = b''
            a, b2 = self.fresh('fa'), self.fresh('fb')
            for v, init in ((a, -1), (b2, -2)):
                code += [f'var {v} = {init}', f'match FileHandle.open({self.pexpr(rel)}, OpenMode.ReadWrite) {{',
                         f'    Result.Ok(h) -> {v} = h.fd', '    Result.Err(_) -> {}', '}']
            self.raw(code, out, [f'{a} == {b2}'], ['true'])
        return Probe(code, out)

    def p_env(self):
        r = self.r
        code, out = [], []
        names = list(ENV) + ['IRONFZ_UNSET', 'IRONFZ_empty', '', 'IRONFZ_EQ=a', 'IRONFZ_UNI\x00x',
                             '=', 'IRONFZ_SP\x00']
        for _ in range(r.randint(1, 4)):
            nm = r.choice(names)
            val = ENV.get(nm)
            k = r.choice(['env', 'env_or', 'has_env'])
            if k == 'has_env':
                self.raw(code, out, [f'OS.has_env({lit(nm)})'], [b2s(val is not None)])
            elif k == 'env_or':
                fb = r.choice(['', 'fallback', 'é'])
                self.line(code, out, [f'OS.env_or({lit(nm)}, {lit(fb)})'], [val if val is not None else fb])
            else:
                v = self.fresh('v')
                code.append(f'val {v} = OS.env({lit(nm)})')
                tag = self.fresh('t')
                code += [f'if {v} != null {{', f'    println("{tag} " + q({v}))', '} else {',
                         f'    println("{tag} null")', '}']
                out.append(f'{tag} ' + (qtext(val) if val is not None else 'null'))
        return Probe(code, out)

    def p_perm(self):
        if not self.perm:
            return None
        r = self.r
        code, out = [], []
        P = PERM_DIR
        k = r.choice(['read', 'write', 'append', 'into', 'copy_from', 'copy_into', 'move_into',
                      'info', 'lines', 'list', 'handle'])
        denied = lambda name: err('PermissionDenied', qtext(P + '/' + name))
        if k == 'read':
            self.raw(code, out, [f'rs(IO.read_file_max({lit(P + "/noread")}, 100), root, 0, 0)'], [denied('noread')])
        elif k == 'write':
            self.raw(code, out, [f'rv(IO.write_file({lit(P + "/nowrite")}, "x"), root)'], [denied('nowrite')])
        elif k == 'append':
            self.raw(code, out, [f'rv(IO.append_file({lit(P + "/nowrite")}, "x"), root)'], [denied('nowrite')])
        elif k == 'into':
            self.raw(code, out, [f'rv(IO.write_file({lit(P + "/rodir/new")}, "x"), root)'], [denied('rodir/new')])
        elif k == 'copy_from':
            dst = self.rel_target('new')
            if self.fs.lookup(dst) != 'missing':
                return None
            self.raw(code, out, [f'ri(IO.copy_file({lit(P + "/noread")}, {self.pexpr(dst)}, false), root)',
                                 f'IO.file_exists({self.pexpr(dst)})'], [denied('noread'), 'false'])
        elif k in ('copy_into', 'move_into'):
            if not self.fs.files:
                return None
            src = r.choice(sorted(self.fs.files))
            call = (f'ri(IO.copy_file({self.pexpr(src)}, {lit(P + "/rodir/new")}, true), root)'
                    if k == 'copy_into' else
                    f'rv(IO.move_file({self.pexpr(src)}, {lit(P + "/rodir/new")}, true), root)')
            self.raw(code, out, [call, f'IO.file_exists({self.pexpr(src)})'], [denied('rodir/new'), 'true'])
        elif k == 'info':
            self.raw(code, out, [f'fi(IO.file_info({lit(P + "/noread")}), root)'],
                     ['ok:true true false 6 true'])
        elif k == 'lines':
            self.raw(code, out, [f'rl(IO.read_lines({lit(P + "/noread")}), root)',
                                 f'IO.read_file({lit(P + "/noread")}).value_or("").byte_len()'],
                     [denied('noread'), 0])
        elif k == 'handle':
            self.raw(code, out, [f'fh(FileHandle.open({lit(P + "/noread")}, OpenMode.ReadWrite), root)'], [denied('noread')])
        else:
            self.raw(code, out, [f'listing({lit(P + "/rodir")}, root)'], ['ok:inside|'])
        return Probe(code, out)

    def probe_kinds(self):
        return [(6, self.p_write), (5, self.p_read), (3, self.p_info), (4, self.p_copy_move),
                (6, self.p_simple), (2, self.p_badpath), (2, self.p_pathfn), (2, self.p_handle),
                (1, self.p_env), (1, self.p_perm)]

    def program(self):
        self.add(Probe(['val root = sandbox()'], [], block=False))
        super().program()
        # remove everything: files, then directories deepest first
        fs = self.fs
        code = []
        for f in sorted(fs.files):
            code.append(f'IO.delete_file({self.pexpr(f)})')
        for d in sorted(fs.dirs, key=lambda p: -p.count('/') - (1 if p else 0)):
            if d:
                code.append(f'IO.delete_file({self.pexpr(d)})')
        code.append('IO.delete_file(root)')
        out = []
        self.raw(code, out, ['IO.file_exists(root)'], ['false'])
        self.add(Probe(code, out))


def generate(rng):
    g = IoGen(rng)
    g.program()
    return g
