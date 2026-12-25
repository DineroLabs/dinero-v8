#!/usr/bin/env python3
"""Write THIRD_PARTY_NOTICES.txt, the credits that ship in every download.

Rust packages come from every Cargo.lock in the repository. dinero-sv2/ holds
the lock of the bundled SV2 miners. Everything else is in components.json.
Run it after a dependency changes, with the submodules checked out and after
rust/owned_sources/materialize.py and cargo fetch --locked.
"""
import json
import os
from pathlib import Path
import re
import subprocess
import tomllib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
LICENCE_FILE = re.compile(r'(?i)^(licen[cs]e|copying|notice|copyright|unlicense|authors)')
RULE = '=' * 78

INTRO = '''Third-party notices for Dinero

Dinero is built with the work of many open-source authors. We thank them all.
None of them has reviewed or endorsed Dinero.

Dinero's shielded pool is built on the open-source Orchard and Halo 2
technology by Sean Bowe, Jack Grigg, Daira-Emma Hopwood, Ying Tong Lai,
Kris Nuttycombe and the other Orchard and Halo 2 developers.
It uses changed copies of their orchard, halo2_proofs, halo2_gadgets,
sinsemilla, reddsa, zcash_spec and zip32 packages. Every changed file is listed
in Dinero's source code, in rust/shielded_fork/modifications.json.

This file covers every Dinero download, so it can name a component that your
download does not contain. Dinero's own licence is in the file LICENSE.
'''


def rust_packages(our_crates):
    locks = subprocess.run(['git', '-C', str(ROOT), 'ls-files', '-co', '--exclude-standard',
                            'Cargo.lock', '**/Cargo.lock'],
                           check=True, capture_output=True, text=True).stdout.split()
    return sorted({(package['name'], package['version'])
                   for lock in locks
                   for package in tomllib.loads((ROOT / lock).read_text())['package']
                   if 'source' in package or not (package['name'] in our_crates
                                                  or package['name'].startswith('dinero-'))})


def find_crate(name, version):
    owned = ROOT / 'rust/owned_sources/materialized'
    cargo = Path(os.environ.get('CARGO_HOME', Path.home() / '.cargo'))
    for folder in (owned / 'dinero-rust-sources/vendor', owned / 'bulletproofs-vendor',
                   *sorted((cargo / 'registry/src').glob('*'))):
        if (folder / (name + '-' + version) / 'Cargo.toml').is_file():
            return folder / (name + '-' + version)
    raise SystemExit('source not found: ' + name + ' ' + version)


def rust_component(name, version, config):
    path = find_crate(name, version)
    package = tomllib.loads((path / 'Cargo.toml').read_text())['package']
    mapped = config['rust_texts'].get(name + ' ' + version) or config['rust_texts'].get(name)
    files = ([HERE / 'texts' / text for text in mapped] if mapped else
             sorted(p for p in path.iterdir() if p.is_file() and LICENCE_FILE.match(p.name)))
    item = {'name': name, 'version': version, 'license': package.get('license', 'see text'),
            'url': package.get('repository') or 'https://crates.io/crates/' + name}
    if not files:
        authors = ', '.join(re.sub(r' *<.*?>', '', author) for author in package['authors'])
        item['note'] = 'By ' + authors + '. The project publishes no licence file.'
    return item, files


def main():
    config = json.loads((HERE / 'components.json').read_text())
    libraries = [(entry, [ROOT / name for name in entry.get('files', [])]
                  + [HERE / 'texts' / name for name in entry.get('texts', [])])
                 for entry in config['components']]
    rust = [rust_component(*package, config) for package in rust_packages(config['our_crates'])]
    numbers = {}
    lines = [INTRO]
    for title, components in (('Libraries and data', libraries), ('Rust packages', rust)):
        lines += [RULE, title, RULE, '']
        for item, files in components:
            lines += [(item['name'] + ' ' + item.get('version', '')).rstrip(),
                      '  Licence: ' + item['license'], '  Source: ' + item['url']]
            if 'note' in item:
                lines.append('  ' + item['note'])
            texts = [p.read_text(encoding='utf-8').replace('\r\n', '\n').strip('\n') for p in files]
            used = [str(numbers.setdefault(text, len(numbers) + 1)) for text in texts]
            if used:
                lines.append('  Texts below: ' + ', '.join(dict.fromkeys(used)))
            lines.append('')
    lines += [RULE, 'Licence texts and copyright notices', RULE, '']
    for text, number in numbers.items():
        lines += ['--- Text ' + str(number) + ' ' + '-' * 60, '', text, '']
    (ROOT / 'THIRD_PARTY_NOTICES.txt').write_text('\n'.join(lines), encoding='utf-8')
    print('THIRD_PARTY_NOTICES.txt:', len(libraries), 'libraries,', len(rust), 'Rust packages')


if __name__ == '__main__':
    main()
