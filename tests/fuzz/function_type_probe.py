"""Check the missing-return variant of a generated callback signature."""
from pathlib import Path
import subprocess


def rejects_missing_return(ironc, outdir, source):
    signature, arrow, tail = source.partition(' -> Void')
    assert arrow, 'expected a generated Void callback signature'
    path = Path(outdir) / 'missing_callback_return.iron'
    path.write_text(signature + tail + '\nfunc main() {}\n', encoding='utf-8')
    result = subprocess.run([ironc, 'check', '--borrow-check=off', str(path)], capture_output=True, text=True, timeout=30)
    if result.returncode == 1 and 'error[E0177]' in result.stderr:
        return True
    print(f'{path}: expected E0177, got {result.returncode}\n{result.stderr}')
    return False
