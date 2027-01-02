#!/usr/bin/env python3
"""The fixtures of the rule on lists and views (E0377), each split into a
library and a program that uses it (#1770).

Every declaration of the fixture but `main` becomes a `type = "lib"` package,
all of it `pub`, and `main` is checked against the stub that package builds.
The verdict must be the one the two give in one file, with nothing set and
with `--borrow-check=on`: a stub states what its functions hold, call and
change, and a consumer has no other way to know.

A fixture that is no library (it has nothing but `main`, or is not accepted
once everything in it is `pub`) is skipped. KNOWN lists the differences there
are, each with its reason; one that is gone fails the test too, so the list
stays true.

Usage: split.py BUILD_DIR [-j N] [--stride N] [FIXTURE...]
"""
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
TESTS = os.path.dirname(os.path.dirname(HERE))
RULE = 'E0377'

# `on`: the two verdicts differ with the checker on alone (a loop stops at run
# time; a stored function value is a gap of the default build with the source
# as well, #2963).
KNOWN = {
    # A view a callee left in a `var` view parameter, and the caller replaced
    # or no longer reads, is held through the stub (#3078).
    'view_left_in_variable_near_misses': 'default,on',
    # Accepted against the stub, rejected with the source: a second global
    # that is a copy of a handle (`pub val k = h`), which a stub shows with no
    # initializer.
    'structural_global_val_copy': 'on',
    # The same for a copy made in a function of a global of the library.
    'structural_global_copy_assigned_first': 'on',
    'structural_global_copy_change_then_assign': 'on',
    'structural_global_copy_function_parameter': 'on',
    'structural_global_copy_given_change_then_assign': 'on',
    'structural_global_copy_loop_over_global': 'on',
    # A stub does not say which place the pointer a function returns leads to
    # (#4230).
    'structural_pointer_bound': 'on', 'structural_pointer_callee_both': 'on',
    'structural_pointer_interface': 'on', 'structural_pointer_mutual': 'on',
    'structural_pointer_swapped': 'on',
    # A function the callee keeps, reported where it is given to be kept.
    'view_read_by_function_value_given_places_kept_global': 'on',
    'view_read_by_function_value_given_places_kept_in_callee_generic_result': 'on',
    'view_read_by_function_value_given_places_kept_in_callee_list': 'on',
    'view_read_by_function_value_given_places_kept_in_callee_object': 'on',
    'view_read_by_function_value_given_places_kept_in_callee_tuple': 'on',
    'view_read_by_function_value_given_places_kept_in_callee_var': 'on',
    'view_read_by_lambda_given_places_kept_in_callee': 'off,on',
    # Rejected against the stub alone: the rule on operands takes the receiver
    # of a method without a body as lent.
    'operand_deep_plain_type': 'on', 'structural_clash_near_misses': 'on',
    'view_beside_near_misses': 'on',
    # The same for a method that runs a callback from a field (#3078).
    # These fixtures can be split now that the hook can be public (#1835).
    'for_loop_guard_near_misses': 'on', 'for_round_drop_parts': 'on',
    'for_round_parked_parts': 'on', 'for_round_parked_under_arm': 'on',
    'for_round_parked_whole': 'on',
    'for_round_holds_nothing': 'on', 'for_element_other_name_near_misses': 'on',
    'function_value_field_list': 'on',
    # The same for a function value that is given a view beside a function (#3218).
    'view_given_near_misses': 'on',
    # A view a callee left in a `var` view parameter, and the caller replaced
    # or no longer reads, is held through the stub (#3078).
    'view_left_in_variable_near_misses': 'off,on',
    # A library has the prelude since #2540, which these fixtures use. Each is
    # accepted with the source; against the stub a value is taken to be lent
    # to a call that changes it (#3078).
    'for_round_builder': 'on',
    'for_round_ends_early': 'on',
    'for_round_nocopy_parts': 'on',
    'for_round_parked_interface_part': 'on',
    'for_round_parked_parts': 'on',
    'for_route_near_misses': 'on',
    'for_unpinned_near_misses': 'on',
    'for_view_holds': 'on',
    'operand_near_misses': 'on',
    'review_structural_near_misses': 'on',
    'structural_call_near_misses': 'on',
    'thread_var_param_function': 'on',
    'view_part_near_misses': 'on',
    'view_param_lent_calls_apart': 'on',
    # A function value the program knows only from the stub (#3078). (Another
    # fixture of the first name, in compile_fail/borrow, has no difference.)
    'borrow_accept/view_param_lent_giver_many_levels': 'on',
    'view_param_lent_giver_near_misses': 'on',
    # A pointer returned through the variable a lambda captured (#4122).
    'view_read_by_call_element_result_lambda': 'off,on',
    # A view of a list behind a handle that has no name: seen through the stub
    # with the checker on alone. `unlisted`: a clash the stub does not write,
    # behind a handle to a type of the standard library (#3078).
    'view_read_by_handle_shared_list_lambda': 'off',
    'view_read_by_handle_kept_by_implementation': 'off,unlisted',
    'view_handle_near_misses': 'unlisted',
}


def run(cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                          errors='replace', timeout=120, **kw)


def key(path):
    """The name of a fixture in KNOWN: with its directory where another
    directory has a fixture of the same name that does not differ."""
    name = os.path.basename(path)[:-5]
    full = os.path.basename(os.path.dirname(path)) + '/' + name
    return full if full in KNOWN else name


def codes(p):
    return set(re.findall(r'error\[(E\d+)\]', p.stdout))


def public(text):
    """The declarations of `text`, and the members of its objects, `pub`."""
    out, inside = [], False
    for line in text.split('\n'):
        line = re.sub(r'^(?=(func|object|interface|enum|var|val|readonly|nocopy|threadsafe)\b)',
                      'pub ', line)
        member = re.match(r'^    ((?:mut |readonly |static |threadsafe )*(?:func|init|var|val)\b.*)', line)
        if member and inside:
            line = '    pub ' + member.group(1)
        if re.match(r'^pub (nocopy |threadsafe )*object\b', line):
            inside = True
        elif re.match(r'^\S', line) and not line.startswith(('--', '//')):
            inside = False
        out.append(line)
    return '\n'.join(out)


def split(text):
    """(library, program); None when there is no `main` or nothing else."""
    m = re.search(r'(?m)^((?://iron:borrow\n)?)func main\(\)', text)
    if not m:
        return None
    lines = text[m.end(1):].split('\n')
    end = 0
    if not lines[0].rstrip().endswith('}'):
        while end < len(lines) - 1 and lines[end].rstrip() != '}':
            end += 1
    lib = public(text[:m.start()] + '\n'.join(lines[end + 1:]))
    if not re.search(r'(?m)^\s*pub (readonly )?func', lib):
        return None
    # A String method of the prelude the fixtures use to read a text.
    text_of = r'((?:\w|\.|\[[^\]\n]*\])+?)\.upper\(\)'
    lib, n = re.subn(text_of + r'\.len\(\)', r'text_size(\1)', lib)
    if n:
        lib += '\npub func text_size(s: String) -> Int { return 40 }\n'
    lib, n = re.subn(text_of, r'text_again(\1)', lib)
    if n:
        lib += '\npub func text_again(s: String) -> String { return "{s} again" }\n'
    return lib, '\n'.join(lines[:end + 1]) + '\n'


def compare(build, path, work):
    """None when skipped; the difference ('' for none) otherwise."""
    with open(path, encoding='utf-8') as f:
        parts = split(f.read())
    if not parts:
        return None
    lib, app = parts
    ironc = os.path.join(build, 'ironc')
    os.makedirs(os.path.join(work, 'src'))
    with open(os.path.join(work, 'iron.toml'), 'w') as f:
        f.write('[package]\nname = "split"\nversion = "0.1.0"\ntype = "lib"\n')
    env = dict(os.environ, PATH=build + os.pathsep + os.environ['PATH'], IRON_OFFLINE='1')
    stub_path = os.path.join(work, 'target', 'split.iron-stub')
    for _ in range(2):
        with open(os.path.join(work, 'src', 'lib.iron'), 'w') as f:
            f.write(lib)
        p = run([os.path.join(build, 'iron'), 'build', '--borrow-check=off'], cwd=work, env=env)
        if p.returncode == 0 and os.path.exists(stub_path):
            break
        if 'E0280' not in p.stdout:
            return None
        # A field of a type a getter cannot return stays private.
        lib = re.sub(r'(?m)^    pub (var|val) ', r'    \1 ', lib)
    else:
        return None
    with open(stub_path) as f:
        stub = f.read()
    packed, whole = os.path.join(work, 'packed.iron'), os.path.join(work, 'whole.iron')
    with open(packed, 'w') as f:
        f.write(f'-- @file: "split.iron-stub" @line: 1 @lines: {stub.count(chr(10))}\n{stub}'
                f'-- @file: "app.iron" @line: 1\n{app}')
    with open(whole, 'w') as f:
        f.write(lib + '\n' + app)
    differs = []
    for mode, flags in (('off', ['--borrow-check=off']), ('on', ['--borrow-check=on'])):
        source = codes(run([ironc, 'check', *flags, whole]))
        through = codes(run([ironc, 'check', *flags, '--packed-source', packed]))
        # Something else is wrong with the program once it is split (a field
        # the stub keeps private): not this rule's.
        if source - {RULE} or through - {RULE}:
            return None
        if source != through:
            differs.append(mode)
    if ' unlisted;' in stub:
        differs.append('unlisted')
    return ','.join(differs)


def main():
    args = sys.argv[1:]
    build = os.path.abspath(args.pop(0))
    jobs, stride = 4, 1
    if '-j' in args:
        i = args.index('-j')
        jobs = int(args[i + 1])
        del args[i:i + 2]
    if '--stride' in args:
        i = args.index('--stride')
        stride = int(args[i + 1])
        del args[i:i + 2]
    paths = [os.path.abspath(a) for a in args]
    if not paths:
        for where in ('compile_fail/borrow/structural_*', 'compile_fail/borrow/for_element_*',
                      'compile_fail/borrow/view_*', 'compile_fail/view_*',
                      'integration/borrow_accept/*'):
            paths += glob.glob(os.path.join(TESTS, where + '.iron'))
        paths.sort()
        # (The known differences always: the list is checked whole.)
        paths = [p for i, p in enumerate(paths)
                 if i % stride == 0 or key(p) in KNOWN]
    bad, compared, known = [], 0, 0
    if not args:
        there = {key(p) for p in paths}
        bad += [f'{name}: in the known list, and no fixture' for name in KNOWN if name not in there]
    with tempfile.TemporaryDirectory(prefix='iron-stub-split-') as top:
        def one(i):
            work = os.path.join(top, str(i))
            try:
                return compare(build, paths[i], work)
            finally:
                shutil.rmtree(work, ignore_errors=True)
        with ThreadPoolExecutor(jobs) as pool:
            for path, got in zip(paths, pool.map(one, range(len(paths)))):
                name = key(path)
                if got is None:
                    if name in KNOWN:
                        bad.append(f'{name}: in the known list and not compared')
                    continue
                compared += 1
                known += name in KNOWN
                if got != KNOWN.get(name, ''):
                    bad.append(f'{name}: the stub and the source differ in [{got}], '
                               f'expected [{KNOWN.get(name, "")}]')
    if bad:
        sys.exit('\n'.join(['FAIL', *bad]))
    if compared == 0:
        sys.exit('FAIL: nothing was compared')
    print(f'stub_clashes_split OK ({compared} of {len(paths)} fixtures compared, '
          f'{known} known differences)')


if __name__ == '__main__':
    main()
