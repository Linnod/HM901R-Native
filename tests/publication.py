"""Exercise build output handling on a temporary filesystem, without compiling or flashing."""
from contextlib import redirect_stdout
from hashlib import sha256
from io import BytesIO, StringIO
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from urllib.error import HTTPError, URLError
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT), str(ROOT/'local')]
from tests import groups, native_preboot, native_reference
from tests.native_ota import CODE, TEXT
from tools import full_ota as wire
from tools.build import build, native, release
from tools.build.versions import TARGET, PREBOOT, PREBOOT_NAME, NATIVE_NAME


class Downloads(unittest.TestCase):
    url = 'https://example.invalid/dependency'

    def setUp(self):
        self.open = self.enterContext(patch('urllib.request.urlopen'))
        self.sleep = self.enterContext(patch('time.sleep'))
        self.enterContext(redirect_stdout(StringIO()))

    def response(self, data, size):
        stream = BytesIO(data)
        stream.headers = {'Content-Length': str(size)}
        return stream

    def test_retry_replaces_partial_data(self):
        self.open.side_effect = [URLError(TimeoutError()), self.response(b'partial', 10),
                                 HTTPError(self.url, 503, 'unavailable', {}, None), self.response(b'ok', 2)]
        output = BytesIO()
        build.download(self.url, output)
        self.assertEqual(output.getvalue(), b'ok')
        self.assertEqual(self.sleep.call_count, 3)

    def test_retry_limit(self):
        self.open.side_effect = TimeoutError()
        with self.assertRaisesRegex(OSError, 'after 4 attempts'):
            build.download(self.url, BytesIO())
        self.assertEqual(self.open.call_count, 4)
        self.assertEqual(self.sleep.call_count, 3)

    def test_permanent_failure(self):
        self.open.side_effect = HTTPError(self.url, 404, 'missing', {}, None)
        with self.assertRaises(HTTPError):
            build.download(self.url, BytesIO())
        self.sleep.assert_not_called()

    def test_bad_digest_never_cached(self):
        from tools.diagnostics import fatfs
        self.open.return_value = self.response(b'wrong', 5)
        with tempfile.TemporaryDirectory(dir=ROOT/'tmp') as tmp, patch.object(fatfs, 'ROOT', Path(tmp)):
            with self.assertRaisesRegex(ValueError, 'SHA-256 mismatch'):
                fatfs.fetch('arc/ff16.zip')
            self.assertFalse((Path(tmp)/'tmp/ff16.zip').exists())
        self.open.assert_called_once()


class Publication(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        image = wire.native_image([(TEXT, CODE, len(CODE))], TEXT+1)
        cls.packet = wire.make(None, image, 0, TARGET)
        cls.crc = wire.validate(cls.packet)[2]

    def setUp(self):
        tmp = ROOT/'tmp'
        tmp.mkdir(exist_ok=True)
        self.out = Path(self.enterContext(tempfile.TemporaryDirectory(dir=tmp))).resolve()
        self.enterContext(patch.object(native, 'OUT', self.out))
        self.enterContext(redirect_stdout(StringIO()))
        self.deps = self.enterContext(patch.object(build, 'emulator_deps'))
        self.full = self.enterContext(patch.object(native_preboot, 'check', side_effect=self.candidate))
        self.accept = self.enterContext(patch.object(native_preboot, 'check_player', side_effect=self.player_candidate))
        self.args = SimpleNamespace(tests=None, player=True, native_install=False, native_base=None)
        self.player = self.out/'player'
        self.image = self.player/native.IMG
        self.marker = self.player/'checks.json'
        self.tested = self.out/'native-player'
        self.archive = native.archive_path(TARGET, self.crc)
        self.elf = b'ELF fixture'
        self.enterContext(patch.object(native, 'revision', return_value=dict(commit='fixture', dirty=False)))
        self.checks = dict(scope='test', stock_sha256=sha256(b'stock').hexdigest(),
                           preboot=dict(name=PREBOOT_NAME, version=PREBOOT, identity=77,
                                        img='loader.bin', elf='loader.elf', sha256=sha256(b'boot').hexdigest(),
                                        elf_sha256=sha256(b'ELF loader').hexdigest()),
                           application=dict(confirmed=True, name=NATIVE_NAME, version=TARGET, crc=self.crc,
                                            img='app.bin', elf='app.elf', sha256=sha256(self.packet).hexdigest(),
                                            elf_sha256=sha256(self.elf).hexdigest()))

    def player_candidate(self, folder, *, base_packet, groups):
        checks = dict(scope='test', application=self.checks['application'], mode='installed',
                      preboot=native_reference.LOADER, reference_sha256=native_reference.DIGEST)
        self.save_candidate(folder, base_packet, checks, [(native_reference.ELF.name, native_reference.ELF.read_bytes())])
        return self.packet

    def candidate(self, folder, *, base_packet):
        self.save_candidate(folder, base_packet, self.checks, [('loader.bin', b'boot'), ('loader.elf', b'ELF loader')])
        return b'stock', b'boot', self.packet

    def save_candidate(self, folder, base_packet, checks, loader_files):
        folder.mkdir(exist_ok=True)
        for name, data in [('app.bin', self.packet), ('app.elf', self.elf), *loader_files]:
            (folder/name).write_bytes(data)
        if base_packet is not None:
            delta = wire.exact_delta(base_packet, self.packet)
            (folder/'delta.bin').write_bytes(delta)
            checks['application']['exact_delta'] = dict(source_sha256=sha256(base_packet).hexdigest(),
                                                       sha256=sha256(delta).hexdigest())
        native.publish_report(folder, checks)

    def test_imports_without_research_tree(self):
        # A fresh interpreter must resolve imports from the export alone.
        for folder in ('emulator', 'tools', 'tests'):
            for path in (ROOT/folder).rglob('*.py'):
                target = self.out/path.relative_to(ROOT)
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(path, target)
        (self.out/'firmware').mkdir()
        shutil.copyfile(ROOT/'firmware/manifest.toml', self.out/'firmware/manifest.toml')
        subprocess.run([sys.executable, '-I', '-B', '-X', 'utf8', '-c', '''
import importlib, sys
from pathlib import Path
sys.path[:0] = [str(Path.cwd()), sys.argv[1]]
from tests import native_preboot, native_core, native_audio, fatfs, player_library
for source in Path('emulator').glob('*.py'):
    importlib.import_module('emulator.' + source.stem)
assert 'knowledge' not in sys.modules
''', str(ROOT/'local')], cwd=self.out, check=True)

    def test_group_selection(self):
        self.assertEqual(native.select(None), {'basic', 'boot'})
        self.assertEqual(native.select(['history', 'client']), {'basic', 'history', 'client'})
        self.assertEqual(native.select(['history', 'integration', 'boot']), {'basic', 'history', 'integration'})
        self.assertEqual(native.select(['full']), {'basic', 'integration', *native.TOPICS})
        self.assertIn('seek', native.select(['full']))
        self.assertEqual(native.select(['seek']), {'basic', 'seek'})

    def test_seek_inputs(self):
        for path in ('src/player/history.c', 'src/decoders/flac.h', 'src/audio/output.inc', 'README.md'):
            self.assertFalse(groups.affects_seek(path), path)
        for path in ('src/decoders/mp3.h', 'src/decoders/mp3/libmad/frame.c',
                     'src/decoders/aac/host_overlay.c', 'src/decoders/wma/lib/mdct.c',
                     'src/audio/software.inc', 'src/media/fat_stream.inc', 'src/media/music_file.h',
                     'tests/seek_pcm.py', 'tests/mp3_compare.py', 'tests/fixtures/mp3-seek.json',
                     'tests/fixtures/mp3-vbr.mp3', 'tests/fixtures/pulse.aac'):
            self.assertTrue(groups.affects_seek(path), path)

    def test_ci_selection(self):
        full = native.select(['full'])
        with patch.object(groups.os, 'environ', {'NATIVE_DIFF_BASE': 'a'*40}), patch.object(
                subprocess, 'check_output', return_value=b'src/player/history.c\0README.md\0') as diff:
            self.assertEqual(native.select(['ci']), full - {'seek'})
            self.assertIn('--no-renames', diff.call_args.args[0])
            self.assertIn('a'*40, diff.call_args.args[0])
            diff.return_value += b'src/decoders/mp3.h\0'
            self.assertEqual(native.select(['ci']), full)
            diff.side_effect = subprocess.CalledProcessError(128, 'git')
            self.assertEqual(native.select(['ci']), full)
        for base in ('', '0'*40, 'invalid'):
            with patch.object(groups.os, 'environ', {'NATIVE_DIFF_BASE': base}):
                self.assertEqual(native.select(['ci']), full)

    def test_local_checks_preserve_delivery(self):
        native.run(self.args)
        saved = self.marker.read_bytes()
        self.args.tests = ['history']
        native.run(self.args)
        self.assertEqual(self.accept.call_args.kwargs['groups'], {'basic', 'history'})
        self.assertNotEqual(self.accept.call_args.args[0], self.tested)
        self.assertEqual(self.marker.read_bytes(), saved)
        self.assertEqual(self.image.read_bytes(), self.packet)

    def test_missing_confirmation(self):
        del self.checks['application']['confirmed']
        with self.assertRaisesRegex(ValueError, 'GOOD'):
            native.run(self.args)
        self.assertFalse(self.marker.exists() or self.image.exists())

    def test_exact_input_and_archive(self):
        native.publish(self.image, self.packet)
        self.args.native_base = self.image
        native.run(self.args)
        self.assertEqual(self.accept.call_args.kwargs['base_packet'], self.packet)
        result = json.loads(self.marker.read_bytes())
        self.assertEqual(self.image.read_bytes(), self.packet)
        self.assertEqual((self.archive/native.IMG).read_bytes(), self.packet)
        self.assertEqual((self.player/result['application']['elf']).read_bytes(), self.elf)
        saved = self.player/result['tests']
        self.assertEqual(json.loads(saved.read_bytes())['git']['commit'], 'fixture')
        self.assertEqual(result['application']['sha256'], sha256(self.packet).hexdigest())
        self.assertEqual(len((saved.parent/'delta.bin').read_bytes()), 5120)
        native.run(self.args)
        self.assertEqual(json.loads(self.marker.read_bytes()), result)

    def test_player_keeps_separate_preboot_evidence(self):
        evidence = self.out/'native-preboot/checks.json'
        native.publish(evidence, b'previous full checks')
        with patch.object(build, 'load_stock', side_effect=AssertionError('unexpected image dependency')):
            native.run(self.args)
        self.full.assert_not_called()
        self.assertEqual(evidence.read_bytes(), b'previous full checks')
        saved = self.player/json.loads(self.marker.read_bytes())['tests']
        report = json.loads(saved.read_bytes())
        self.assertEqual(report['mode'], 'installed')
        self.assertNotIn('stock_sha256', report)
        self.assertNotIn('img', report['preboot'])
        self.assertEqual((saved.parent/report['preboot']['elf']).read_bytes(), native_reference.ELF.read_bytes())

    def test_player_rejects_changed_preboot(self):
        def changed(folder, *, base_packet, groups):
            packet = self.player_candidate(folder, base_packet=base_packet, groups=groups)
            (folder/native_reference.ELF.name).write_bytes(b'changed loader')
            return packet
        self.accept.side_effect = changed
        with self.assertRaisesRegex(ValueError, 'Preboot differs'):
            native.run(self.args)
        self.assertFalse(self.marker.exists() or self.image.exists())
        self.full.assert_not_called()

    def test_explicit_preboot_checks_do_not_publish_player(self):
        self.args.player = False
        native.run(self.args)
        self.accept.assert_not_called()
        self.full.assert_called_once_with(self.out/'native-preboot', base_packet=None)
        self.assertFalse(self.player.exists())

    def test_versions_and_crc_are_independent(self):
        native.run(self.args)
        other = TARGET % 9999 + 1
        slot = wire.reconstruct(None, self.packet)
        changed = wire.native_image([(TEXT, CODE + b'new!', len(CODE)+4)], TEXT+1)
        for version, data in [(other, slot), (TARGET, changed), (other, changed)]:
            packet = wire.make(None, data, 0, version)
            _, _, crc = wire.validate(packet)
            delta = wire.exact_delta(self.packet, packet)
            self.assertEqual(wire.reconstruct(slot, delta, base_version=TARGET), data)
            with self.assertRaisesRegex(ValueError, 'base version'):
                wire.reconstruct(slot, delta, base_version=other)
            with self.assertRaisesRegex(ValueError, 'base CRC'):
                wire.reconstruct(changed, delta, base_version=TARGET)
            if data == slot:
                self.assertEqual(len(delta), 5120)
                self.assertEqual(crc, self.crc)
            report = json.loads((self.tested/'checks.json').read_bytes())
            report['application'].update(version=version, name='fixture', crc=crc, sha256=sha256(packet).hexdigest())
            accepted = {p.name: p.read_bytes() for p in self.tested.iterdir()}
            native.publish_player(accepted, packet, report)
            self.assertEqual((native.archive_path(version, crc)/native.IMG).read_bytes(), packet)
            self.assertEqual((self.archive/native.IMG).read_bytes(), self.packet)

    def test_missing_input_or_failed_acceptance(self):
        for missing in (True, False):
            stale = [self.image, self.marker, self.tested/'checks.json', self.tested/'delta.bin']
            for path in stale:
                native.publish(path, b'old')
            self.args.native_base = self.out/'missing' if missing else None
            self.accept.side_effect = AssertionError('acceptance')
            with self.assertRaises(FileNotFoundError if missing else AssertionError):
                native.run(self.args)
            self.assertFalse(any(path.exists() for path in stale))

    def test_conflicting_archive(self):
        saved = self.archive/native.IMG
        native.publish(saved, b'other')
        with self.assertRaisesRegex(ValueError, 'Conflicting packet'):
            native.run(self.args)
        self.assertEqual(saved.read_bytes(), b'other')
        self.assertFalse(self.image.exists() or self.marker.exists())

    def test_candidate_changed(self):
        for key in ('sha256', 'elf_sha256'):
            with patch.dict(self.checks['application'], {key: 'invalid'}), self.assertRaises(ValueError):
                native.run(self.args)
            self.assertFalse(self.image.exists() or self.marker.exists())

    def test_publishes_only_verified_buffers(self):
        def changed():
            (self.tested/'app.elf').write_bytes(b'changed after verification')
            return source
        source = native.revision()
        with patch.object(native, 'revision') as revision:
            revision.side_effect = lambda: changed() if revision.call_count > 1 else source
            native.run(self.args)
        app = json.loads(self.marker.read_bytes())['application']
        self.assertEqual((self.player/app['elf']).read_bytes(), self.elf)

    def test_interrupted_archive_refresh(self):
        native.run(self.args)
        report = self.player/json.loads(self.marker.read_bytes())['tests']
        self.assertTrue(report.exists())
        self.elf += b' new paths'
        self.checks['application']['elf_sha256'] = sha256(self.elf).hexdigest()
        save = build.save_image

        def fail(path, data):
            if self.archive in path.parents and path.name == 'checks.json':
                raise OSError('disk full')
            save(path, data)

        with patch.object(build, 'save_image', fail), self.assertRaises(OSError):
            native.run(self.args)
        self.assertTrue(report.exists())
        self.assertEqual((report.parent/'app.elf').read_bytes(), b'ELF fixture')
        self.assertFalse(self.image.exists() or self.marker.exists())
        self.assertEqual((self.archive/native.IMG).read_bytes(), self.packet)

    def test_final_marker_failure(self):
        save = build.save_image
        def fail(path, data):
            if path == self.marker:
                raise OSError('disk full')
            save(path, data)
        with patch.object(build, 'save_image', fail), self.assertRaises(OSError):
            native.run(self.args)
        self.assertFalse(self.image.exists() or self.marker.exists())

    def test_install_outputs(self):
        self.args.player, self.args.native_install = False, True
        paths = native.install_paths()
        root = self.out/'native-install'
        with patch.object(build, 'validate_image', side_effect=[f'HM901R OTA {PREBOOT:04d}', 'Stock']):
            native.run(self.args)
        self.assertEqual([p.read_bytes() for p in paths], [b'stock', b'boot', self.packet])
        self.assertEqual(json.loads((root/'tests.json').read_bytes())['application']['crc'], self.crc)
        self.deps.side_effect = OSError('toolchain unavailable')
        with self.assertRaises(OSError):
            native.run(self.args)
        self.assertFalse(any(p.exists() for p in [*paths, root/'tests.json', root/'checks.json']))

    def test_native_sources(self):
        from tools.diagnostics import fatfs

        required = ('LICENSE', 'LICENSES/decoders.md', 'LICENSES/Zig-MIT.txt',
                    'LICENSES/LGPL-2.0.txt', 'LICENSES/LGPL-2.1.txt',
                    'src/decoders/ogg/tremor/COPYING', 'src/decoders/alac/libalac/alac.c',
                    'src/decoders/mp3/libmad/COPYING', 'src/decoders/mp3/libmad/COPYRIGHT',
                    'src/decoders/mp3/libmad/CREDITS', 'src/decoders/mp3/libmad/README.rockbox',
                    'src/decoders/aac/libfaad/COPYING', 'src/decoders/aac/libfaad/README.rockbox')
        names = required + ('build.cmd', 'tools/build/native.py', 'tools/python.cmd',
                            'journal.cmd', 'battery.cmd', 'src/decoders/ape/libdemac/entropy.c',
                            'src/decoders/wma/libwma/wmadeci.c', 'src/decoders/aac/libfaad/decoder.c',
                            'src/decoders/mp3/libmad/layer3.c')
        paths = [ROOT/name for name in names]
        paths.extend([ROOT/'knowledge/private.md', ROOT/'firmware/stock.img', ROOT/'out/private.log'])
        parts = ('ff.c', 'ff.h', 'diskio.h', 'ffunicode.c', 'ffconf.h')
        entries = {'source/'+part: part.encode() for part in parts}
        entries['unrelated.txt'] = b'not input'
        inputs = {'ff16.zip': release.make_zip(entries), 'ff16p1.diff': b'patch'}
        for name, data in inputs.items():
            (self.out/name).write_bytes(data)
        pins = {k: sha256(v).hexdigest() for k, v in inputs.items()}
        with patch.object(fatfs, 'INPUTS', pins):
            files = release.native_sources(ROOT, paths, self.out)
            self.assertCountEqual(files, [*names, *('FatFs/'+p for p in parts), 'FatFs/ff16p1.diff'])
            for name in names:
                self.assertEqual(files[name], (ROOT/name).read_bytes())
            for name in required:
                with self.subTest(missing=name), self.assertRaisesRegex(ValueError, 'Missing license'):
                    release.native_sources(ROOT, [p for p in paths if p != ROOT/name], self.out)
            (self.out/'ff16p1.diff').write_bytes(b'changed')
            with self.assertRaisesRegex(ValueError, 'Unexpected FatFs input'):
                release.native_sources(ROOT, paths, self.out)

    def test_source_package_requires_matching_revision(self):
        path = self.out/'out/player'
        path.mkdir(parents=True)
        (path/'checks.json').write_bytes(release.encoded(dict(git=dict(commit='old', dirty=False))))
        with patch.object(release, 'ROOT', self.out), \
                patch.object(release, 'resolve', return_value=('new', None)):
            with self.assertRaisesRegex(ValueError, 'Player checks'):
                release.publish_sources()

    def release_fixture(self):
        self.args.player, self.args.native_install = False, True
        self.args.native_base = self.out/'prior.img'
        self.args.native_base.write_bytes(self.packet)
        with patch.object(native, 'OUT', self.out/'out'), \
                patch.object(build, 'validate_image', side_effect=[f'HM901R OTA {PREBOOT:04d}', 'Stock']):
            native.OUT.mkdir()
            native.run(self.args)
        self.sources = {'LICENSES/decoders.md': b'notices', 'build.cmd': b'build'}
        return 'a'*40, f'native-{NATIVE_NAME}-beta1'

    def test_release(self):
        commit, tag = self.release_fixture()
        release.package(self.out, commit, tag, self.sources)
        folder = self.out/'releases'
        path = folder/f'HM901R-Native-{NATIVE_NAME}-Beta1.zip'
        data = path.read_bytes()
        with ZipFile(path) as archive:
            images = {f'1-Preboot/{native.IMG}': b'boot', f'2-Native/{native.IMG}': self.packet,
                      f'Stock/{native.IMG}': b'stock'}
            sources = {'source/'+name: data for name, data in self.sources.items()}
            self.assertCountEqual(archive.namelist(), [*images, *sources, 'README.md', 'manifest.json', 'SHA256SUMS.txt'])
            for name, expected in sources.items():
                self.assertEqual(archive.read(name), expected)
            manifest = json.loads(archive.read('manifest.json'))
            self.assertEqual(manifest['git'], dict(commit=commit, tag=tag, dirty=False))
            self.assertEqual(manifest['images']['application']['crc32'], f'{self.crc:08X}')
            for name, image in images.items():
                self.assertEqual(archive.read(name), image)
            for line in archive.read('SHA256SUMS.txt').decode().splitlines():
                digest, name = line.split('  ')
                self.assertEqual(digest, sha256(archive.read(name)).hexdigest())
        report, = folder.rglob('checks.json')
        checks = json.loads(report.read_bytes())
        self.assertEqual(checks['archive']['sha256'], sha256(data).hexdigest())
        self.assertEqual((report.parent/checks['application']['elf']).read_bytes(), self.elf)
        self.assertEqual((report.parent/'delta.bin').read_bytes(),
                         (self.out/'out/native-preboot/delta.bin').read_bytes())
        # A different acceptance run may have different private evidence.
        # Neither the exact base nor debug paths affect the distributable.
        tests = self.out/'out/native-install/tests.json'
        other = json.loads(tests.read_bytes())
        del other['application']['exact_delta']
        tests.write_bytes(release.encoded(other))
        release.package(self.out, commit, tag, self.sources)
        self.assertEqual(path.read_bytes(), data)
        self.assertEqual(len(list(folder.rglob('checks.json'))), 2)
        with self.assertRaisesRegex(ValueError, 'Conflicting'):
            release.package(self.out, 'b'*40, tag, self.sources)
        self.assertEqual(path.read_bytes(), data)

    def test_release_requires_accepted_bytes(self):
        commit, tag = self.release_fixture()
        for path in [*self.out.glob('out/native-install/*/*.IMG'), *self.out.glob('out/native-install/*.elf'),
                     self.out/'out/native-preboot/delta.bin']:
            with self.subTest(path=path):
                original = path.read_bytes()
                path.write_bytes(b'changed')
                with self.assertRaisesRegex(ValueError, 'Unverified'):
                    release.package(self.out, commit, tag, self.sources)
                self.assertFalse((self.out/'releases').exists())
                path.write_bytes(original)
        tests = self.out/'out/native-install/tests.json'
        changed = json.loads(tests.read_bytes())
        changed['application']['crc'] ^= 1
        tests.write_bytes(release.encoded(changed))
        with self.assertRaisesRegex(ValueError, 'Installation report'):
            release.package(self.out, commit, tag, self.sources)

    def test_release_checks_snapshot_after_build(self):
        source = self.out/'file.c'
        source.write_bytes(b'code')
        blobs = {source: sha256(b'blob 4\0code').hexdigest()}
        release.verify_sources(blobs)
        with patch.object(release, 'resolve', return_value=('a'*40, None)), \
                patch.object(release, 'export', return_value=blobs), \
                patch.object(release, 'build_snapshot', side_effect=lambda *_: source.write_bytes(b'edit')), \
                patch.object(release, 'package') as publish:
            with self.assertRaisesRegex(ValueError, 'Source differs'):
                release.run('HEAD', None)
            publish.assert_not_called()

    def test_all_card_packages_follow_the_current_build(self):
        from tools.build import packages
        for revision in (1, 2):
            folder = self.out/str(revision)
            images = dict(native=self.packet, preboot=bytes([revision])*24580,
                          installer=bytes([revision])*1048580)
            assets = packages.write_archives(folder, self.packet, images['preboot'], images['installer'], self.crc)
            self.assertEqual(set(assets), set(images))
            for kind, data in images.items():
                path = folder/'assets'/packages.NAMES[kind]
                self.assertEqual(folder/assets[kind]['path'], path)
                self.assertEqual(sha256(path.read_bytes()).hexdigest(), assets[kind]['zip_sha256'])
                with ZipFile(path) as archive:
                    self.assertEqual(archive.namelist(), [native.IMG])
                    self.assertEqual(archive.read(native.IMG), data)

    def test_card_archives(self):
        from tools.build.packages import verify_zip
        image = bytes(1048580)
        verify_zip('installer', release.make_zip({native.IMG: image}), image)
        for wrong in (image[:-1], image+b'!'):
            with self.assertRaisesRegex(ValueError, 'length'):
                verify_zip('installer', release.make_zip({native.IMG: wrong}), wrong)
        for files in ({'folder/'+native.IMG: image}, {native.IMG: image, 'extra': b''},
                      {native.IMG: b'!'+image[1:]}, {'installer.zip': release.make_zip({native.IMG: image})}):
            with self.assertRaises(ValueError):
                verify_zip('installer', release.make_zip(files), image)

    def test_package_failure_retires_pointer(self):
        from tools.build import packages
        pointer = self.out/'out/packages/current.json'
        pointer.parent.mkdir(parents=True, exist_ok=True)
        pointer.write_bytes(b'old')
        with patch.object(packages, 'ROOT', self.out), patch.object(native, 'run', side_effect=ValueError):
            with self.assertRaises(ValueError):
                packages.main()
        self.assertFalse(pointer.exists())

    def test_release_names(self):
        self.assertEqual(release.release_name('a'*40, None, '2.0'), 'HM901R-Native-2.0-aaaaaaaaaaaa')
        self.assertEqual(release.release_name('a'*40, 'native-2.0-rc3', '2.0'), 'HM901R-Native-2.0-RC3')
        with self.assertRaisesRegex(ValueError, 'Tag version'):
            release.release_name('a'*40, 'native-1.0', '2.0')


if __name__ == '__main__':
    unittest.main()
