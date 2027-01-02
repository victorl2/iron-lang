#!/usr/bin/env python3
"""The inventory service passes `iron check` in every mode of the checker.

test_inventory_service runs it and needs a MySQL server, so it is skipped on
most machines; a change that refused the program was merged that way (#4340).

    inventory_check.py IRON APPS_INVENTORY
"""
import pathlib
import shutil
import subprocess
import sys
import tempfile

iron, app = pathlib.Path(sys.argv[1]).resolve(), pathlib.Path(sys.argv[2])
with tempfile.TemporaryDirectory() as tmp:
    work = pathlib.Path(tmp) / 'inventory'
    shutil.copytree(app, work, ignore=shutil.ignore_patterns('target', '.iron-build', 'tests', 'stub'))
    for mode in ('on', 'strict', 'off'):
        r = subprocess.run([iron, 'check', '--borrow-check=' + mode], cwd=work, capture_output=True, text=True)
        if r.returncode:
            sys.exit(f'FAIL: --borrow-check={mode}\n{r.stdout}{r.stderr}')
print('inventory check OK')
