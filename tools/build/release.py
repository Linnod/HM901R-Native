"""Build a committed source tree and package the three tested card images."""
from hashlib import sha1, sha256
from io import BytesIO
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

if __name__ == '__main__':
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from tools.build import native

ROOT = native.ROOT
IMG = native.IMG


def git(*args):
    return subprocess.check_output(['git', '--no-replace-objects', *args], cwd=ROOT)


def resolve(revision):
    if not revision.strip():
        raise ValueError('Specify a Git revision')
    try:
        commit = git('rev-parse', '--verify', '--quiet', '--end-of-options', revision+'^{commit}').decode().strip()
    except subprocess.CalledProcessError as error:
        raise ValueError(f'Cannot resolve Git commit {revision!r}') from error
    tag = revision.removeprefix('refs/tags/')
    tags = git('tag', '--points-at', commit).decode('utf8').splitlines()
    return commit, tag if tag in tags else None


def export(commit, root):
    # Avoid checkout filters (notably core.autocrlf on Windows). Check that
    # archive attributes did not remove or substitute any committed file.
    raw = git('-c', 'core.autocrlf=false', 'archive', '--format=zip', commit)
    with ZipFile(BytesIO(raw)) as archive:
        archive.extractall(root)
    blobs = {}
    for row in git('ls-tree', '-rz', commit).rstrip(b'\0').split(b'\0'):
        fields, name = row.split(b'\t', 1)
        mode, kind, oid = fields.split()
        if kind != b'blob' or mode not in (b'100644', b'100755'):
            raise ValueError(f'Unsupported Git entry {name!r}')
        blobs[root/name.decode('utf8')] = oid.decode()
    verify_sources(blobs)
    return blobs


def verify_sources(blobs):
    for path, oid in blobs.items():
        data = path.read_bytes()
        digest = sha1 if len(oid) == 40 else sha256
        if digest(b'blob %d\0' % len(data) + data).hexdigest() != oid:
            raise ValueError(f'Source differs from Git: {path}')


def build_snapshot(root, base):
    builder = root/'tools/build/native.py'
    if not builder.is_file():
        raise ValueError('Revision has no Native builder')
    shutil.copyfile(ROOT/'firmware/stock.img', root/'firmware/stock.img')
    # Reuse installed tools. The exported builder fetches missing dependencies
    # using its own pins and verifies the cached FatFs inputs.
    for name in ('ziglang', 'capstone', 'unicorn', 'elftools'):
        src = ROOT/'local'/name
        if src.is_dir():
            shutil.copytree(src, root/'local'/name, ignore=shutil.ignore_patterns('__pycache__'))
    (root/'tmp').mkdir(exist_ok=True)
    for name in ('ff16.zip', 'ff16p1.diff', 'ff16p2.diff'):
        src = ROOT/'tmp'/name
        if src.is_file():
            shutil.copyfile(src, root/'tmp'/name)
    cmd = [sys.executable, '-B', '-I', '-u', '-X', 'utf8', builder, '--native-install']
    if base is not None:
        cmd.extend(['--native-base', base])
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(root.parent))
    subprocess.run(cmd, cwd=root, env=env, check=True)


def encoded(value):
    return (json.dumps(value, indent=2)+'\n').encode()


def release_name(commit, tag, version):
    suffix = '-'+commit[:12]
    if tag:
        match = re.fullmatch(r'native-(\d+(?:\.\d+)*)(?:-(beta|rc)(\d+))?', tag)
        if match:
            if match[1] != version:
                raise ValueError('Tag version differs from tested Native version')
            suffix = '' if not match[2] else '-' + {'beta': 'Beta', 'rc': 'RC'}[match[2]] + match[3]
    return f'HM901R-Native-{version}{suffix}'


def make_zip(files):
    # Keep timestamps, entry order and file permissions independent of the host.
    stream = BytesIO()
    with ZipFile(stream, 'w') as archive:
        for path, data in sorted(files.items()):
            entry = ZipInfo(path)
            entry.create_system = 3
            entry.external_attr = 0o100644 << 16
            archive.writestr(entry, data, compress_type=ZIP_DEFLATED)
    with ZipFile(stream) as archive:
        for path, data in files.items():
            if archive.read(path) != data:
                raise ValueError(f'ZIP verification failed for {path}')
    return stream.getvalue()


def native_sources(root, blobs, cache):
    """Select build inputs from a verified Git export, even after an installation build."""
    from tools.diagnostics.fatfs import INPUTS

    files = {}
    for path in blobs:
        name = path.relative_to(root).as_posix()
        if (name.startswith(('src/', 'tools/', 'tests/', 'emulator/', 'LICENSES/'))
                or name in ('README.md', 'INSTALL.md', 'BUILDING.md', 'LICENSE', 'build.cmd', 'battery.cmd', 'journal.cmd',
                            'firmware/manifest.toml', '.github/workflows/native.yml')):
            files[name] = path.read_bytes()
    for name in ('LICENSE', 'LICENSES/decoders.md', 'LICENSES/Zig-MIT.txt',
                 'LICENSES/LGPL-2.0.txt', 'LICENSES/LGPL-2.1.txt',
                 'src/decoders/mp3/libmad/COPYING', 'src/decoders/mp3/libmad/COPYRIGHT',
                 'src/decoders/mp3/libmad/CREDITS', 'src/decoders/mp3/libmad/README.rockbox',
                 'src/decoders/aac/libfaad/COPYING', 'src/decoders/aac/libfaad/README.rockbox',
                 'src/decoders/ogg/tremor/COPYING', 'src/decoders/alac/libalac/alac.c'):
        if not files.get(name):
            raise ValueError(f'Missing license, notice or source: {name}')

    # Include the upstream source files and patches used by the build. Do not
    # distribute the unrelated files in the download or anything else from tmp.
    for relative, expected in INPUTS.items():
        name = Path(relative).name
        data = (cache/name).read_bytes()
        if sha256(data).hexdigest() != expected:
            raise ValueError(f'Unexpected FatFs input: {name}')
        if name.endswith('.zip'):
            with ZipFile(BytesIO(data)) as archive:
                for part in ('ff.c', 'ff.h', 'diskio.h', 'ffunicode.c', 'ffconf.h'):
                    files['FatFs/'+part] = archive.read('source/'+part)
        else:
            files['FatFs/'+name] = data
    return files


def publish_sources():
    """Publish a source companion for the clean revision accepted by --player."""
    player = ROOT/'out/player'
    report = json.loads((player/'checks.json').read_bytes())
    commit, _ = resolve('HEAD')
    if report['git'] != dict(commit=commit, dirty=False):
        raise ValueError('Player checks do not match the clean source revision')
    with tempfile.TemporaryDirectory(dir=ROOT/'tmp') as tmp:
        root = Path(tmp)
        blobs = export(commit, root)
        sources = native_sources(root, blobs, ROOT/'tmp')
        native.publish(player/f'native-source-{commit}.zip', make_zip(sources))


def package(root, commit, tag, sources):
    install = root/'out/native-install'
    checks = json.loads((install/'checks.json').read_bytes())
    report = json.loads((install/'tests.json').read_bytes())
    app, loader = report['application'], report['preboot']
    if ((checks['application'], checks['version'], checks['target_crc32']) !=
            (app['name'], app['version'], app['crc']) or
            (checks['preboot'], checks['preboot_version'], checks['identity']) !=
            (loader['name'], loader['version'], loader['identity'])):
        raise ValueError('Installation report differs from the accepted build')
    name = release_name(commit, tag, app['name'])
    source = dict(commit=commit, tag=tag, dirty=False)
    manifest = dict(release=name, git=source, images={})
    files, evidence = {}, {}
    for role, folder, item in [('preboot', '1-Preboot', loader), ('application', '2-Native', app),
                               ('stock', 'Stock', None)]:
        src = item['img'] if item else 'Stock/'+IMG
        data = (install/src).read_bytes()
        digest = sha256(data).hexdigest()
        if (checks['files'][src] != dict(size_bytes=len(data), sha256=digest)
                or digest != (item['sha256'] if item else report['stock_sha256'])):
            raise ValueError(f'Unverified release image: {src}')
        dest = folder+'/'+IMG
        files[dest] = data
        info = manifest['images'][role] = dict(path=dest, **checks['files'][src])
        if item:
            item['img'] = dest
            elf = (install/item['elf']).read_bytes()
            if sha256(elf).hexdigest() != item['elf_sha256']:
                raise ValueError(f'Unverified {role} ELF')
            evidence[item['elf']] = elf
            info.update(name=item['name'], version=item['version'])
        else:
            info['name'] = checks['stock']
        crc = app['crc'] if role == 'application' else int.from_bytes(data[-4:], 'little')
        info['crc32'] = f'{crc:08X}'
    manifest['images']['preboot']['identity'] = f"{loader['identity']:08X}"
    if 'exact_delta' in app:
        delta = (root/'out/native-preboot/delta.bin').read_bytes()
        if sha256(delta).hexdigest() != app['exact_delta']['sha256']:
            raise ValueError('Unverified delta')
        evidence['delta.bin'] = delta
    report['git'] = source
    files.update({'source/'+name: data for name, data in sources.items()})
    files['manifest.json'] = encoded(manifest)
    files['README.md'] = instructions(name, app).encode()
    files['SHA256SUMS.txt'] = ''.join(f'{sha256(data).hexdigest()}  {path}\n'
                                     for path, data in sorted(files.items())).encode()
    archive = make_zip(files)
    archive_hash = sha256(archive).hexdigest()
    report['archive'] = dict(file=name+'.zip', sha256=archive_hash, size_bytes=len(archive))
    evidence['checks.json'] = encoded(report)
    releases = native.OUT/'releases'
    target = releases/(name+'.zip')
    if target.exists() and (target.is_symlink() or target.read_bytes() != archive):
        raise ValueError(f'Conflicting release archive: {target}')
    saved = releases/commit[:12]/sha256(evidence['checks.json']).hexdigest()[:16]
    for path, data in {**files, **evidence}.items():
        native.save_once(saved/path, data)
    native.save_once(target, archive)
    print('Evidence:', saved/'checks.json')
    print('Release:', target)
    print('SHA-256:', archive_hash)


def run(revision, base):
    commit, tag = resolve(revision)
    if base is not None:
        base = base.resolve(strict=True)
    print(f'Release {revision} at {commit}')
    tmp = ROOT/'tmp'
    tmp.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='release-', dir=tmp) as directory:
        root = Path(directory)
        blobs = export(commit, root)
        build_snapshot(root, base)
        verify_sources(blobs)
        package(root, commit, tag, native_sources(root, blobs, root/'tmp'))


def instructions(name, app):
    return f"""# {name}

For the HiFiMAN HM901R only. Back up the player and card, charge the player
and keep power stable. Disconnect headphones until you have checked volume.
Extract the ZIP and verify SHA-256 against SHA256SUMS.txt. The manifest lists
the Native slot CRC and the trailing Rockchip CRCs of Preboot and Stock.
The [Native application sources](source/README.md) include [decoder notices](source/LICENSES/decoders.md).
Keep the sources with the package. Only the IMG files go on the card.

Copy only one HM901RFW.IMG at a time to the root of a writable FAT32 card.
Safely eject both volumes after a USB transfer. Keep the card inserted and
allow each update to finish. Stop on rapid red flashes or a remaining IMG.

## First installation from Stock

1. Install 1-Preboot/HM901RFW.IMG first. If Stock powers off before Preboot
   starts, power on again with the same card. Wait for two seconds of green,
   lights off and power release. Verify that the installer was removed.
2. With the player off, copy 2-Native/HM901RFW.IMG. Release POWER and press
   again. Let the trial finish. Verify slot A and the checks below.

## Updating an installed Native system (Preboot ABI 2)

Use only 2-Native/HM901RFW.IMG. Check that the installation ID stays the same.
Keep the previous working full application for card recovery.

## After either installation

Verify IMG removal, GOOD, version {app['version']} and CRC {app['crc']:08X} in the controller.
Restart without an update and verify again. Rebuild the library on first use
or when switching to LIB2. This clears the queue and saved playback position.

## Returning to Stock

**Stock recovery destroys Native state.** Back up first. Use only
Stock/HM901RFW.IMG. Wait for Stock to start, check that the IMG is gone
and verify a clean restart. If the file remains, remove it with power off.
"""


if __name__ == '__main__':
    publish_sources()
