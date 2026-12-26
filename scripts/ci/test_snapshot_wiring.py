"""Cross-platform package defaults must agree with the pinned input catalog."""
import json
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]


class SnapshotWiring(unittest.TestCase):
    def setUp(self):
        catalog = json.loads((ROOT / 'packaging/snapshot/desktop-inputs-candidate.json').read_text(encoding='utf-8'))
        pinned = [catalog['primary']['filename'], *(e['filename'] for e in catalog['fallbacks'])]
        # Package defaults must follow the exact pinned primary and eleven
        # older desktop recovery inputs. Native admission is qualified separately.
        self.names = pinned
        self.primary_height = catalog['primary']['height']
        self.primary_sha256 = catalog['primary']['sha256']
        self.assertEqual(len(self.names), 12)
        self.assertEqual(self.primary_height, 210111)
        self.assertEqual(self.primary_sha256,
                         '079f8b967f6fbae7c10145ad0a71172bd054f82645fb27f7ef737085ab0dd9bb')
        self.assertEqual(catalog['fallbacks'][0]['height'], 206275)
        self.assertEqual(catalog['fallbacks'][0]['sha256'],
                         '59ed2a74d7ad07d734bd4d2b5040570f9b82bf31d4c474887c67a7348d39d7ae')
        self.assertEqual(catalog['fallbacks'][1]['height'], 198077)
        self.assertEqual(catalog['fallbacks'][1]['sha256'],
                         '073319519f068851c8110dc1b70401647411797aa4d9eeda4b88deabdd1b8596')
        self.assertEqual(catalog['fallbacks'][2]['height'], 169068)
        self.assertEqual(catalog['fallbacks'][2]['sha256'],
                         '4b8e2e3e6976a286b42ca1a08a67c102a063c9e65baa7e7fef2e6e60bfbd2133')
        self.assertEqual(catalog['fallbacks'][3]['height'], 167856)
        self.assertEqual(catalog['fallbacks'][3]['sha256'],
                         '902cc41720652b0a2ddef5e7b317c7265cf1c888629ffb884c88ff6541200df2')
        self.assertEqual(catalog['fallbacks'][4]['height'], 163965)
        self.assertEqual(catalog['fallbacks'][4]['sha256'],
                         '7736af68fb2ca12b71319036206e99853bb595b4dd90c4f3e22e9c8e364a6646')
        self.assertEqual(catalog['fallbacks'][5]['height'], 155650)
        self.assertEqual(catalog['fallbacks'][5]['sha256'],
                         '3a8e7cde0d366a2d7498a083848fd2734173edca070bf813098494ba12796e9b')
        self.assertEqual(catalog['fallbacks'][6]['height'], 153578)
        self.assertEqual(catalog['fallbacks'][6]['sha256'],
                         '3bb6185106744297a8ae0e6f51c0f734aab8a70eaa7044d8d5dc1880b1cf57cd')
        self.assertEqual(catalog['fallbacks'][7]['height'], 153051)
        self.assertEqual(catalog['fallbacks'][7]['sha256'],
                         '20d87ae691ebc9cd4c42a8800ce7d69af58a4bb97a565f4a8bc1532792fb513f')

    def test_new_primary_retains_previous_desktop_inputs_and_release_receipts(self):
        def inventory(version):
            filename = ROOT / 'packaging' / f'release-assets-v{version}.json'
            names = json.loads(filename.read_text(encoding='utf-8'))['required_assets']
            return {name for name in names if 'assumeutxo' in name or 'snapshot' in name}

        current = inventory('8.2.11')
        previous = inventory('8.2.10')
        self.assertLess(previous, current)
        for name in self.names[1:]:
            self.assertIn(name, previous)
        primary = self.names[0]
        self.assertEqual(current - previous, {
            primary, primary + '.manifest.json',
            primary + '.publisher.manifest.json', primary + '.publisher.manifest.sig',
            f'SHA256SUMS-assumeutxo-{self.primary_height}',
            f'snapshot-native-qualification-{self.primary_height}.json',
        })

    def test_release_notes_name_the_pinned_primary_height(self):
        notes = (ROOT / 'packaging/RELEASE-NOTES-TEMPLATE.md').read_text(encoding='utf-8')
        self.assertIn(f'| {self.primary_height:,} (preferred full-v6) |', notes)
        self.assertIn(self.names[0], notes)
        self.assertIn(f'SHA256SUMS-assumeutxo-{self.primary_height}', notes)
        self.assertIn('SHA256SUMS-assumeutxo-153051', notes)
        self.assertIn(self.names[1] + '.publisher.manifest.sig', notes)

    def test_gui_selection_and_windows_derivation_cover_all_twelve(self):
        source = (ROOT / 'qt/src/main.cpp').read_text(encoding='utf-8')
        builder = (ROOT / 'packaging/windows/build-installer.ps1').read_text(encoding='utf-8')
        for name, constant in zip(self.names, ['Primary', 'V8210', 'V829', 'V828', 'PreviousRelease', 'ImmediatePrevious', 'PreviousPrimary', 'PriorFullV6', 'RecentFallback', 'Fallback', 'LegacyFallback', 'OldestFallback']):
            self.assertEqual(re.search(r'kBundledSnapshot' + constant + r'\[\]\s*=\s*"([^"]+)"', source)[1], name)
            if constant == 'V8210':
                self.assertIn("$v8210Name = '" + name + "'", builder)
                self.assertIn("$v8210Tag = 'v8.2.10'", builder)
                self.assertIn("throw 'Required H206275 exact-lifecycle snapshot fallback missing.'", builder)
            elif constant == 'V829':
                self.assertIn("$v829Name = '" + name + "'", builder)
                self.assertIn("$v829Tag = 'v8.2.9'", builder)
                self.assertIn("throw 'Required H198077 exact-lifecycle snapshot fallback missing.'", builder)
            elif constant == 'V828':
                self.assertIn("$v828Name = '" + name + "'", builder)
                self.assertIn("$v828Tag = 'v8.2.8'", builder)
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

    def test_linux_stages_all_twelve(self):
        source = (ROOT / 'packaging/linux/stage-snapshot-pair.sh').read_text(encoding='utf-8')
        for name, variable in zip(self.names, ['PRIMARY_NAME', 'V8210_NAME', 'V829_NAME', 'V828_NAME', 'PREVIOUS_RELEASE_NAME', 'IMMEDIATE_PREVIOUS_NAME', 'PREVIOUS_PRIMARY_NAME', 'PRIOR_FULL_V6_NAME', 'RECENT_FALLBACK_NAME', 'FALLBACK_NAME', 'LEGACY_FALLBACK_NAME', 'OLDEST_FALLBACK_NAME']):
            self.assertEqual(re.search(r'^' + variable + r'="([^"]+)"', source, re.M)[1], name)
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
        self.assertEqual(defaults, [self.names[0], *self.names[8:]])
        self.assertIn('SNAPSHOT_V8210_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[1], source)
        self.assertIn('SNAPSHOT_V829_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[2], source)
        self.assertIn('SNAPSHOT_V828_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[3], source)
        self.assertIn('SNAPSHOT_PREVIOUS_RELEASE_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[4], source)
        self.assertIn('SNAPSHOT_IMMEDIATE_PREVIOUS_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[5], source)
        self.assertIn('SNAPSHOT_PREVIOUS_PRIMARY_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[6], source)
        self.assertIn('SNAPSHOT_PRIOR_FULL_V6_DAT="$(dirname "$SNAPSHOT_DAT")/' + self.names[7], source)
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
            with self.subTest(path=path):
                self.assertIn('fetch_desktop_primary.py', source)
                if path == 'macos-desktop-candidate.yml':
                    self.assertIn('--payload-url "$SNAPSHOT_PAYLOAD_URL"', source)
                    self.assertIn('--manifest-url "$SNAPSHOT_MANIFEST_URL"', source)
                    self.assertIn('cp release-inputs/*publisher.* packaging/mac/dist/', source)
                elif path == 'windows-release.yml':
                    # Tag and manual builds share the pinned, signed public
                    # input route; GITHUB_TOKEN cannot reliably list old releases.
                    candidate_url = (f'https://seed3.dinerolabs.org/v823-candidate/v8211/'
                                     f'h{self.primary_height}-{self.primary_sha256[:8]}')
                    self.assertIn(candidate_url + '/snapshot.dat', source)
                    self.assertIn(candidate_url + '/manifest.json', source)
                    self.assertIn('check_desktop_primary.py', source)
                    self.assertIn(self.names[0] + '.publisher.manifest.json', source)
                    self.assertIn(self.names[0] + '.publisher.manifest.sig', source)
                else:
                    self.assertIn('--pattern ' + self.names[0], source)
                    self.assertGreaterEqual(source.count(self.names[0] + '.publisher.manifest.json'), 2)
                    self.assertGreaterEqual(source.count(self.names[0] + '.publisher.manifest.sig'), 2)
                self.assertIn(self.names[0] + '.manifest.json', source)
                for index, height in enumerate((206275, 198077, 169068, 167856, 163965, 155650), start=1):
                    self.assertIn(f'--fallback-height {height}', source)
                    if path == 'desktop-release.yml':
                        self.assertIn("--pattern '" + self.names[index] + "*'", source)
                    if path == 'windows-release.yml':
                        if height == 155650:
                            self.assertIn('h155650/snapshot.dat', source)
                            self.assertIn('h155650/manifest.json', source)
                        else:
                            self.assertIn(self.names[index] + '.publisher.manifest.json', source)
                self.assertIn('--fallback-height 153051', source)
                self.assertIn('h153051-f7-05105aa3-20d87ae6/', source)
                if path.startswith('windows'):
                    self.assertIn('-SnapshotRecentFallbackPath', source)
                    self.assertIn('-SnapshotRecentFallbackManifestPath', source)
                if path.startswith('windows'):
                    # The hosted Windows runner exposes Python as `python`;
                    # no setup-python step provides a `python3` executable.
                    self.assertNotRegex(source, r'\bpython3\b')
                else:
                    self.assertIn('DINERO_SNAPSHOT_RECENT_FALLBACK_DAT=', source)
                    self.assertIn('DINERO_SNAPSHOT_RECENT_FALLBACK_MANIFEST=', source)
                    self.assertIn('DINERO_SNAPSHOT_LEGACY_FALLBACK_DAT=', source)
                    self.assertIn('DINERO_SNAPSHOT_LEGACY_FALLBACK_MANIFEST=', source)
                    self.assertIn('DINERO_SNAPSHOT_OLDEST_FALLBACK_DAT=', source)
                    self.assertIn('DINERO_SNAPSHOT_OLDEST_FALLBACK_MANIFEST=', source)
        for path in ['desktop-release.yml', 'macos-desktop-candidate.yml']:
            source = (ROOT / '.github/workflows' / path).read_text(encoding='utf-8')
            self.assertIn('cmp -s "${GITHUB_WORKSPACE}/tooling/packaging/mac/build-installer.sh" packaging/mac/build-installer.sh', source)

        smoke = (ROOT / '.github/workflows/windows-openssl-release-smoke.yml').read_text(encoding='utf-8')
        self.assertIn("-SnapshotFileName 'dinero-assumeutxo-210111-v6-full.dat'", smoke)
        self.assertIn('fetch_desktop_primary.py', smoke)
        candidate_url = (f'https://seed3.dinerolabs.org/v823-candidate/v8211/'
                         f'h{self.primary_height}-{self.primary_sha256[:8]}')
        for name, flag in [('snapshot.dat', '--payload-url'),
                           ('manifest.json', '--manifest-url'),
                           ('manifest.sig', '--signature-url')]:
            self.assertIn(f"{flag} '{candidate_url}/{name}'", smoke)
        self.assertIn('--publisher-signature snapshot-inputs/dinero-assumeutxo-210111-v6-full.dat.publisher.manifest.sig', smoke)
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

    def test_h153051_release_builds_verify_signed_inputs(self):
        base = self.names[8]
        signed_names = (base, base + '.manifest.json',
                        base + '.publisher.manifest.json',
                        base + '.publisher.manifest.sig')
        candidate_route = 'h153051-f7-05105aa3-20d87ae6/'
        desktop = (ROOT / '.github/workflows/desktop-release.yml').read_text(encoding='utf-8')
        desktop_steps = desktop.split('- name: Fetch full-v6 primary and exact recovery bases')[1:]
        self.assertEqual(len(desktop_steps), 2)
        for index, fragment in enumerate(desktop_steps):
            step = fragment.split('\n      - name:', 1)[0]
            if index == 0:
                candidate, release = step.split('          else\n', 1)
                self.assertIn(candidate_route, candidate)
                self.assertNotIn(candidate_route, release)
            else:
                release = step
                self.assertNotIn(candidate_route, release)
            self.assertIn('gh release download "${{ inputs.release_tag }}"', release)
            for name in signed_names:
                self.assertIn('--pattern ' + name, release)

        windows = (ROOT / '.github/workflows/windows-release.yml').read_text(encoding='utf-8')
        step = windows.split('- name: Fetch full-v6 primary and exact recovery bases', 1)[1].split('\n      - name:', 1)[0]
        self.assertIn(candidate_route, step)
        self.assertIn('--fallback-height 153051', step)
        self.assertIn(candidate_route + 'manifest.json', step)
        fetcher = (ROOT / 'packaging/snapshot/fetch_desktop_primary.py').read_text(encoding='utf-8')
        self.assertIn('full_v6_pin(catalog_path, fallback_height)', fetcher)
        self.assertIn('verify_pinned(staged_payload, staged_manifest, pin, pin["filename"])', fetcher)
        self.assertIn('verify_publisher(staged_manifest, source_manifest, source_signature,', fetcher)
        self.assertIn('--recent-fallback', step)

    def test_oldest_recovery_bases_come_from_the_docker_recovery_release(self):
        # GitHub no longer has the releases below v8.2.0. The bases they first
        # shipped with are published again with RECOVERY_SNAPSHOT_RELEASE.
        docker = (ROOT / 'Dockerfile').read_text(encoding='utf-8')
        recovery = re.search(r'^ARG RECOVERY_SNAPSHOT_RELEASE=(\S+)$', docker, re.M)[1]
        for path, steps in [('desktop-release.yml', 2), ('macos-desktop-candidate.yml', 1)]:
            source = (ROOT / '.github/workflows' / path).read_text(encoding='utf-8')
            commands = re.findall(r'gh release download (\S+) \\\n((?:\s+--.*\n)+)', source)
            for name in self.names[9:]:
                with self.subTest(path=path, name=name):
                    tags = [tag for tag, arguments in commands
                            if '--pattern ' + name + ' \\\n' in arguments]
                    self.assertEqual(tags, [recovery] * steps)
        builder = (ROOT / 'packaging/windows/build-installer.ps1').read_text(encoding='utf-8')
        for role in ('Fallback', 'LegacyFallback', 'OldestFallback'):
            self.assertIn(f"[string]$Snapshot{role}ReleaseTag = '{recovery}',", builder)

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
