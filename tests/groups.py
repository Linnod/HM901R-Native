"""Player test selection and wall-clock measurements."""
from contextlib import contextmanager
from time import perf_counter

TOPICS = ('usb', 'client', 'publication', 'history', 'transport', 'library', 'music_plan',
          'preload', 'playback_clock', 'transitions', 'scan_clock', 'metadata', 'controls',
          'standby', 'ota')


def select(names):
    groups = {'basic', *(names or ['boot'])}
    if 'full' in groups:
        groups = {'basic', *TOPICS, 'integration'}
    if 'integration' in groups:
        groups.discard('boot')
    return groups


class Timings:
    def __init__(self):
        self.seconds = {}

    @contextmanager
    def measure(self, name):
        print(f'Running {name} ...', flush=True)
        start = perf_counter()
        yield
        self.seconds[name] = round(perf_counter() - start, 6)
        print(f'{name}: {self.seconds[name]:.3f} s', flush=True)
