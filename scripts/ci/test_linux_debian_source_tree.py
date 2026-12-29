#!/usr/bin/env python3
"""Run the Linux release step that hands the source tree to the Debian build.

dh_clean deletes *.orig files anywhere in the tree. Prepared Rust sources from
the first build contain Cargo.toml.orig and are compared with a pinned record,
so none may still be there when the Debian build starts.
"""

import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
STEP = '- name: Reclaim verified first-build workspace for Debian packaging'
PREPARED = ('rust/owned_sources/materialized', 'rust/shielded_fork/build')


def step_script() -> str:
    lines = (ROOT / '.github/workflows/linux-release.yml').read_text().splitlines()
    step = next(i for i, line in enumerate(lines) if line.strip() == STEP)
    start = next(i for i in range(step + 1, len(lines)) if lines[i].strip() == 'run: |')
    indent = len(lines[start]) - len(lines[start].lstrip())
    body = []
    for line in lines[start + 1:]:
        if line.strip() and len(line) - len(line.lstrip()) <= indent:
            break
        body.append(line[indent + 2:])
    # GitHub fills in these expressions before bash sees the script.
    return re.sub(r'\$\{\{.*?\}\}', 'expression', '\n'.join(body))


class DebianSourceTree(unittest.TestCase):
    def test_no_prepared_rust_source_reaches_dh_clean(self):
        with tempfile.TemporaryDirectory() as directory:
            tree = Path(directory)
            for folder in PREPARED:
                crate = tree / folder / 'deps/crate'
                crate.mkdir(parents=True)
                (crate / 'Cargo.toml.orig').write_text('[package]\n')
            # Only the two checks before the removal are stand-ins.
            for name in ('scripts/ci/prune_linux_release_build_space.sh', 'rust/owned_sources/materialize.py'):
                (tree / name).parent.mkdir(parents=True, exist_ok=True)
                (tree / name).write_text('')
            process = subprocess.run(['bash', '-e', '-c', step_script()], cwd=tree, text=True, capture_output=True,
                                     env=dict(os.environ, PYTHONDONTWRITEBYTECODE='1'))
            self.assertEqual(process.returncode, 0, process.stderr)
            self.assertEqual([str(path.relative_to(tree)) for path in tree.rglob('*.orig')], [])


if __name__ == '__main__':
    unittest.main()
