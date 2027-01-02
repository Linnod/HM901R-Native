"""Pinned Native loader and measured board responses for offline application tests."""
from functools import cache
from hashlib import sha256
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
if __name__ == '__main__':
    sys.path[:0] = [str(ROOT), str(ROOT/'local')]

from tools.build import build
from tools.build.versions import PREBOOT, PREBOOT_NAME

FIXTURES = ROOT/'tests/fixtures'
ELF = FIXTURES/'preboot.elf'
VECTORS = FIXTURES/'native.json'
DIGEST = '70a3934b76a7ff3e3b1654dfa1b26beeab4599d7912d1dbaa94531a5d56ea0cd'
# The IMG builder patches the installed identity into .text after linking.
# Verify the standalone Preboot ELF separately by its SHA-256 digest.
LOADER = dict(version=2, name='1.1', identity=0x380A1F30, elf=ELF.name,
              elf_sha256='1ba55e5669befe397d9ddc867b7f5686519d67f0c548bcddd2463b322cebec98')
RATES = (8000,11025,12000,16000,22050,24000,32000,48000,64000,88200,
         128000,176400,44100,96000,192000)
FORMATS = (2,3,4,5,6,7,9,10,11,12,13,14)


def verify_loader(info, raw):
    if (info != LOADER or (info['version'], info['name']) != (PREBOOT, PREBOOT_NAME)
            or sha256(raw).hexdigest() != LOADER['elf_sha256']):
        raise ValueError('Preboot differs from the verified Native test fixture')


def startup(trace, data, direction):
    # Stock changes only A4. Preserve every other GPIO bit from the handoff.
    initial = {0x50030000: data, 0x50030004: direction}
    return [(addr, value | (initial.get(addr, 0) & ~16)) for addr, value in trace]


def capture():
    """Run only when deliberately checking or refreshing the Stock baseline."""
    from tests import native_audio, native_core, native_pcm, native_radio
    stock = build.load_stock()
    build.validate_image(stock)
    trace = native_radio.stock_startup(0, 0)
    for data, direction in ((64,64), (80,64), (0xc5a,0xfffc), (0xffffffff,0xffffffff)):
        assert startup(trace, data, direction) == native_radio.stock_startup(data, direction)
    words = {}
    for bits in (16,24,32):
        wave, _ = native_pcm.wave(bits, 4)
        source = wave[wave.index(b'data')+8:]
        words[str(bits)] = [source.hex(), native_audio.reference_words(bits, source).hex()]
    clocks = [(144,144,False), (120,48,False), (96,48,False), (72,48,False),
              (144,144,True), (200,150,True)]
    return dict(stock_sha256=sha256(stock).hexdigest(),
                volume=list(stock[0x49062:0x490e4:4]), startup=trace, words=words,
                rates={str(rate): native_audio.reference_rate(rate) for rate in RATES},
                radio={str(code): list(native_audio.stock_radio(stock, code).items())
                       for code in (*FORMATS, 1)},
                clocks={f'{cpu}/{bb}/{int(timing)}': native_core.stock_clock(cpu, bb, timing=timing)
                        for cpu, bb, timing in clocks})


def encoded():
    # Keep one case per line for review. Ignore checkout line ending conversion.
    fields = []
    for key, value in capture().items():
        if isinstance(value, dict):
            rows = [f'    "{k}": {json.dumps(v)}' for k, v in value.items()]
            text = '{\n' + ',\n'.join(rows) + '\n  }'
        else:
            text = json.dumps(value)
        fields.append(f'  "{key}": {text}')
    return '{\n' + ',\n'.join(fields) + '\n}\n'


@cache
def vectors():
    text = VECTORS.read_text(encoding='ascii')
    if sha256(text.encode('ascii')).hexdigest() != DIGEST:
        raise ValueError('Native reference digest mismatch')
    data = json.loads(text)
    if data['stock_sha256'] != build.read_toml(ROOT/'firmware/manifest.toml')['stock']['sha256']:
        raise ValueError('Reference measurements belong to a different Stock image')
    return data


def clock(mhz, bb_mhz=48, *, timing=False):
    # Callers adjust individual steps to reflect intentional Native differences.
    return list(map(tuple, vectors()['clocks'][f'{mhz}/{bb_mhz}/{int(timing)}']))


if __name__ == '__main__':
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--write', action='store_true', help='Replace the measured responses for review')
    args = parser.parse_args()
    if not __debug__:
        parser.error('Reference capture requires assertions')
    build.emulator_deps()
    text = encoded()
    if args.write:
        VECTORS.write_text(text, encoding='ascii', newline='\n')
    elif json.loads(text) != vectors():
        raise ValueError('Stock responses differ from the committed fixture')
    print(VECTORS.name, sha256(text.encode('ascii')).hexdigest())
