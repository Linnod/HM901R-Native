"""Build and verify the three card archives for Actions and the rolling release."""
import argparse
from hashlib import sha256
from io import BytesIO
import json
import os
from pathlib import Path
import re
import sys
import tempfile
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT), str(ROOT/'local')]
from tools.build import compact, native, release
from tools.build.versions import PREBOOT_NAME, NATIVE_NAME, PREBOOT, TARGET
from tools import full_ota as wire

NAMES = dict(native=f'Native-{NATIVE_NAME}.zip', preboot=f'Preboot-{PREBOOT_NAME}.zip',
             installer=f'Installer-{PREBOOT_NAME}-{NATIVE_NAME}.zip')


def digest(data):
    return sha256(data).hexdigest()


def verify_zip(kind, data, expected):
    with ZipFile(BytesIO(data)) as archive:
        if archive.namelist() != [native.IMG]:
            raise ValueError('Expected exactly one root card file')
        image = archive.read(native.IMG)
    if kind == 'installer' and len(image) != 1048580:
        raise ValueError('Wrong Stock envelope length')
    if kind == 'preboot' and len(image) != 24580:
        raise ValueError('Wrong compact update length')
    if image != expected:
        raise ValueError('ZIP does not match the accepted image')


def write_archives(folder, packet, short, installer, native_crc):
    assets = {}
    for kind, data in dict(native=packet, preboot=short, installer=installer).items():
        name = NAMES[kind]
        if not re.fullmatch(r'[A-Za-z]+-[0-9.]+(?:-[0-9.]+)?\.zip', name):
            raise ValueError('Invalid component version')
        path = folder/'assets'/name
        native.publish(path, release.make_zip({native.IMG: data}))
        archive = path.read_bytes()
        verify_zip(kind, archive, data)
        assets[kind] = dict(file=name, path=path.relative_to(folder).as_posix(),
                            sha256=digest(data), zip_sha256=digest(archive),
                            size=len(data), crc=f'{int.from_bytes(data[-4:], "little"):08X}'
                            if kind != 'native' else f'{native_crc:08X}')
    return assets


def package(folder, source):
    from tests import compact as tests
    player = ROOT/'out/player'
    report = json.loads((player/'checks.json').read_bytes())
    proof = player/report['tests']
    raw = proof.read_bytes()
    checks = json.loads(raw)
    app = checks['application']
    packet = (player/native.IMG).read_bytes()
    elf = (proof.parent/app['elf']).read_bytes()
    if (source != report['git'] or source != checks['git'] or digest(raw) != proof.parent.name
            or checks['mode'] != 'installed' or 'integration' not in checks['groups']
            or app.get('confirmed') is not True or app['name'] != NATIVE_NAME or app['version'] != TARGET
            or digest(packet) != app['sha256'] or digest(elf) != app['elf_sha256']
            or wire.validate(packet) != (0, TARGET, app['crc'])):
        raise ValueError('Stale or incomplete Native evidence')
    loader = compact.compile_loader()
    binary = loader.stream.getvalue()
    short = compact.image(loader)
    installer = compact.image(loader, packet)
    if len(installer) != 1048580 or installer[0x6000:0x6000+len(packet)] != packet:
        raise ValueError('Installer must contain the entire accepted packet in 1 MiB plus CRC')
    results = tests.check(loader, short, installer, packet, elf)
    assets = write_archives(folder, packet, short, installer, app['crc'])
    native.publish(folder/'compact.elf', binary)
    native.publish_report(folder, dict(git=source, native=TARGET, preboot=PREBOOT, images=assets,
                          elf_sha256=digest(binary), tests=results,
                          spare=0x100000-0x6000-len(packet), native_evidence=report['tests']))
    return assets


def main():
    if not __debug__:
        raise ValueError('Acceptance requires assertions')
    base = ROOT/'out/packages'
    native.invalidate(base/'current.json')
    source = native.revision()
    ci = os.environ.get('GITHUB_ACTIONS') == 'true'
    if ci and (not source['commit'] or source != dict(commit=os.environ['GITHUB_SHA'], dirty=False)):
        raise ValueError('CI requires the clean event revision')
    # Never reuse a previous manifest or a previous run directory.
    base.mkdir(parents=True, exist_ok=True)
    native.run(argparse.Namespace(player=True, native_base=None, tests=['ci']))
    folder = Path(tempfile.mkdtemp(prefix='run-', dir=base))
    assets = package(folder, source)
    if native.revision() != source:
        raise ValueError('Source changed during packaging')
    relative = folder.relative_to(ROOT).as_posix()
    native.publish(base/'current.json', release.encoded(dict(path=relative, git=source)))
    print(relative, assets)
    if ci:
        with open(os.environ['GITHUB_STEP_SUMMARY'], 'a', encoding='utf8') as summary:
            print(f"Card packages for commit `{source['commit']}`\n", file=summary)
            for asset in assets.values():
                print(f"- `{asset['file']}` â€” ZIP SHA-256 `{asset['zip_sha256']}`", file=summary)
            print(file=summary)
        with open(os.environ['GITHUB_OUTPUT'], 'a', encoding='utf8') as output:
            print('folder='+relative, file=output)
            for key, asset in assets.items():
                print(key+'='+asset['file'], file=output)
                print(key+'_path='+relative+'/'+asset['path'], file=output)
                print(key+'_sha='+asset['zip_sha256'], file=output)


if __name__ == '__main__':
    main()
