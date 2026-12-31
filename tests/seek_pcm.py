"""Compare indexed MP3 and AAC seeks with linear playback on Windows x64."""
import ctypes
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from tools.build import compiler
from tools.build.native_core import aac_iq_table

TMP = ROOT / 'tmp/pcm'
OUT = ROOT / 'out/pcm'
FIX = ROOT / 'tests/fixtures'

IO = """
#include <stdint.h>
#include <string.h>
unsigned _tls_index;
int _DllMainCRTStartup(void *instance, unsigned reason, void *reserved) { return 1; }
int memcmp(const void *x,const void *y,size_t n) {
    const uint8_t *a=x, *b=y;
    for (size_t i=0;i<n;i++) if (a[i]!=b[i]) return a[i]-b[i];
    return 0;
}
static const uint8_t *input_data;
static struct {unsigned position, size, rate, bits, frames;} file, *stream=&file;
static unsigned bytes_read, calls;
static int file_seek(unsigned pos) {
    if (pos>file.size) return 0;
    file.position=pos;
    return 1;
}
static int read_exact(void *dst,unsigned n) {
    if(n>file.size-file.position) return 0;
    memcpy(dst,input_data+file.position,n);
    file.position+=n;
    bytes_read+=n;
    calls++;
    return 1;
}
__declspec(dllexport) unsigned counter(unsigned which) {
    unsigned n=which?calls:bytes_read;
    if(which) calls=0; else bytes_read=0;
    return n;
}
__declspec(dllexport) unsigned start(const uint8_t *data,unsigned len) {
    input_data=data;
    file.size=len;
    file.position=0;
    bytes_read=calls=0;
    file.frames=open_stream();
    return file.frames;
}
__declspec(dllexport) unsigned duration(void) { return file.frames; }
"""

MP3 = """
#include "mp3/overlay.h"
#undef MP3_ARENA
static Mp3Arena arena;
#define MP3_ARENA (&arena)
#include "mp3/overlay.c"
static struct {unsigned frames,stride;} sw;
static void seek_trace(unsigned event,unsigned value) {}
static unsigned be32(const uint8_t *p) {
    return (unsigned)p[0]<<24 | p[1]<<16 | p[2]<<8 | p[3];
}
#include "mp3.h"
static unsigned open_stream(void) { return mp3_header()?sw.frames:0; }
__declspec(dllexport) int jump(unsigned target) {
    return mp3_seek_prepare(target);
}
__declspec(dllexport) int decode(uint32_t *dst) {
    for (unsigned attempt=0;attempt<256;attempt++) {
        if (!mp3_decode_frame()) return -1;
        if (arena.eof) return 0;
        unsigned n=arena.pcm_ready-arena.pcm_off;
        if (n) { mp3_pcm_out(dst,n); return n; }
    }
    return -1;
}
"""

AAC = """
#include "bb_aac.h"
#undef AAC_BB
static AacBbShared shared;
#define AAC_BB (&shared)
#include "common.h"
#include "structs.h"
#include "decoder.h"
#include "syntax.h"
#include "worker.inc"
#include "host_overlay.c"
static unsigned position(void){ return file.position; }
static unsigned size(void){ return file.size; }
static void kick(void) {}
static void fail(unsigned ev,unsigned id,unsigned code) {}
static const HostServices svc={read_exact,file_seek,position,size,kick,0,0,fail};
static unsigned open_stream(void) {
    return aac_host_open(&svc,&file.rate,&file.bits,&file.frames)?file.frames:0;
}
__declspec(dllexport) int jump(unsigned target) { return aac_host_seek(&svc,target); }
__declspec(dllexport) int decode(uint32_t *dst) {
    unsigned n;
    int eof;
    if (!aac_host_decode_next(&svc,&n,&eof)) return -1;
    if (eof) return 0;
    aac_host_pcm_out(dst,0,n);
    return n;
}
"""


def compile_codec(codec):
    """Replace physical memory and mailbox transport with synchronous PC calls."""
    dec = ROOT / 'src/decoders'
    base = dec / codec
    wrapper = TMP / (codec + '.c')
    dll = TMP / (codec + '.dll')
    flags = ['-O2', '-fwrapv', '-fno-builtin', '-nostdlib', '-fno-stack-protector',
             '-shared', '-o', dll, wrapper]
    if codec == 'mp3':
        lib = base / 'libmad'
        includes = [dec, lib, base/'overlay_inc']
        units = 'bit stream frame layer3 huffman synth'
        body = MP3
    else:
        lib = base / 'libfaad'
        wma = dec / 'wma'
        includes = [base/'shim', lib, base, wma/'shim', wma, wma/'lib', wma/'libwma',
                    TMP]
        units = 'bits common decoder drc error filtbank huffman is mp4 ms pns pulse specrec syntax tns'
        flags += ['-include', base/'shim/port.h']
        flags += [wma/'lib'/name for name in ('mdct.c', 'mdct_lookup.c', 'fft-ffmpeg.c')]
        (TMP/'iq_table.h').write_text('static const uint32_t iq_table[]={' +
                                    ','.join(map(str, aac_iq_table())) + '};\n')
        bb = (base/'bb_aac.c').read_text()
        (TMP/'worker.inc').write_text(bb[bb.index('static NeAACDecHandle decoder;'):
                                         bb.index('static void bb_main')])
        host = (dec/'host.h').read_text().split('_Static_assert')[0]
        (TMP/'host.h').write_text(host + """
#define host_barrier() ((void)0)
#define host_start(...) 1
#define host_wait(svc,field,next,timeout,id,cmd,poll) dispatch(cmd)
static int dispatch(unsigned cmd) {
    int ok=cmd==AAC_BB_CMD_DECODE?aac_decode_one(&shared):aac_open(&shared);
    shared.state=ok?AAC_BB_ST_READY:AAC_BB_ST_ERR;
    return ok;
}
""")
        flags += ['-I', dec]
        host = (base/'host_overlay.c').read_text().replace('"../host.h"', '"host.h"')
        (TMP/'host_overlay.c').write_text(host)
        body = AAC
    wrapper.write_text('static unsigned open_stream(void);\n' + IO + body)
    flags += [arg for path in includes for arg in ('-I', path)]
    flags += [lib/(unit+'.c') for unit in units.split()]
    env = dict(os.environ, TMP=str(TMP), TEMP=str(TMP), ZIG_GLOBAL_CACHE_DIR=str(TMP/'cache'),
               ZIG_LOCAL_CACHE_DIR=str(TMP/'local'))
    subprocess.run([compiler.zig_binary(env), 'cc', *flags], cwd=ROOT, env=env, check=True)
    return ctypes.CDLL(str(dll))


def mp3_stream(cbr):
    """Keep the original VBR reservoir. Repack the same granules for CBR."""
    data = (FIX/'mp3-vbr.mp3').read_bytes()
    frames = []
    reservoir = b''
    rates = [0,32,40,48,56,64,80,96,112,128,160,192,224,256,320]
    while data:
        n = 144000*rates[data[2] >> 4]//44100 + ((data[2] >> 1) & 1)
        frame, data = data[:n], data[n:]
        back = int.from_bytes(frame[4:6], 'big') >> 7
        reservoir = reservoir[len(reservoir)-back:] + frame[36:]
        frames.append((frame, reservoir))
    rng = random.Random(901)
    packets = []
    for i in range(9408):
        frame, main = frames[i % len(frames)]
        side = int.from_bytes(frame[4:36], 'big')
        # Reduce global_gain independently for each granule/channel. This
        # disambiguates positions even across repeated source packets.
        for g in range(4):
            shift = 256 - (20+59*g+21+8)
            side -= min(rng.randrange(12), (side >> shift) & 255) << shift
        if cbr:
            pad = (i+1)*46080000//44100 - i*46080000//44100 - 1044
            n = sum((side >> (256-20-59*g-12)) & 4095 for g in range(4))
            payload = main[:(n+7)//8]
            assert len(payload) == (n+7)//8 <= 1008+pad
            side &= (1 << 247)-1
            packet = frame[:2]+bytes([224+2*pad])+frame[3:4]+side.to_bytes(32,'big')
            packet += payload.ljust(1008+pad, b'\0')
        else:
            packet = frame[:4]+side.to_bytes(32,'big')+frame[36:]
        packets.append(packet)
    audio = b''.join(packets)
    yield 'plain', audio, len(packets)*1152
    header = packets[0][:4]+bytes(32)
    length = len(audio)+len(packets[0])
    toc = bytes(sum(map(len,packets[:i*len(packets)//100]))*256//length for i in range(100))
    tag = struct.pack('>4sIII', b'Info' if cbr else b'Xing',7,len(packets),length)
    yield 'toc', (header+tag+toc).ljust(len(packets[0]),b'\0')+audio, (len(packets)+1)*1152


def adts_stream():
    data = (FIX/'pulse.aac').read_bytes()
    frames = []
    while data:
        n = (int.from_bytes(data[3:6],'big') >> 5) & 8191
        frames.append(data[:n])
        data = data[n:]
    rng = random.Random(551)
    # A heavier opening buffer biases duration based on initial bytes alone.
    packets = [rng.choice(frames[4:6] if i<25 else frames) for i in range(10600)]
    return b''.join(packets), len(packets)*1024


def check(lib, name, data, expected):
    buf = ctypes.create_string_buffer(1152*8)

    def counters():
        return dict(bytes=lib.counter(0), reads=lib.counter(1))

    def take(limit):
        pcm = bytearray()
        while len(pcm)<limit*8:
            n = lib.decode(buf)
            if n<0 or n>1152:
                raise ValueError((name, len(pcm)//8, n))
            if not n:
                break
            pcm.extend(buf[:n*8])
        return pcm[:limit*8]

    initial = lib.start(data,len(data))
    assert initial
    opening = counters()
    linear = take(expected+8192)
    eof_duration = lib.duration()
    # Keep the naturally populated MP3 index for strict suffix checks.
    # mp3_compare.py separately tests fresh opens and unindexed jumps.
    if name == 'adts':
        initial = lib.start(data,len(data))
        opening = counters()
    else:
        counters()
    result = dict(name=name, length=len(data), expected=expected, linear=len(linear)//8,
                  initial=initial, eof_duration=eof_duration, opening=opening, seeks=[])
    targets = [ms*44100//1000 for ms in (2123,50000,179500,236000,243000,120101,2123,0,1)]
    targets += [expected-4097, expected-1]
    for target in targets:
        accepted = bool(lib.jump(target))
        got = take(8192) if accepted else b''
        want = linear[target*8:(target+8192)*8]
        exact = bool(want) and got==want
        row = dict(target=target, accepted=accepted, actual=len(got)//8, exact=exact,
                   duration=lib.duration(), **counters())
        if not exact and len(got)>=4096*8:
            start = linear.find(got)
            if start>=0 and start%8==0 and linear.find(got,start+1)==-1:
                row['error_ms'] = round((start//8-target)/44.1,3)
        result['seeks'].append(row)
    print(name, initial, expected, eof_duration, len(linear)//8,
          [0 if s['exact'] else s.get('error_ms','fail') for s in result['seeks']], flush=True)
    return result


if __name__ == '__main__':
    TMP.mkdir(parents=True, exist_ok=True)
    OUT.mkdir(parents=True, exist_ok=True)
    results = []
    mp3 = compile_codec('mp3')
    for cbr in (True,False):
        for tag,data,total in mp3_stream(cbr):
            results.append(check(mp3, ('cbr-' if cbr else 'vbr-') + tag, data,total))
    aac = compile_codec('aac')
    results.append(check(aac, 'adts', *adts_stream()))
    (OUT/'seek.json').write_text(json.dumps(results,indent=2)+'\n')
    sys.exit(int(any(r['linear'] != r['expected'] or r['eof_duration'] != r['expected']
                     or r['seeks'][-1]['duration'] != r['expected']
                     or r['opening']['bytes'] >= r['length']
                     or not all(s['exact'] for s in r['seeks']) for r in results)))
