#!/usr/bin/env python3
"""A list or a String made in an expression whose view is taken in the same
expression is dropped when the statement ends (#2705).

Every use is written twice: with the value made where its view is taken
(`show(mk().view())`, `show(mk())` with a view parameter) and with the value
in a binding of a block around the statement. Both must build in every
borrow-check mode asked for, print the same lines, the lines of the `drop`
blocks of the elements included and in the same order, and leave no block
and no invalid access under valgrind (skipped when it is not installed).

  temporary_view_drops.py IRONC [--keep DIR]
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

PRELUDE = '''object D {
    val k: Int
    drop { println("drop {self.k}") }
}
object Hold { val xs: [@T] }
object Text { val s: String }
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func names() -> [String] { return [name(1), name(2)] }
func mk() -> [@T] { return [@NEW1, @NEW2] }
func rows() -> [[@T]] { return [mk(), mk()] }
func hold() -> Hold { return Hold(mk()) }
func text() -> Text { return Text(name(4)) }
func table() -> Map[String, [@T]] {
    var m = Map[String, [@T]]()
    m.put("k", mk())
    return m
}
func texts() -> Map[String, String] {
    var m = Map[String, String]()
    m.put("k", name(5))
    return m
}
func load(ok: Bool) -> Result[[@T], String] {
    if ok { return Result.Ok(mk()) }
    return Result.Err(name(7))
}
func read(ok: Bool) -> Result[String, String] {
    if ok { return Result.Ok(name(8)) }
    return Result.Err(name(9))
}
func num(ok: Bool) -> Result[Int, String] {
    if ok { return Result.Ok(1) }
    return Result.Err(name(6))
}
func show(v: @VIEW) -> Int {
    println("show {v.len()} {@READ(v[0])}")
    return v.len()
}
func both(a: @VIEW, b: @VIEW) -> Int { return a.len() * 100 + b.len() }
'''

# kind: element type, two elements, how an element is printed
KINDS = {
    'int': ('Int', '11', '12', '{}'),
    'string': ('String', 'name(11)', 'name(12)', '{}'),
    'drop': ('D', 'D(11)', 'D(12)', '{}.k'),
}
LISTS = {
    'call': 'mk()',
    'literal': '[@NEW1, @NEW2]',
    'map': 'm.get("k")',
    'slice': 'mk()[0..2]',
    'field': 'hold().xs',
    'row': 'rows()[1]',
}
STRINGS = {
    'call': 'name(3)',
    'interpolation': '"text {n} of the interpolation, on the heap"',
    'element': 'names()[1]',
    'map': 't.get("k")',
    'field': 'text().s',
    'sum': '(name(1) + name(2))',
}

# (name, statement, twin). S is the value, W its view as written, P the value
# given to a view parameter; in the twin all three name the binding `x`.
USES = [
    ('written', 'println("{show(W)}")', None),
    ('parameter', 'println("{show(P)}")', None),
    ('len', 'println("{W.len()}")', None),
    ('element', 'println("{@READ(W[1])}")', None),
    ('part', 'println("{W.slice(1, 2).len()} {@READ(W.slice(1, 2)[0])}")', 'two'),
    ('two', 'println("{both(W, P)}")', 'two'),
    ('bound', 'val e = @READ(W[1])\n    println("bound {e}")', 'bound'),
    ('assigned', 'var e = 0\n    e = show(P)\n    println("assigned {e}")', 'assigned'),
    ('statement', 'show(P)', None),
    ('condition', 'if show(P) > 0 { println("yes") }', 'condition'),
    ('skipped', 'if n > 100 and show(P) > 0 { println("yes") }', 'skipped'),
    ('reached', 'if n > 0 and show(P) > 0 { println("yes") }', 'condition'),
    ('rounds', 'for i in range(3) {\n        if show(P) + i == 1 { continue }\n'
               '        println("round {i}")\n    }', 'rounds'),
    ('while', 'var i = 0\n    while show(P) + i < 60 { i += 20 }\n    println("{i}")', 'while'),
]


def twin(form, statement):
    """The statement with its value bound to a name first."""
    bind = 'val x = S\n        '
    if form is None:
        return 'if true {\n        ' + bind + statement + '\n    }'
    if form == 'two':
        # Temporaries are dropped last made first, as bindings are.
        first, sep, rest = statement.partition('W')
        second = 'P' if 'P' in rest else 'W'
        rest = rest.replace(second, 'Y' if second == 'P' else 'V', 1)
        return ('if true {\n        ' + bind + 'val y = S\n        ' + first + 'W' + rest + '\n    }')
    if form == 'bound':
        return ('var e: @ELEM = @ZERO\n    if true {\n        ' + bind + 'e = @READ(W[1])\n    }\n'
                '    println("bound {e}")')
    if form == 'assigned':
        return ('var e = 0\n    if true {\n        ' + bind + 'e = show(P)\n    }\n'
                '    println("assigned {e}")')
    if form == 'condition':
        return ('var c = false\n    if true {\n        ' + bind + 'c = show(P) > 0\n    }\n'
                '    if c { println("yes") }')
    if form == 'skipped':
        return 'println("skipped")'
    if form == 'rounds':
        return ('for i in range(3) {\n        var c = 0\n        if true {\n        ' + bind +
                'c = show(P)\n        }\n        if c + i == 1 { continue }\n'
                '        println("round {i}")\n    }')
    if form == 'while':
        return ('var i = 0\n    var go = true\n    while go {\n        if true {\n        ' + bind +
                'go = show(P) + i < 60\n        }\n        if go { i += 20 }\n    }\n    println("{i}")')
    raise AssertionError(form)


# Whole functions: a way out of a function, a lambda, a task, a `try` that
# returns after the temporary was made, a loop over a part of the view.
FUNCTIONS = '''
func returned(m: Map[String, [@T]], t: Map[String, String], n: Int) -> Int {
    @BIND(return show(P))
}
func lambda(m: Map[String, [@T]], t: Map[String, String], n: Int) -> Int {
    val f = func() -> Int {
        @BIND(return show(@PURE))
    }
    return f()
}
func task() -> Int {
    val a = spawn("a") {
        @BIND(return show(@PURE))
    }
    return await a
}
func tried(ok: Bool) -> Result[Int, String] {
    @BIND(return Result.Ok(show(@PURE) + (try num(ok))))
}
func opened(ok: Bool) -> Result[Int, String] {
    @LOADED
}
'''
LIST_ROWS = '''
func over(stop: Bool) {
    @ROWS {
        println("{@READ(e)}")
        if stop { return }
    }
    println("over")
}
func over_tried(ok: Bool) -> Result[Int, String] {
    @TRIED {
        println("{@READ(e)}")
    }
    return Result.Ok(2)
}
'''


def subst(text, kind, value, written, named):
    elem, new1, new2, read = KINDS[kind]
    is_text = written == '.bytes()'
    if is_text:
        read = '{}'
    # @READ(...) and @BIND(...) have balanced arguments.
    while True:
        at = min((i for i in (text.find('@READ('), text.find('@BIND(')) if i >= 0), default=-1)
        if at < 0:
            break
        end, depth = at + 6, 1
        while depth:
            depth += {'(': 1, ')': -1}.get(text[end], 0)
            end += 1
        arg = text[at + 6:end - 1]
        if text.startswith('@READ(', at):
            arg = read.format(arg)
        elif named:
            arg = 'val x = S\n        ' + arg
        text = text[:at] + arg + text[end:]
    text = text.replace('@PURE', 'P')
    lines = []
    for line in text.split('\n'):
        out = ''
        for i, c in enumerate(line):
            alone = not (line[i - 1:i].isalnum() or line[i - 1:i] in '_@' and i) and \
                    not (line[i + 1:i + 2].isalnum() or line[i + 1:i + 2] == '_')
            if alone and c == 'S':
                out += value
            elif alone and c == 'W':
                out += ('x' if named else value) + written
            elif alone and c == 'P':
                out += 'x' if named else value
            elif alone and c in 'YV' and named:
                out += 'y' + (written if c == 'V' else '')
            else:
                out += c
        lines.append(out)
    text = '\n'.join(lines)
    zero = '0' if is_text or kind != 'string' else '""'
    text = text.replace('@ZERO', zero)
    text = text.replace('@ELEM', 'UInt8' if is_text else 'String' if kind == 'string' else 'Int')
    return (text.replace('@VIEW', 'Bytes' if is_text else 'View[@T]')
            .replace('@NEW1', new1).replace('@NEW2', new2).replace('@T', elem))


# A list is not read out of a field into a binding: the twin of a field
# binds what the field was given. (The other row of `rows()` is dropped too:
# the `drop` lines of a row are not compared.)
BOUND = {'hold().xs': 'mk()', 'text().s': 'name(4)', 'rows()[1]': 'mk()'}


def program(kind, value, written, named):
    if named:
        value = BOUND.get(value, value)
    is_text = written == '.bytes()'
    source = 'read' if is_text else 'load'
    loaded = ('val x = try %s(ok)\n    return Result.Ok(show(x))' if named else
              'return Result.Ok(show(try %s(ok)))') % source
    # The bodies that capture nothing use a value with no parameter in it.
    pure = 'name(3)' if is_text else 'mk()'
    captures = 'm.get' in value or 't.get' in value or '{n}' in value
    text = FUNCTIONS.replace('@LOADED', loaded)
    head, sep, tail = text.partition('func lambda')
    body = [subst(PRELUDE, kind, value, written, named).replace('{}', ''),
            subst(head, kind, value, written, named),
            subst(sep + tail, kind, pure if captures else value, written, named)]
    if not is_text:
        rows = LIST_ROWS
        if named:
            rows = (rows.replace('@ROWS', 'val x = rows()\n    for e in x.view()[1]')
                    .replace('@TRIED', 'val x = [try load(ok), mk()]\n    for e in x.view()[0]'))
        else:
            rows = (rows.replace('@ROWS', 'for e in rows().view()[1]')
                    .replace('@TRIED', 'for e in [try load(ok), mk()].view()[0]'))
        body.append(subst(rows, kind, value, written, named))
    calls = []
    for name, statement, form in USES:
        code = twin(form, statement) if named else statement
        if form == 'skipped' and not named:
            code += '\n    println("skipped")'
        body.append('func use_%s(m: Map[String, [@T]], t: Map[String, String], n: Int) {\n'
                    '    %s\n    println("end %s")\n}\n' % (name, code, name))
        body[-1] = subst(body[-1], kind, value, written, named)
        calls.append('    use_%s(m, t, 1)' % name)
    calls += ['    println("{returned(m, t, 1)}")', '    println("{lambda(m, t, 1)}")',
              '    println("{task()}")']
    outcomes = ['tried', 'opened'] + ([] if is_text else ['over_tried'])
    for f in outcomes:
        for ok in ('true', 'false'):
            calls.append('    match %s(%s) {\n        Result.Ok(v) -> println("{v}")\n'
                         '        Result.Err(e) -> println(e)\n    }' % (f, ok))
    if not is_text:
        calls += ['    over(true)', '    println("left")']
    main = ('func main() {\n    val m = table()\n    val t = texts()\n' + '\n'.join(calls) +
            '\n    println("done")\n}\n')
    return '\n'.join(body) + main


def main():
    ironc = str(Path(sys.argv[1]).resolve())
    keep = sys.argv[sys.argv.index('--keep') + 1] if '--keep' in sys.argv else None
    valgrind = shutil.which('valgrind')
    cells = [(k, w, v, '.view()') for k in KINDS for w, v in LISTS.items()]
    cells += [('int', 'text_' + w, v, '.bytes()') for w, v in STRINGS.items()]
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(keep or tmp)
        work.mkdir(parents=True, exist_ok=True)
        for kind, way, value, written in cells:
            outputs = {}
            for named in (True, False):
                label = '%s_%s_%s' % (kind, way, 'named' if named else 'made')
                src = work / (label + '.iron')
                src.write_text(program(kind, value, written, named))
                for mode in ('on',) if named else ('on', 'off'):
                    exe = work / (label + '_' + mode)
                    r = subprocess.run([ironc, 'build', '--borrow-check=' + mode, str(src),
                                        '-o', str(exe)], capture_output=True, text=True)
                    if r.returncode:
                        print('FAIL %s (%s): does not build\n%s' % (label, mode, r.stderr[:1500]))
                        failed += 1
                        continue
                    cmd = [str(exe)]
                    if valgrind:
                        cmd = [valgrind, '-q', '--leak-check=full', '--error-exitcode=9',
                               '--errors-for-leak-kinds=definite,indirect'] + cmd
                    r = subprocess.run(cmd, capture_output=True, text=True)
                    if r.returncode:
                        print('FAIL %s (%s): exit %d\n%s' % (label, mode, r.returncode, r.stderr[:1500]))
                        failed += 1
                    lines = r.stdout.split('\n')
                    if way == 'row':
                        lines = [x for x in lines if not x.startswith('drop ')]
                    outputs[named, mode] = lines
            for mode in ('on', 'off'):
                a, b = outputs.get((True, 'on')), outputs.get((False, mode))
                if a is not None and b is not None and a != b:
                    i = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
                    print('FAIL %s_%s (%s): line %d\n  named: %s\n  made:  %s'
                          % (kind, way, mode, i + 1, a[max(0, i - 4):i + 5], b[max(0, i - 4):i + 5]))
                    failed += 1
    print('temporary_view_drops: %d values, %d failed%s'
          % (len(cells), failed, '' if valgrind else ' (no valgrind)'))
    return 1 if failed else 0


sys.exit(main())
