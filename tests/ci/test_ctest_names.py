"""CTest names must be unique even outside the quick subset (#1759)."""
from pathlib import Path
import subprocess
import sys
import tempfile


def configure(root, second):
    (root / 'second' / 'CMakeLists.txt').write_text(
        f'add_test(NAME {second} COMMAND never_run)\n', encoding='utf-8')
    return subprocess.run([sys.argv[1], '-S', str(root), '-B', str(root / 'build'),
                           '-DQUICK_MODULE=' + sys.argv[2]],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / 'CMakeLists.txt').write_text('''cmake_minimum_required(VERSION 3.25)
project(names NONE)
enable_testing()
add_subdirectory(first)
add_subdirectory(second)
include("${QUICK_MODULE}")
''', encoding='utf-8')
    (root / 'tests/quick').mkdir(parents=True)
    (root / 'tests/quick/tests.txt').touch()
    (root / 'first').mkdir()
    (root / 'second').mkdir()
    (root / 'first/CMakeLists.txt').write_text(
        'add_test(NAME shared_name COMMAND never_run)\n', encoding='utf-8')

    good = configure(root, 'another_name')
    if good.returncode:
        sys.exit(good.stdout)
    bad = configure(root, 'shared_name')
    if bad.returncode == 0 or "Duplicate CTest name 'shared_name'" not in bad.stdout:
        sys.exit("expected a duplicate test name diagnostic\n" + bad.stdout)
