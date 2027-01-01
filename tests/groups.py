"""Player test selection and wall-clock measurements."""
from contextlib import contextmanager
import os
from pathlib import Path
import re
import subprocess
import sys
from time import perf_counter

ROOT = Path(__file__).resolve().parents[1]
TOPICS = ('usb', 'client', 'publication', 'history', 'transport', 'library', 'music_plan',
          'preload', 'playback_clock', 'transitions', 'scan_clock', 'metadata', 'controls',
          'standby', 'ota', 'seek')


def select(names):
    groups = {'basic', *(names or ['boot'])}
    if 'full' in groups or 'ci' in groups:
        conditional = groups == {'basic', 'ci'}
        groups = {'basic', *TOPICS, 'integration'}
        if conditional and not ci_needs_seek(os.environ.get('NATIVE_DIFF_BASE', '')):
            print('Skipping seek: no decoder, stream or seek test changes')
            groups.remove('seek')
    if 'integration' in groups:
        groups.discard('boot')
    return groups


def affects_seek(path):
    # AAC also uses WMA transforms and headers. Include shared decoder headers.
    return (path.startswith(('src/decoders/mp3/', 'src/decoders/aac/', 'src/decoders/wma/lib/',
                             'src/decoders/wma/shim/', 'src/decoders/bb_stream.', 'tests/fixtures/mp3-'))
            or path in {'src/decoders/mp3.h', 'src/decoders/codec.h', 'src/decoders/dual.h',
                        'src/decoders/host.h', 'src/decoders/bb_memory.inc',
                        'src/audio/player.c', 'src/audio/software.inc', 'src/audio/clock.inc',
                        'src/audio/probe.c', 'src/audio/preload.inc', 'src/media/fat_plan.inc',
                        'src/media/fat_source.inc', 'src/media/fat_stream.inc',
                        'src/media/music_file.h', 'src/media/bytes.h', 'src/player/controls.inc',
                        'src/core/board.h', 'tests/seek_pcm.py', 'tests/mp3_compare.py',
                        'tests/fixtures/pulse.aac', 'tests/groups.py', 'tools/build/native_core.py',
                        'tools/build/compiler.py'})


def ci_needs_seek(base):
    if not re.fullmatch('[0-9a-f]{40}', base) or base == '0'*40:
        return True
    try:
        paths = subprocess.check_output(
            ['git', 'diff', '--name-only', '--no-renames', '-z', base, 'HEAD', '--'], cwd=ROOT)
    except (OSError, subprocess.CalledProcessError):
        print('Cannot compare revisions, running full tests')
        return True
    return any(affects_seek(os.fsdecode(path)) for path in paths.split(b'\0'))


def check_seek():
    # Each script builds and loads its own Windows DLL and exits before the next build.
    durations = Timings()
    for name in ('seek_pcm', 'mp3_compare'):
        with durations.measure(name):
            subprocess.run([sys.executable, '-B', '-I', '-u', '-X', 'utf8', ROOT/'tests'/f'{name}.py'],
                           cwd=ROOT, check=True)
    return durations.seconds


class Timings:
    def __init__(self):
        self.seconds = {}
        self.seek_seconds = {}

    def report(self):
        result = dict(groups=list(self.seconds), seconds=self.seconds)
        if self.seek_seconds:
            result['seek_seconds'] = self.seek_seconds
        return result

    @contextmanager
    def measure(self, name):
        print(f'Running {name} ...', flush=True)
        start = perf_counter()
        yield
        self.seconds[name] = round(perf_counter() - start, 6)
        print(f'{name}: {self.seconds[name]:.3f} s', flush=True)
