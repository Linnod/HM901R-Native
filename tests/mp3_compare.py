"""Check cold and indexed MP3 seeks on synthetic streams with known PCM hashes."""
import ctypes
import hashlib
import json
import random
from pathlib import Path
import struct
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import seek_pcm as pc

ROOT = pc.ROOT
OUT = ROOT / 'out/pcm'
TMP = ROOT / 'tmp/mp3-seek'
IO = pc.IO
MP3 = pc.MP3


def compile_mp3():
    """Count parser calls, decoder attempts and file seeks in a temporary translation unit."""
    pc.TMP = TMP
    pc.TMP.mkdir(parents=True, exist_ok=True)
    pc.IO = IO.replace('static int file_seek(unsigned pos) {', '''
static unsigned metrics[3];
__declspec(dllexport) unsigned metric(unsigned i) {
    unsigned v=metrics[i]; metrics[i]=0; return v;
}
static int file_seek(unsigned pos) {
    metrics[0]++;''')
    source = (ROOT / 'src/decoders/mp3.h').read_text()
    start = source.index('{', source.index('static int mp3_frame_hdr('))+1
    source = source[:start] + '\n    metrics[1]++;' + source[start:]
    (pc.TMP/'instrumented.h').write_text(source)
    pc.MP3 = MP3.replace('#include "mp3.h"', '''
#define mp3_decode(...) (metrics[2]++,mp3_decode(__VA_ARGS__))
#include "instrumented.h"
__declspec(dllexport) unsigned arena_size(void) { return sizeof(arena); }
__declspec(dllexport) unsigned slots(void) { return arena.indexed; }
__declspec(dllexport) unsigned approx(void) { return arena.approximate; }
''')
    return pc.compile_codec('mp3')


def impulse_stream(hz, kbps, seconds=250):
    """Vary impulse polarity and gain independently of bitrate and padding."""
    rng = random.Random(901)
    rates = [0,32,40,48,56,64,80,96,112,128,160,192,224,256,320]
    sr = [44100,48000,32000].index(hz)
    carry = hz//3
    for i in range((seconds*hz+1151)//1152):
        br = kbps if kbps else [128,160,192,224,160,192,128][(i//277)%7]
        n,carry = divmod(144000*br+carry,hz)
        pad = n-144000*br//hz
        h = bytes([255,251,rates.index(br)*16+sr*4+pad*2,0])
        gain = rng.randrange(175,213)
        side = ('0'*20+f'{3:012b}{1:09b}{gain:08b}'+'0'*5+'00001'*3).ljust(256,'0')
        yield (h+int(side,2).to_bytes(32,'big')+rng.choice([b'\x40',b'\x60'])).ljust(n,b'\0')


def streams():
    for hz,br,seconds in ((32000,64,900),(48000,192,250),(44100,96,250)):
        packets = list(impulse_stream(hz,br,seconds))
        yield f'cbr-{hz}-{br}', b''.join(packets), len(packets)*1152, hz
    packets = list(impulse_stream(48000,0))
    audio = b''.join(packets)
    count = len(packets)
    size = 384+len(audio)
    table = bytes(256*sum(map(len,packets[:i*count//100]))//size for i in range(100))
    tag = bytes.fromhex('ff fb 94 00')+bytes(32)+struct.pack('>4sIII',b'Xing',7,count,size)
    yield 'xing-varied', (tag+table).ljust(384,b'\0')+audio, (count+1)*1152, 48000
    for cbr in (True, False):
        plain, toc = pc.mp3_stream(cbr)
        _, audio, length = plain
        _, tagged, total = toc
        yield ('cbr' if cbr else 'vbr'), audio, length, 44100
        yield ('info' if cbr else 'xing'), tagged, total, 44100
        if cbr:
            cbr_audio = audio
            # Valid ID3 tags and isolated false headers in unused ancillary space.
            packets = bytearray(audio)
            for i in range(0, length//1152, 7):
                end = (i+1)*46080000//44100
                packets[end-8:end-4] = b'\xff\xfb\x90\x00'
            yield 'id3-sync', (b'ID3\x04'+bytes(5)+b'\x10'+bytes(16)+
                               packets+b'TAG'+bytes(125)), length, 44100
        else:
            # Switch exactly at a fixture boundary (14 frames, empty reservoir).
            split = 4704*46080000//44100
            prefix = cbr_audio[:split]
            suffix = audio[len(audio)//2:]
            assert suffix[4] == 0 and not suffix[5] & 128
            size = 1044+len(prefix)+len(suffix)
            offsets = [1044+(i*9408//100)*46080000//44100 if i < 50 else
                       1044+split+(i-50)*len(suffix)//50 for i in range(100)]
            table = bytes(256*p//size for p in offsets)
            header = cbr_audio[:4]+bytes(32)+struct.pack('>4sIII', b'Xing',7,9408,size)
            yield 'untagged-step', prefix+suffix, length, 44100
            yield 'xing-step', (header+table).ljust(1044,b'\0')+prefix+suffix,total,44100
            yield 'bad-toc', tagged[:102]+b'\0'*50+tagged[152:], total, 44100
            # Single VBRI segment covering the file. Count includes the metadata frame.
            vbri = struct.pack('>4sHHHIIHHHHI', b'VBRI', 1, 0, 0, len(tagged),
                               total//1152, 1, 1, 4, total//1152, len(tagged))
            yield 'vbri', tagged[:36]+vbri+bytes(116-len(vbri))+tagged[152:], total, 44100


def compare(lib, name, data, expected, hz):
    buf = ctypes.create_string_buffer(1152*8)

    def counters(t):
        result = dict(us=round((time.perf_counter_ns()-t)/1000, 1),
                      bytes=lib.counter(0), reads=lib.counter(1), file_seeks=lib.metric(0),
                      header_checks=lib.metric(1), decoded=lib.metric(2))
        result['index'] = lib.slots()
        return result

    def decode():
        n = lib.decode(buf)
        if not 0 <= n <= 1152:
            raise ValueError((name, n))
        return buf[:n*8]

    def read(limit):
        result = bytearray()
        while len(result)<limit:
            chunk = decode()
            if not chunk:
                break
            result.extend(chunk)
        return result

    t = time.perf_counter_ns()
    initial = lib.start(data, len(data))
    assert initial
    opening = counters(t)
    t = time.perf_counter_ns()
    first = decode()
    startup = counters(t)
    t = time.perf_counter_ns()
    linear = bytearray(first)
    linear.extend(read((expected+8192)*8))
    playback = counters(t)
    rows = []
    result = dict(name=name, hz=hz, length=len(data), expected=expected, initial=initial,
                  samples=len(linear)//8, duration_eof=lib.duration(), opening=opening,
                  first_pcm=startup, rest=playback, pcm_sha256=hashlib.sha256(linear).hexdigest(),
                  input_sha256=hashlib.sha256(data).hexdigest(), arena_x64=lib.arena_size(), seeks=rows)

    def seek(mode, target):
        if mode == 'cold':
            assert lib.start(data,len(data)) == initial
        counters(0)
        t = time.perf_counter_ns()
        accepted = bool(lib.jump(target))
        got = decode() if accepted else b''
        row = dict(mode=mode, target=target, accepted=accepted, **counters(t))
        row['approximate'] = bool(lib.approx())
        rows.append(row)
        if got:
            got += read(8192*8-len(got))
        consumed = len(got)//8
        got = got[:8192*8]
        row.update(samples=len(got)//8, consumed=consumed, duration=lib.duration())
        want = linear[target*8:(target+8192)*8]
        row['exact'] = bool(want) and got == want
        if row['exact']:
            row['error_ms'] = 0
        elif len(got)>=4096*8:
            # Ignore transient warm-up only for locating the shift, never for equality.
            for skip in (0, 2304*8):
                needle = got[skip:]
                offset = linear.find(needle)
                if offset>=0 and offset%8==0 and linear.find(needle,offset+1)<0:
                    row.update(error_ms=round(((offset-skip)//8-target)*1000/hz,3),
                               transient_skipped=skip//8)
                    break

    seek('indexed',243*hz)
    for ms in (243000, 2123, 50000, 120101, 179500, 236000, 897000):
        target = ms*hz//1000
        if target < expected:
            seek('cold',target)
            seek('repeat',target)
            if ms == 243000 and rows[-1]['samples']:
                remaining = read((expected+8192)*8)
                rows[-1].update(to_eof=len(remaining)//8+rows[-1]['consumed'],
                                duration_eof=lib.duration(),
                                eof_pcm_matches=linear.endswith(remaining) and bool(remaining))
                rows[-1]['index_eof'] = lib.slots()
            if ms == 243000:
                seek('return',0)
    for ms in (243000,120101,2123,179500,50000,0,1):
        if ms*hz//1000 < expected:
            seek('chain',ms*hz//1000)
    # Establish a small contiguous prefix, leave it, play on, then return.
    assert lib.start(data,len(data)) == initial
    read(5*hz*8)
    result['index_prefix'] = lib.slots()
    seek('leave',120101*hz//1000)
    if rows[-1]['samples']:
        read(5*hz*8)
    result['index_after_leave'] = lib.slots()
    seek('back',2123*hz//1000)
    for target in (expected-4097,expected-1):
        seek('tail',target)
    return result


def verify(row):
    assert row['expected'] == row['samples']
    for s in row['seeks']:
        assert s['accepted'] and s['samples'] and s['bytes']<=192*1024, (row['name'],s)
        if row['name'].startswith('cbr') or row['name'] in ('id3-sync','info'):
            assert s['exact'], (row['name'],s)
        # With rapidly changing rates, even one TOC bin spans
        # almost a second. Enforce a half-bin bound on this stress case.
        limit = row['samples']*1000/row['hz']/512 if row['name']=='xing-varied' else 100
        assert abs(s['error_ms'])<=limit, (row['name'],s)
        if not s['approximate'] or s['mode'] in ('indexed','return','back'):
            assert s['exact'], (row['name'],s)
            assert not s['approximate'], (row['name'],s)
        if 'to_eof' in s:
            assert s['duration_eof']==0 and s['index_eof']==0, (row['name'],s)
            assert s['eof_pcm_matches'], (row['name'],s)
            shift = round(s['error_ms']*row['hz']/1000)
            assert s['target']+shift+s['to_eof'] == row['samples'], (row['name'],s)
        if s['mode'] == 'leave' and s['approximate']:
            assert row['index_prefix'] == row['index_after_leave'], row['name']
    assert row['opening']['bytes']<=8192
    for entry,repeat in zip(row['seeks'],row['seeks'][1:]):
        if entry['mode']=='cold':
            assert repeat['mode']=='repeat' and entry['error_ms']==repeat['error_ms']


if __name__ == '__main__':
    OUT.mkdir(parents=True, exist_ok=True)
    # The three implementations compared during the 2.0 release produced
    # identical input and linear PCM hashes. Keep only the hashes here.
    expected = json.loads((pc.FIX/'mp3-seek.json').read_bytes())
    lib = compile_mp3()
    results = []
    for stream in streams():
        row = compare(lib, *stream)
        results.append(row)
        name = row['name']
        assert expected.pop(name) == [row['input_sha256'], row['pcm_sha256']], name
        verify(row)
        print(name, len(row['seeks']), 'seeks passed', flush=True)
    assert not expected, expected
    (OUT/'mp3-seek.json').write_text(json.dumps(results, indent=2)+'\n')
