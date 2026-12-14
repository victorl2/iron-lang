// Phase 6 Plan 06-03 Task 3: Mocha entry point consumed by
// @vscode/test-electron. Collects every `*.test.js` under this directory
// (already compiled by `tsc -p . --outDir out`) and runs them via Mocha's
// TDD UI. Failure count bubbles up as a rejected promise so the outer
// runTests() call fails the CI job.
import * as fs from 'node:fs';
import * as path from 'node:path';
import Mocha from 'mocha';
import { glob } from 'glob';

export async function run(): Promise<void> {
  // VS Code started and loaded the tests: runTest.ts retries a run only
  // when this file was never written.
  const marker = process.env.IRON_E2E_STARTED_MARKER;
  if (marker) fs.writeFileSync(marker, `${process.pid}\n`);
  const mocha = new Mocha({
    ui: 'tdd',
    color: true,
    // A test's limit ends a hang; the waits inside the tests are two
    // minutes each (#1825).
    timeout: 600_000,
  });

  const testsRoot = path.resolve(__dirname, '.');
  const files = await glob('**/*.test.js', { cwd: testsRoot });

  for (const f of files) {
    mocha.addFile(path.resolve(testsRoot, f));
  }

  await new Promise<void>((resolve, reject) => {
    mocha.run((failures) => {
      if (failures > 0) {
        reject(new Error(`${failures} test(s) failed`));
      } else {
        resolve();
      }
    });
  });
}
