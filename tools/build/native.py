"""Build Native, run PC acceptance and publish the exact tested bytes."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT), str(ROOT/'local')]
from tools.build import build
from tests.groups import select, TOPICS
from tools.build.versions import PREBOOT, PREBOOT_NAME, TARGET, NATIVE_NAME

OUT = ROOT/'out'
IMG = 'HM901RFW.IMG'


def publish(path, data):
    build.save_image(path, data)
    if path.read_bytes() != data:
        raise ValueError(f'Published bytes differ from the tested candidate at {path}')


def publish_report(root, report):
    publish(root/'checks.json', (json.dumps(report, indent=2)+'\n').encode())


def invalidate(path):
    if path.resolve() != path:
        raise ValueError(f'Output path is redirected to {path}')
    path.unlink(missing_ok=True)


def revision():
    """Report source provenance without requiring a Git checkout for a source export."""
    def git(*args):
        return subprocess.check_output(['git', *args], cwd=ROOT, stderr=subprocess.DEVNULL,
                                       encoding='utf8').strip()
    try:
        if Path(git('rev-parse', '--show-toplevel')).resolve() == ROOT:
            return dict(commit=git('rev-parse', 'HEAD'), dirty=bool(git('status', '--porcelain')))
    except (OSError, subprocess.CalledProcessError):
        pass
    return dict(commit=None, dirty=None)


def install_paths():
    root = OUT/'native-install'
    return [root/folder/IMG for folder in ('Stock', f'Preboot-{PREBOOT_NAME}', f'Native-{NATIVE_NAME}')]


def publish_install(stock, installer, packet, checks, accepted):
    """Keep the three consecutive FAT32 deliveries separate."""
    root = OUT/'native-install'
    files = {}
    if build.validate_image(installer) != f'HM901R OTA {PREBOOT:04d}':
        raise ValueError('Preboot machine label differs from the configured version')
    for path, data in zip(install_paths(), (stock, installer, packet), strict=True):
        publish(path, data)
        name = path.relative_to(root).as_posix()
        files[name] = dict(size_bytes=len(data), sha256=sha256(data).hexdigest())
        print(root/name, len(data), files[name]['sha256'])
    for item in (checks['application'], checks['preboot']):
        publish(root/item['elf'], accepted[item['elf']])
    published = dict(checks, application=dict(checks['application'], img=f'Native-{NATIVE_NAME}/{IMG}'),
                     preboot=dict(checks['preboot'], img=f'Preboot-{PREBOOT_NAME}/{IMG}'))
    publish(root/'tests.json', (json.dumps(published, indent=2)+'\n').encode())
    publish_report(root, dict(scope=checks['scope'], git=checks['git'], tests='tests.json',
                              stock=build.validate_image(stock), preboot=PREBOOT_NAME, preboot_version=PREBOOT,
                              identity=checks['preboot']['identity'], application=NATIVE_NAME,
                              version=TARGET, target_crc32=checks['application']['crc'], files=files))


def save_once(path, data):
    if path.exists():
        if path.is_symlink() or path.read_bytes() != data:
            raise ValueError(f'Conflicting packet or evidence at {path}')
    else:
        publish(path, data)


def archive_path(version, crc):
    return OUT/'player'/f'Native-{version}-{crc:08X}'


def publish_player(accepted, packet, checks):
    root = OUT/'player'
    app = checks['application']
    archive = archive_path(app['version'], app['crc'])
    save_once(archive/IMG, packet)
    # Different debug paths, commits or exact bases must not displace earlier evidence.
    record = dict(checks, application=dict(app, img=IMG))
    timings = record.pop('seconds', {})
    seek_seconds = record.pop('seek_seconds', None)
    loader = record['preboot']
    evidence = (json.dumps(record, indent=2)+'\n').encode()
    saved = archive/sha256(evidence).hexdigest()
    save_once(saved/IMG, packet)
    for name in (app['elf'], loader['elf']):
        save_once(saved/name, accepted[name])
    if 'exact_delta' in app:
        save_once(saved/'delta.bin', accepted['delta.bin'])
    save_once(saved/'checks.json', evidence)
    relative = saved.relative_to(root)
    report = dict(git=checks['git'], api_version=1, tests=(relative/'checks.json').as_posix(),
                  application=dict(name=app['name'], version=app['version'], crc=app['crc'], img=IMG,
                                   sha256=app['sha256'], elf_sha256=app['elf_sha256'],
                                   elf=(relative/app['elf']).as_posix(), packet_bytes=len(packet)))
    report['seconds'] = timings
    if seek_seconds is not None:
        report['seek_seconds'] = seek_seconds
    publish(root/IMG, packet)
    publish_report(root, report)
    print(root/IMG, report)


def run(args):
    groups = select(args.tests) if args.player else None
    publish_img = args.player and bool(groups & {'boot', 'integration'})
    tested = OUT/'native-preboot'
    if args.player:
        tested = OUT/('native-player' if publish_img else 'check-player')
    outputs = []
    if publish_img:
        outputs = [OUT/'player/checks.json', OUT/'player'/IMG]
    elif args.native_install:
        outputs = [OUT/'native-install/checks.json', OUT/'native-install/tests.json', *install_paths()]

    # A previous current output may be the explicitly requested base.
    try:
        base = args.native_base.read_bytes() if args.native_base else None
    finally:
        for path in [*outputs, tested/'checks.json', tested/'delta.bin']:
            invalidate(path)
    try:
        from tools import full_ota as wire
        source = revision()
        build.emulator_deps()
        from tests import native_preboot
        if args.player:
            packet = native_preboot.check_player(tested, base_packet=base, groups=groups)
        else:
            stock, installer, packet = native_preboot.check(tested, base_packet=base)
        previous, version, checksum = wire.validate(packet)
        if previous or version != TARGET or wire.image_format(wire.reconstruct(None, packet)) != wire.NATIVE:
            raise ValueError('Expected an independent Native application')
        checks = json.loads((tested/'checks.json').read_bytes())
        app = checks['application']
        if app['crc'] != checksum:
            raise ValueError('Application CRC differs from the accepted result')
        # Keep the actual verified buffers. Reopening shared intermediate
        # files after verification could publish bytes from a different run.
        accepted = {}
        components = [(app, packet, TARGET, NATIVE_NAME)]
        loader = checks['preboot']
        if args.player:
            from tests import native_reference
            if checks['mode'] != 'installed' or checks['reference_sha256'] != native_reference.DIGEST:
                raise ValueError('Wrong Native acceptance reference')
            raw = (tested/native_reference.ELF.name).read_bytes()
            native_reference.verify_loader(loader, raw)
            accepted[loader['elf']] = raw
        else:
            if checks['stock_sha256'] != sha256(stock).hexdigest():
                raise ValueError('Stock differs from the accepted result')
            components.append((loader, installer, PREBOOT, PREBOOT_NAME))
        for component, data, number, name in components:
            accepted[component['img']] = data
            raw = accepted[component['elf']] = (tested/component['elf']).read_bytes()
            if (component['sha256'] != sha256(data).hexdigest() or (tested/component['img']).read_bytes() != data
                    or component['version'] != number or component['name'] != name
                    or component['elf_sha256'] != sha256(raw).hexdigest()):
                raise ValueError('Version, image or ELF changed since acceptance')
        if base is not None:
            info = app['exact_delta']
            delta = accepted['delta.bin'] = (tested/'delta.bin').read_bytes()
            if (info['source_sha256'] != sha256(base).hexdigest() or info['sha256'] != sha256(delta).hexdigest()
                    or delta != wire.exact_delta(base, packet)):
                raise ValueError('Delta differs from this exact base and target')
        if source != revision():
            raise ValueError('Source revision changed during acceptance')
        checks['git'] = source
        publish_report(tested, checks)
        if publish_img:
            if app.get('confirmed') is not True:
                raise ValueError('Missing GOOD confirmation')
            publish_player(accepted, packet, checks)
        elif args.native_install:
            publish_install(stock, installer, packet, checks, accepted)
    except BaseException:
        for path in [*outputs, tested/'checks.json']:
            invalidate(path)
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--player', action='store_true', help='Test on installed Preboot and publish Native without Stock')
    mode.add_argument('--native-install', action='store_true', help='Publish the three migration card files')
    mode.add_argument('--native-preboot', action='store_true', help='Also verify Stock installation and recovery without publication')
    mode.add_argument('--release', metavar='REV', help='Build and package a trusted Git revision in isolation')
    parser.add_argument('--native-base', type=Path, help='Also emulate an update from this exact full Native IMG')
    parser.add_argument('--tests', nargs='+', choices=['basic', *TOPICS, 'boot', 'integration', 'full', 'ci'],
                        help='Player groups. Basic is implicit. Only boot (default), integration or full publish an IMG.')
    args = parser.parse_args()
    if args.tests and not args.player:
        parser.error('--tests requires --player')
    try:
        if args.release is not None:
            from tools.build import release
            release.run(args.release, args.native_base)
        else:
            run(args)
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
