"""Reference image integrity, Stock envelopes and pinned emulator dependencies."""

import hashlib
import http.client
import shutil
import ssl
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

if sys.version_info < (3, 11):
    sys.exit("Building requires Python 3.11 or later.")

import tomllib

ROOT = Path(__file__).resolve().parents[2]
VERSION_OFFSET = 0x338E4
VERSION_SUFFIX = b"\xff\x04"


def read_toml(path):
    with path.open("rb") as stream:
        return tomllib.load(stream)


def verify_image(data, entry):
    if len(data) != entry["size_bytes"]:
        raise ValueError(f"{entry['file']}: incorrect size of {len(data)} bytes")
    digest = hashlib.sha256(data).hexdigest()
    if digest != entry["sha256"]:
        raise ValueError(f"{entry['file']}: SHA-256 differs from the reference ({digest})")
    return digest


def load_stock():
    """Load the verified Stock image for local installation and recovery tests."""
    entry = read_toml(ROOT / "firmware/manifest.toml")["stock"]
    data = (ROOT / "firmware" / entry["file"]).read_bytes()
    verify_image(data, entry)
    return data


def crc_table(params):
    options = ("init", "refin", "refout", "xorout", "byteorder")
    if tuple(params[key] for key in options) != (0, False, False, 0, "little"):
        raise ValueError("Unsupported Rockchip CRC32 parameters")
    table = []
    for byte in range(256):
        value = byte << 24
        for _ in range(8):
            high = value & 0x80000000
            value = (value << 1) & 0xFFFFFFFF
            if high:
                value ^= params["polynomial"]
        table.append(value)
    if rockchip_crc32(b"123456789", table) != params["check"]:
        raise ValueError("CRC32 does not match the test vector")
    return table


def rockchip_crc32(data, table):
    crc = 0
    for byte in data:
        crc = ((crc << 8) & 0xFFFFFFFF) ^ table[(crc >> 24) ^ byte]
    return crc


def update_crc(image, table):
    crc = rockchip_crc32(memoryview(image)[:-4], table)
    image[-4:] = crc.to_bytes(4, "little")
    return crc


def version_field(label):
    if (len(label) != 15 or not label.startswith("HM901R") or
            not label.isascii() or not label.isprintable()):
        raise ValueError("Invalid HM901R version label")
    return label.encode("ascii") + VERSION_SUFFIX


def validate_image(data) -> str:
    """Check the IMG format and return its actual wire label, independent of the build recipe."""
    stock = load_stock()
    if len(data) != len(stock):
        raise ValueError("IMG size differs from Stock")
    for start in (0, 0x8DC000):
        if data[start:start+512] != stock[start:start+512]:
            raise ValueError(f"IMG header at {start:#x} differs from Stock")
    # The installer label occupies the retired Stock version formatter.
    # Only an exact Stock image uses that location for identification.
    if data == stock:
        label = stock[0x33270:0x33270 + 14].decode("ascii")
    else:
        field = bytes(data[VERSION_OFFSET:VERSION_OFFSET + 15 + len(VERSION_SUFFIX)])
        label = field[:15].decode("ascii")
        if field != version_field(label):
            raise ValueError("Invalid IMG version suffix")
    table = crc_table(read_toml(ROOT / "firmware/manifest.toml")["crc"])
    if rockchip_crc32(memoryview(data)[:-4], table) != int.from_bytes(data[-4:], "little"):
        raise ValueError("Invalid IMG CRC")
    return label


def save_image(path, data):
    if path.resolve() != path:
        raise ValueError(f"Output path is redirected to {path}")
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=path.parent) as directory:
        temp = Path(directory) / path.name
        temp.write_bytes(data)
        temp.replace(path)


def emulator_deps():
    from tools.build.compiler import wheel

    local = ROOT/'local'
    if not (local/'unicorn/lib/unicorn.dll').is_file():
        wheel('unicorn', 'https://files.pythonhosted.org/packages/70/3d/'
              'de7be9bd1addabe6d8a1369381f8a080400c349850e978689c5e18287957/unicorn-2.1.4-cp37-abi3-win_amd64.whl',
              'd7107500c64ce5c168fbff6bef9485b5db1350050036f4cea568650cf8bdbdf5', 'unicorn')
    if not (local/'capstone/lib/capstone.dll').is_file():
        wheel('capstone', 'https://files.pythonhosted.org/packages/50/e6/'
              '6f06fdb6a9ed32b2f7cd9c036b92d5324112c3ef7080f2c71efc367d40dd/capstone-5.0.9-py3-none-win_amd64.whl',
              '732cedbbb56d42e723f14d7af6387f1454194a820b4b96b56d1e53f865ef85d0', 'capstone')
    return local


def download(url, output):
    """Restart interrupted transfers in staging. Callers verify SHA-256 before caching."""
    delays = (2, 5, 10)
    for attempt in range(1, len(delays) + 2):
        print(f'Downloading {url} (attempt {attempt}/{len(delays)+1})', flush=True)
        output.seek(0)
        output.truncate()
        try:
            with urllib.request.urlopen(url, timeout=90) as response:
                size = response.headers.get('Content-Length')
                shutil.copyfileobj(response, output)
                if size is not None and output.tell() < int(size):
                    raise ConnectionError(f'Incomplete download ({output.tell()}/{size} bytes)')
            return
        except (urllib.error.URLError, TimeoutError, ConnectionError, http.client.IncompleteRead) as exc:
            if isinstance(exc, urllib.error.HTTPError):
                exc.close()
                if exc.code not in (408, 429, 500, 502, 503, 504):
                    raise
            if isinstance(getattr(exc, 'reason', None), ssl.SSLError):
                raise
            if attempt > len(delays):
                raise OSError(f'Failed to download {url} after {attempt} attempts: {exc}') from exc
            delay = delays[attempt-1]
            print(f'{exc}. Retrying in {delay}s', flush=True)
            time.sleep(delay)
