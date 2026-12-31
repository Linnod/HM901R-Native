"""Native ABI 2 application packets. No transport or device access."""
from functools import lru_cache
import struct

from tools.build import ota

MAGIC, FAMILY = 0x3241544F, 0x4C320003
FULL, DELTA = 1, 2
NATIVE = 2
NATIVE_MAGIC = 0x31414E4C
SECTORS = 0x4800
SIZE = SECTORS*512
START = 0x10000
A, B, STAGE = START+1, START+2+SECTORS, START+3+2*SECTORS
END = STAGE+10+SECTORS


def check(ok, why):
    if not ok:
        raise ValueError(why)


def rock(data):
    return _checksum(bytes(data)) if len(data)>=512 else ota.build.rockchip_crc32(data, ota.TABLE)


@lru_cache(maxsize=4)
def _checksum(data):
    return ota.build.rockchip_crc32(data, ota.TABLE)


def native_image(segments, entry, *, abi=2):
    """Build a slot image from (RAM address, initialized bytes, memory size)."""
    body = b''.join(data for addr, data, size in segments)
    prefix = struct.pack('<6I', NATIVE_MAGIC, abi, 512+len(body), len(segments), entry, rock(body))
    desc = b''.join(struct.pack('<3I', addr, len(data), size) for addr, data, size in segments)
    image = (prefix+desc).ljust(512, b'\0') + body
    check(len(image)<=SIZE, 'Native image too large')
    image = image.ljust(SIZE, b'\0')
    image += struct.pack('<I', rock(image))
    image_format(image)
    return image


def image_format(image):
    check(len(image)==SIZE+4 and rock(image[:-4])==int.from_bytes(image[-4:], 'little'),
          'Wrong application size or CRC')
    check(image[:4]==b'LNA1', 'Expected a Native slot')
    _, abi, total, count, entry, checksum = struct.unpack_from('<6I', image)
    check(abi == 2 and 0<count<=8 and 512<total<=SIZE and entry&1
          and not any(image[24+count*12:512]) and rock(image[512:total])==checksum,
          'Invalid Native header or CRC')
    end, limit = 0x03020000, 0x03090000
    length, executable = 512, False
    for i in range(count):
        addr, size, mem = struct.unpack_from('<3I', image, 24+12*i)
        check(addr>=end and not (addr|size|mem)&3 and 0<size<=mem
              and addr+mem<=limit, 'Invalid Native segment')
        end = addr+mem
        length += size
        executable |= addr<=entry<addr+size
    check(length==total and executable, 'Invalid Native entry or length')
    return NATIVE


def make(base, target, previous, version):
    """A missing base selects a full Native package."""
    check(1<=version<=9999 and (previous==0 if base is None else 1<=previous<=9999),
          'Invalid release number')
    fmt = image_format(target)
    check(fmt == NATIVE and (base is None or image_format(base) == NATIVE),
          'Only Native slots may be packaged')
    table = bytearray(9*512)
    data = bytearray()
    for i in range(SECTORS):
        off = i*512
        chunk = target[off:off+512]
        if base is not None and chunk==base[off:off+512]:
            continue
        kind = 2 if chunk==bytes(512) else 3 if chunk==b'\xff'*512 else 1
        table[i//4] |= kind << (2*(i%4))
        if kind==1:
            data.extend(chunk)
    body = bytes(table+data)
    head = struct.pack('<12I', MAGIC, ota.BOARD, version, int.from_bytes(target[-4:],'little'),
                       0, FAMILY, 512+len(body), previous, rock(body),
                       int.from_bytes(base[-4:], 'little') if base is not None else 0,
                       DELTA if previous else FULL, fmt)
    packet = (head + struct.pack('<I', rock(head))).ljust(512,b'\0') + body
    check(reconstruct(base,packet,base_version=previous)==target,'Round trip failed')
    return packet


def validate(packet):
    check(5120<=len(packet)<=SIZE+5120 and not len(packet)%512,'Invalid size')
    magic,board,v,crc,state,family,n,prev,body,base,kind,fmt,digest = struct.unpack_from('<13I',packet)
    check((magic,board,state,family,n)==(MAGIC,ota.BOARD,0,FAMILY,len(packet))
          and 1<=v<=9999 and fmt==NATIVE and not any(packet[52:512])
          and ((kind==FULL and prev==base==0) or (kind==DELTA and 1<=prev<=9999))
          and digest==rock(packet[:48]), 'Invalid release header')
    check(rock(packet[512:])==body,'Damaged packet CRC')
    kinds = [(x>>r)&3 for x in packet[512:5120] for r in (0,2,4,6)]
    check((kind==DELTA or 0 not in kinds) and kinds.count(1)*512+5120==n,'Invalid sector map')
    return prev,v,crc


def reconstruct(base, packet, *, base_version=0):
    prev,_,crc = validate(packet)
    check(base_version==prev and (base is not None)==bool(prev), 'Wrong base version')
    if prev:
        check(base is not None and len(base)==SIZE+4 and base[-4:]==packet[36:40]
              and rock(base[:-4])==int.from_bytes(packet[36:40],'little'), 'Wrong base CRC')
    image = bytearray(base[:-4]) if prev else bytearray(SIZE)
    pos = 5120
    for i in range(SECTORS):
        kind = (packet[512+i//4] >> (2*(i%4)))&3
        if kind:
            image[512*i:512*i+512] = packet[pos:pos+512] if kind==1 else bytes([255*(kind-2)])*512
            if kind==1:
                pos += 512
    result = bytes(image)+struct.pack('<I',crc)
    check(image_format(result)==packet[44], 'Application format mismatch')
    return result


def exact_delta(source, target):
    """Use complete, validated original packets, including both version fields."""
    previous, old_version, _ = validate(source)
    current, new_version, _ = validate(target)
    check(not previous and not current, 'Delta inputs must be full Native packets')
    base = reconstruct(None, source)
    slot = reconstruct(None, target)
    return make(base, slot, old_version, new_version)
