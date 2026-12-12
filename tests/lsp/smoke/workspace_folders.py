"""Exercise startup, removal and re-addition with distinct package format settings."""
from pathlib import Path
import sys
import tempfile

from package_files import Client


def main(binary):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        folders = []
        for name, width in [('first', 2), ('second', 6)]:
            folder = root / name
            folder.mkdir()
            (folder / 'iron.toml').write_text(
                f'[package]\nname = "{name}"\nversion = "0.1.0"\n[fmt]\nindent_width = {width}\n')
            (folder / 'main.iron').write_text(f'pub func {name}_symbol() {{\nprintln(1)\n}}\n')
            folders.append({'name': name, 'uri': folder.as_uri()})
        client = Client(binary, root)
        try:
            response = client.request('initialize', {'rootUri': folders[0]['uri'],
                                      'workspaceFolders': folders, 'capabilities': {}})
            support = response['capabilities']['workspace']['workspaceFolders']
            assert support['supported'] and support['changeNotifications']
            client.notify('initialized', {})

            def symbols():
                return {item['name'] for item in client.request('workspace/symbol', {'query': 'symbol'})}

            assert symbols() == {'first_symbol', 'second_symbol'}
            for folder, width in zip(folders, [2, 6]):
                path = folder['name'] + '/main.iron'
                client.open(path)
                edits = client.request('textDocument/formatting', {
                    'textDocument': {'uri': client.uri(path)}, 'options': {'tabSize': 4, 'insertSpaces': True}})
                assert '\n' + ' ' * width + 'println' in edits[0]['newText'], edits
            # A nested package has its own options even without a separate folder.
            nested = root / 'second' / 'inner'
            nested.mkdir()
            manifest = nested / 'iron.toml'
            manifest.write_text('[fmt]\nindent_width = 3\n')
            source = nested / 'other.iron'
            source.write_text('func nested() {\nprintln(3)\n}\n')
            client.open('second/inner/other.iron')
            for width in (3, 6):
                edits = client.request('textDocument/formatting', {
                    'textDocument': {'uri': source.as_uri()}, 'options': {'tabSize': 4, 'insertSpaces': True}})
                assert '\n' + ' ' * width + 'println' in edits[0]['newText'], edits
                if width == 3:
                    manifest.unlink()
                    client.notify('workspace/didChangeWatchedFiles',
                                  {'changes': [{'uri': manifest.as_uri(), 'type': 3}]})

            for added, removed in [([], [folders[1]]), ([folders[1]], [])]:
                client.notify('workspace/didChangeWorkspaceFolders', {'event': {'added': added, 'removed': removed}})
                assert symbols() == ({'first_symbol', 'second_symbol'} if added else {'first_symbol'})
            # Re-adding a folder starts a fresh disk parse. A subsequent deletion
            # must win even when the parser still owns an older copy of the file.
            second = root / 'second'
            closed = second / 'closed.iron'
            closed.write_text('pub func closed_symbol() {}\n')
            def update(added, removed):
                client.notify('workspace/didChangeWorkspaceFolders',
                              {'event': {'added': added, 'removed': removed}})

            update([], [folders[1]])
            update([folders[1]], [])
            assert 'closed_symbol' in symbols()
            update([], [folders[1]])
            update([folders[1]], [])
            closed.unlink()
            client.notify('workspace/didChangeWatchedFiles',
                          {'changes': [{'uri': closed.as_uri(), 'type': 3}]})
            assert symbols() == {'first_symbol', 'second_symbol'}
            # Removing an overlapping root must preserve the other root and
            # its unsaved overlays. The final removal clears previous reports.
            inner = {'name': 'inner', 'uri': nested.as_uri()}
            client.notify('textDocument/didChange', {
                'textDocument': {'uri': source.as_uri(), 'version': 2},
                'contentChanges': [{'text': 'pub func overlay_symbol() {}\n'}]})
            update([inner], [])
            update([], [folders[1]])
            assert symbols() == {'first_symbol', 'overlay_symbol'}
            prior = client.request('workspace/diagnostic', {'previousResultIds': []})
            report, = [r for r in prior['items'] if r['uri'] == source.as_uri()]
            update([], [inner])
            cleared = client.request('workspace/diagnostic', {
                'previousResultIds': [{'uri': source.as_uri(), 'value': report['resultId']}]})
            old, = [r for r in cleared['items'] if r['uri'] == source.as_uri()]
            assert old['kind'] == 'full' and old['items'] == [] and 'resultId' not in old
            assert symbols() == {'first_symbol'}
            client.request('shutdown', None)
            client.notify('exit', None)
        finally:
            client.proc.kill()
            client.proc.wait()


if __name__ == '__main__':
    main(sys.argv[1])
