"""Cross-platform package defaults must agree with the pinned input catalog."""
import json
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]


def is_snapshot_asset(name):
    return 'assumeutxo' in name or 'snapshot' in name


def lists_only_its_primary_snapshot(required_assets):
    """A release list names one full-v6 snapshot with its receipts, none older."""
    names = {name for name in required_assets if is_snapshot_asset(name)}
    payloads = [name for name in names if name.endswith('.dat')]
    match = len(payloads) == 1 and re.fullmatch(r'dinero-assumeutxo-(\d+)-v6-full\.dat', payloads[0])
    return bool(match) and names == {
        payloads[0], payloads[0] + '.manifest.json',
        payloads[0] + '.publisher.manifest.json', payloads[0] + '.publisher.manifest.sig',
        f'SHA256SUMS-assumeutxo-{match[1]}',
        f'snapshot-native-qualification-{match[1]}.json',
    }


class SnapshotWiring(unittest.TestCase):
    def setUp(self):
        catalog = json.loads((ROOT / 'packaging/snapshot/desktop-inputs-candidate.json').read_text(encoding='utf-8'))
        pinned = [catalog['primary']['filename'], *(e['filename'] for e in catalog['fallbacks'])]
        # Package defaults must follow the exact pinned primary and thirteen
        # older desktop recovery inputs. Native admission is qualified separately.
        self.names = pinned
        self.primary_height = catalog['primary']['height']
        self.primary_sha256 = catalog['primary']['sha256']
        self.store = catalog['store']
        self.assertEqual(len(self.names), 14)
        self.assertEqual(self.primary_height, 222237)
        self.assertEqual(self.primary_sha256,
                         '589cbd9f6efaaee580ea6555357f8decaf61151ac3d81cd819726b5ff367c2f2')
        self.assertEqual(catalog['fallbacks'][0]['height'], 216548)
        self.assertEqual(catalog['fallbacks'][0]['sha256'],
                         '10d1a933496f42611925767a8c61c207fe15cc12bd45bb5aababd06ab660e452')
        self.assertEqual(catalog['fallbacks'][1]['height'], 210111)
        self.assertEqual(catalog['fallbacks'][1]['sha256'],
                         '079f8b967f6fbae7c10145ad0a71172bd054f82645fb27f7ef737085ab0dd9bb')
        self.assertEqual(catalog['fallbacks'][2]['height'], 206275)
        self.assertEqual(catalog['fallbacks'][2]['sha256'],
                         '59ed2a74d7ad07d734bd4d2b5040570f9b82bf31d4c474887c67a7348d39d7ae')
        self.assertEqual(catalog['fallbacks'][3]['height'], 198077)
        self.assertEqual(catalog['fallbacks'][3]['sha256'],
                         '073319519f068851c8110dc1b70401647411797aa4d9eeda4b88deabdd1b8596')
        self.assertEqual(catalog['fallbacks'][4]['height'], 169068)
        self.assertEqual(catalog['fallbacks'][4]['sha256'],
                         '4b8e2e3e6976a286b42ca1a08a67c102a063c9e65baa7e7fef2e6e60bfbd2133')
        self.assertEqual(catalog['fallbacks'][5]['height'], 167856)
        self.assertEqual(catalog['fallbacks'][5]['sha256'],
                         '902cc41720652b0a2ddef5e7b317c7265cf1c888629ffb884c88ff6541200df2')
        self.assertEqual(catalog['fallbacks'][6]['height'], 163965)
        self.assertEqual(catalog['fallbacks'][6]['sha256'],
                         '7736af68fb2ca12b71319036206e99853bb595b4dd90c4f3e22e9c8e364a6646')
        self.assertEqual(catalog['fallbacks'][7]['height'], 155650)
        self.assertEqual(catalog['fallbacks'][7]['sha256'],
                         '3a8e7cde0d366a2d7498a083848fd2734173edca070bf813098494ba12796e9b')
        self.assertEqual(catalog['fallbacks'][8]['height'], 153578)
        self.assertEqual(catalog['fallbacks'][8]['sha256'],
                         '3bb6185106744297a8ae0e6f51c0f734aab8a70eaa7044d8d5dc1880b1cf57cd')
        self.assertEqual(catalog['fallbacks'][9]['height'], 153051)
        self.assertEqual(catalog['fallbacks'][9]['sha256'],
                         '20d87ae691ebc9cd4c42a8800ce7d69af58a4bb97a565f4a8bc1532792fb513f')

    def test_new_primary_retains_previous_desktop_inputs_and_release_receipts(self):
        def inventory(version):
            filename = ROOT / 'packaging' / f'release-assets-v{version}.json'
            names = json.loads(filename.read_text(encoding='utf-8'))['required_assets']
            return {name for name in names if 'assumeutxo' in name or 'snapshot' in name}

        current = inventory('8.2.11')
        previous = inventory('8.2.10')
        self.assertLess(previous, current)
        for name in self.names[3:]:
            self.assertIn(name, previous)
        primary = self.names[2]
        self.assertEqual(current - previous, {
            primary, primary + '.manifest.json',
            primary + '.publisher.manifest.json', primary + '.publisher.manifest.sig',
            'SHA256SUMS-assumeutxo-210111',
            'snapshot-native-qualification-210111.json',
        })

    def test_release_after_v8_2_11_lists_only_its_primary_snapshot(self):
        # Up to v8.2.11 a release page repeated every bundled snapshot. They
        # are all in the snapshot store now, so a later page carries its own
        # primary, with its receipts, and no older snapshot.
        def required(path):
            return json.loads(path.read_text(encoding='utf-8'))['required_assets']

        def version(path):
            return tuple(int(part) for part in re.fullmatch(
                r'release-assets-v(\d+)\.(\d+)\.(\d+)\.json', path.name).groups())

        last_full = required(ROOT / 'packaging/release-assets-v8.2.11.json')
        own = sorted(name for name in last_full if '210111' in name)
        others = [name for name in last_full if not is_snapshot_asset(name)]
        self.assertEqual(len(own), 6)
        self.assertFalse(lists_only_its_primary_snapshot(last_full))
        self.assertTrue(lists_only_its_primary_snapshot(others + own))
        for missing in own:
            self.assertFalse(lists_only_its_primary_snapshot(
                others + [name for name in own if name != missing]), missing)
        self.assertFalse(lists_only_its_primary_snapshot(
            others + own + ['dinero-assumeutxo-206275-v6-full.dat.manifest.json']))
        self.assertFalse(lists_only_its_primary_snapshot(others))

        lists = sorted((ROOT / 'packaging').glob('release-assets-v*.json'), key=version)
        for path in lists:
            if version(path) > (8, 2, 11):
                self.assertTrue(lists_only_its_primary_snapshot(required(path)), path.name)
        if version(lists[-1]) > (8, 2, 11):
            self.assertIn(self.names[0], required(lists[-1]))

    def test_release_notes_link_the_primary_and_the_store_only(self):
        notes = (ROOT / 'packaging/RELEASE-NOTES-TEMPLATE.md').read_text(encoding='utf-8')
        self.assertIn(f'| {self.primary_height:,} (preferred full-v6) |', notes)
        for suffix in ('', '.manifest.json', '.publisher.manifest.json', '.publisher.manifest.sig'):
            self.assertIn(f'/v{{VERSION}}/{self.names[0]}{suffix})', notes)
        self.assertEqual(set(re.findall(r'SHA256SUMS-assumeutxo-(\d+)', notes)),
                         {str(self.primary_height)})
        for name in self.names[1:]:
            self.assertNotIn(name, notes)
        self.assertIn(f'({self.store.replace("/releases/download/", "/releases/tag/")})', notes)

    def test_gui_selection_and_windows_derivation_cover_all_fourteen(self):
        source = (ROOT / 'qt/src/main.cpp').read_text(encoding='utf-8')
        builder = (ROOT / 'packaging/windows/build-installer.ps1').read_text(encoding='utf-8')
        for name, constant in zip(self.names, ['Primary', 'V830', 'V8211', 'V8210', 'V829', 'V828', 'PreviousRelease', 'ImmediatePrevious', 'PreviousPrimary', 'PriorFullV6', 'RecentFallback', 'Fallback', 'LegacyFallback', 'OldestFallback']):
            self.assertEqual(re.search(r'kBundledSnapshot' + constant + r'\[\]\s*=\s*"([^"]+)"', source)[1], name)
            if constant == 'V830':
                self.assertIn("$v830Name = '" + name + "'", builder)
                self.assertIn("throw 'Required H216548 exact-lifecycle snapshot fallback missing.'", builder)
            elif constant == 'V8211':
                self.assertIn("$v8211Name = '" + name + "'", builder)
                self.assertIn("throw 'Required H210111 exact-lifecycle snapshot fallback missing.'", builder)
            elif constant == 'V8210':
                self.assertIn("$v8210Name = '" + name + "'", builder)
                self.assertIn("throw 'Required H206275 exact-lifecycle snapshot fallback missing.'", builder)
            elif constant == 'V829':
                self.assertIn("$v829Name = '" + name + "'", builder)
                self.assertIn("throw 'Required H198077 exact-lifecycle snapshot fallback missing.'", builder)
            elif constant == 'V828':
                self.assertIn("$v828Name = '" + name + "'", builder)
                self.assertIn("throw 'Required H169068 exact-lifecycle snapshot fallback missing.'", builder)
            elif constant == 'PreviousRelease':
                self.assertIn("$previousReleaseName = '" + name + "'", builder)
                self.assertIn("throw 'Required H167856 exact-lifecycle snapshot fallback missing.'", builder)
            elif constant == 'ImmediatePrevious':
                self.assertIn("$immediateName = '" + name + "'", builder)
                self.assertIn("throw 'Required H163965 exact-lifecycle snapshot fallback missing.'", builder)
            elif constant == 'PreviousPrimary':
                self.assertIn("$previousName = '" + name + "'", builder)
                self.assertIn("throw 'Required H155650 exact-lifecycle snapshot fallback missing.'", builder)
            elif constant == 'PriorFullV6':
                self.assertIn("$priorName = '" + name + "'", builder)
                self.assertIn("throw 'Required H153578 exact-lifecycle snapshot fallback missing.'", builder)
            else:
                self.assertIn('kBundledSnapshot' + constant + r'\[\]', builder)
        self.assertIn('SelectBundledSnapshots({', source)
        self.assertIn("fallbacks.join(';')", source)
        self.assertIn("throw 'Required older exact-lifecycle snapshot fallback missing.'", builder)
        self.assertIn("throw 'Required oldest exact-lifecycle snapshot fallback missing.'", builder)
        self.assertIn("throw 'Required H153051 exact-lifecycle snapshot fallback missing.'", builder)

    def test_linux_stages_all_fourteen(self):
        source = (ROOT / 'packaging/linux/stage-snapshot-pair.sh').read_text(encoding='utf-8')
        for name, variable in zip(self.names, ['PRIMARY_NAME', 'V830_NAME', 'V8211_NAME', 'V8210_NAME', 'V829_NAME', 'V828_NAME', 'PREVIOUS_RELEASE_NAME', 'IMMEDIATE_PREVIOUS_NAME', 'PREVIOUS_PRIMARY_NAME', 'PRIOR_FULL_V6_NAME', 'RECENT_FALLBACK_NAME', 'FALLBACK_NAME', 'LEGACY_FALLBACK_NAME', 'OLDEST_FALLBACK_NAME']):
            self.assertEqual(re.search(r'^' + variable + r'="([^"]+)"', source, re.M)[1], name)
        self.assertIn('verify_and_stage "$V830_DATA"', source)
        self.assertIn('verify_and_stage "$V8211_DATA"', source)
        self.assertIn('verify_and_stage "$V8210_DATA"', source)
        self.assertIn('verify_and_stage "$V829_DATA"', source)
        self.assertIn('verify_and_stage "$V828_DATA"', source)
        self.assertIn('verify_and_stage "$PREVIOUS_RELEASE_DATA"', source)
        self.assertIn('verify_and_stage "$IMMEDIATE_PREVIOUS_DATA"', source)
        self.assertIn('verify_and_stage "$LEGACY_FALLBACK_DATA"', source)
        self.assertIn('verify_and_stage "$OLDEST_FALLBACK_DATA"', source)
        self.assertIn('verify_and_stage "$PREVIOUS_PRIMARY_DATA"', source)
        self.assertIn('verify_and_stage "$PRIOR_FULL_V6_DATA"', source)
        self.assertIn('verify_and_stage "$RECENT_FALLBACK_DATA"', source)
        self.assertIn('--recent-fallback', source)
        self.assertIn('check_desktop_primary.py', source)

    def test_macos_defaults_and_copy_destinations_agree(self):
        source = (ROOT / 'packaging/mac/build-installer.sh').read_text(encoding='utf-8')
        defaults = re.findall(r'packaging/mac/snapshot/([^"}]+\.dat)', source)
        self.assertEqual(defaults, [self.names[0], *self.names[10:]])
        self.assertIn('SNAPSHOT_V830_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[1], source)
        self.assertIn('SNAPSHOT_V8211_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[2], source)
        self.assertIn('SNAPSHOT_V8210_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[3], source)
        self.assertIn('SNAPSHOT_V829_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[4], source)
        self.assertIn('SNAPSHOT_V828_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[5], source)
        self.assertIn('SNAPSHOT_PREVIOUS_RELEASE_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[6], source)
        self.assertIn('SNAPSHOT_IMMEDIATE_PREVIOUS_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[7], source)
        self.assertIn('SNAPSHOT_PREVIOUS_PRIMARY_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[8], source)
        self.assertIn('SNAPSHOT_PRIOR_FULL_V6_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[9], source)
        for name in self.names:
            self.assertIn('Contents/Resources/' + name, source)

    def test_windows_server_defaults_agree(self):
        builder = (ROOT / 'packaging/windows/build-server-installer.ps1').read_text(encoding='utf-8')
        nsis = (ROOT / 'packaging/windows/dinero-server-installer.nsi').read_text(encoding='utf-8')
        self.assertEqual(re.search(r"\$SnapshotFileName\s*=\s*'([^']+)'", builder)[1], self.names[0])
        self.assertEqual(re.search(r'!define SNAPSHOT_FILE "([^"]+)"', nsis)[1], self.names[0])
        self.assertIn('check_desktop_primary.py', builder)
        self.assertIn("if ($SnapshotFileName -match '-v6-full\\.dat$')", builder)

    def test_release_workflows_fetch_and_pass_the_new_primary(self):
        for path in ['windows-release.yml', 'desktop-release.yml', 'macos-desktop-candidate.yml']:
            source = (ROOT / '.github/workflows' / path).read_text(encoding='utf-8')
            steps = source.split('- name: Fetch full-v6 primary and exact recovery bases')[1:]
            self.assertEqual(len(steps), 2 if path == 'desktop-release.yml' else 1)
            python = 'python' if path.startswith('windows') else 'python3'
            with self.subTest(path=path):
                for index, fragment in enumerate(steps):
                    step = fragment.split('\n      - name:', 1)[0]
                    self.assertEqual(step.count(python + ' packaging/snapshot/fetch_desktop_inputs.py'), 1)
                    # The Intel release stage is never built from a candidate.
                    if (path, index) != ('desktop-release.yml', 1):
                        self.assertIn('--primary-payload-url "$SNAPSHOT_PAYLOAD_URL"', step)
                        self.assertIn('--primary-manifest-url "$SNAPSHOT_MANIFEST_URL"', step)
                    if not path.startswith('windows'):
                        self.assertIn('--destination release-inputs', step)
                        for role in ('', 'RECENT_FALLBACK_', 'FALLBACK_', 'LEGACY_FALLBACK_', 'OLDEST_FALLBACK_'):
                            self.assertIn(f'DINERO_SNAPSHOT_{role}DAT=', step)
                            self.assertIn(f'DINERO_SNAPSHOT_{role}MANIFEST=', step)
                self.assertIn(self.names[0] + '.manifest.json', source)
                if path == 'macos-desktop-candidate.yml':
                    self.assertIn('cp release-inputs/*publisher.* packaging/mac/dist/', source)
                if path.startswith('windows'):
                    self.assertIn('--destination packaging/windows/dist', steps[0])
                    self.assertIn('check_desktop_primary.py', source)
                    self.assertIn(self.names[0] + '.publisher.manifest.json', source)
                    self.assertIn(self.names[0] + '.publisher.manifest.sig', source)
                    self.assertIn('-SnapshotRecentFallbackPath', source)
                    self.assertIn('-SnapshotRecentFallbackManifestPath', source)
                    # The hosted Windows runner exposes Python as `python`;
                    # no setup-python step provides a `python3` executable.
                    self.assertNotRegex(source, r'\bpython3\b')
        for path in ['desktop-release.yml', 'macos-desktop-candidate.yml']:
            source = (ROOT / '.github/workflows' / path).read_text(encoding='utf-8')
            self.assertIn('cmp -s "${GITHUB_WORKSPACE}/tooling/packaging/mac/build-installer.sh" packaging/mac/build-installer.sh', source)

        smoke = (ROOT / '.github/workflows/windows-openssl-release-smoke.yml').read_text(encoding='utf-8')
        self.assertIn("-SnapshotFileName 'dinero-assumeutxo-222237-v6-full.dat'", smoke)
        self.assertIn('python packaging/snapshot/fetch_desktop_primary.py \\\n'
                      '            --destination snapshot-inputs\n', smoke)
        self.assertIn('--publisher-signature snapshot-inputs/dinero-assumeutxo-222237-v6-full.dat.publisher.manifest.sig', smoke)
        version = re.search(r"-Version '([^']+)'", smoke)[1]
        filename = 'Dinero-Server-' + version + '-windows-x86_64-Setup.exe'
        self.assertEqual(smoke.count(filename), 2, 'Install and artifact paths must match the built version')
        numeric_version = version.split('-')[0] + '.0'
        self.assertIn("$numericVersion -ne '" + numeric_version + "'", smoke)

    def test_pr_workflows_do_not_fetch_live_full_v6_primary_before_rotation(self):
        for workflow in (ROOT / '.github/workflows').glob('*.yml'):
            source = workflow.read_text(encoding='utf-8')
            if 'pull_request:' not in source:
                continue
            with self.subTest(workflow=workflow.name):
                self.assertNotRegex(source, r'https://[^\s\'"/]+/snapshot/full-v6/(?:latest/)?(?:snapshot\.dat|manifest\.json)')

    def test_every_full_v6_input_is_fetched_through_the_signature_check(self):
        inputs = (ROOT / 'packaging/snapshot/fetch_desktop_inputs.py').read_text(encoding='utf-8')
        self.assertIn('staged = [_repeat(lambda: fetch(\n'
                      '        primary_payload_url, primary_manifest_url, catalog_path, destination,', inputs)
        self.assertIn('if pin.get("format_version") == 6:\n'
                      '            staged.append(_repeat(lambda: fetch(\n'
                      '                None, None, catalog_path, destination,', inputs)
        fetcher = (ROOT / 'packaging/snapshot/fetch_desktop_primary.py').read_text(encoding='utf-8')
        self.assertIn('full_v6_pin(catalog_path, fallback_height)', fetcher)
        self.assertIn('verify_pinned(staged_payload, staged_manifest, pin, pin["filename"])', fetcher)
        self.assertIn('verify_publisher(staged_manifest, source_manifest, source_signature,', fetcher)
        self.assertIn('raise ValueError("publisher manifest signature is required")', fetcher)
        windows = (ROOT / '.github/workflows/windows-release.yml').read_text(encoding='utf-8')
        step = windows.split('- name: Fetch full-v6 primary and exact recovery bases', 1)[1].split('\n      - name:', 1)[0]
        self.assertIn('--recent-fallback', step)

    def test_every_build_takes_its_snapshots_from_the_catalog_store(self):
        catalog = json.loads((ROOT / 'packaging/snapshot/desktop-inputs-candidate.json').read_text(encoding='utf-8'))
        self.assertRegex(catalog['store'], r'^https://github\.com/DineroLabs/[^\s]+[^/\s]$')
        # A release page, a release tag or a fleet server as a snapshot source
        # is a second place to keep in step, and a build that stops when an
        # old release is hidden or a server is down.
        builds = ['Dockerfile', 'packaging/docker/Dockerfile.full-v6',
                  'packaging/windows/build-installer.ps1', 'packaging/windows/build-server-installer.ps1',
                  *('.github/workflows/' + name for name in (
                      'desktop-release.yml', 'macos-desktop-candidate.yml', 'windows-release.yml',
                      'windows-openssl-release-smoke.yml', 'docker-publish.yml'))]
        for path in builds:
            source = (ROOT / path).read_text(encoding='utf-8')
            with self.subTest(path=path):
                self.assertNotRegex(source, r'https://[^\s\'"]*(?:assumeutxo|utxo-snapshot|snapshot\.dat|manifest\.(?:json|sig))')
                self.assertNotRegex(source, r'gh release download')
                self.assertNotRegex(source, r'dinerolabs\.org/')
                self.assertNotRegex(source, r'ReleaseTag|_SNAPSHOT_RELEASE')
        docker = (ROOT / 'Dockerfile').read_text(encoding='utf-8')
        self.assertEqual(docker.count('python3 /verify/fetch_desktop_inputs.py'), 1)
        self.assertNotIn('fetch_desktop_primary.py \\', docker)
        self.assertIn('print(json.load(open("/verify/desktop-inputs-candidate.json"))["store"])', docker)
        self.assertEqual(re.findall(r'curl -fsSL -O "\$\{(\w+)\}/[^"]*(?:assumeutxo|utxo-snapshot)', docker),
                         ['STORE', 'STORE'])
        self.assertIn('!packaging/snapshot/fetch_desktop_inputs.py\n',
                      (ROOT / 'Dockerfile.dockerignore').read_text(encoding='utf-8'))
        self.assertIn('      - packaging/snapshot/fetch_desktop_inputs.py\n',
                      (ROOT / '.github/workflows/docker-publish.yml').read_text(encoding='utf-8'))
        for path in builds[2:4]:
            builder = (ROOT / path).read_text(encoding='utf-8')
            with self.subTest(path=path):
                self.assertIn("'packaging\\snapshot\\desktop-inputs-candidate.json') | ConvertFrom-Json).store)", builder)
                urls = re.findall(r'\$url = "([^"]+)"', builder)
                self.assertGreaterEqual(len(urls), 3)
                for url in urls:
                    self.assertRegex(url, r'^\$(?:Store|SnapshotStore)/\$\w+$')
        # A base whose manifest is not <payload>.manifest.json says so in the catalog.
        self.assertEqual({entry['filename']: entry['manifest_filename']
                          for entry in catalog['fallbacks'] if 'manifest_filename' in entry},
                         {self.names[12]: 'dinero-assumeutxo-99677-v4.manifest.json'})

    def test_full_v6_fallbacks_precede_older_bases_in_every_runtime(self):
        for path in ('qt/src/main.cpp', 'docker-entrypoint.sh'):
            source = (ROOT / path).read_text(encoding='utf-8')
            with self.subTest(path=path):
                self.assertIn(self.names[1], source)
                self.assertLess(source.index(self.names[1]), source.index(self.names[2]))
                self.assertLess(source.index(self.names[2]), source.index(self.names[3]))
                self.assertLess(source.index(self.names[3]), source.index(self.names[4]))
        docker = (ROOT / 'Dockerfile').read_text(encoding='utf-8')
        fallback_list = re.search(r'ENV DINERO_SNAPSHOT_FALLBACKS="([^"]+)"', docker)[1]
        self.assertLess(fallback_list.index(self.names[1]), fallback_list.index(self.names[2]))
        self.assertLess(fallback_list.index(self.names[2]), fallback_list.index(self.names[3]))
        self.assertLess(fallback_list.index(self.names[3]), fallback_list.index(self.names[4]))
        self.assertIn('dinero-assumeutxo-153051-v6-full.dat*',
                      (ROOT / 'Dockerfile').read_text(encoding='utf-8'))
        self.assertIn('recent-fallback',
                      (ROOT / 'packaging/mac/build-installer.sh').read_text(encoding='utf-8'))


if __name__ == '__main__':
    unittest.main()
