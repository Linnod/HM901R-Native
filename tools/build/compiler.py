"""Build firmware ELF files with Zig 0.13.0."""
import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import urllib.request
from zipfile import ZipFile, BadZipFile

ROOT = Path(__file__).resolve().parents[2]


def wheel(name, url, expected, package):
    """Extract only the requested package from a pinned wheel."""
    local, tmp = ROOT/'local', ROOT/'tmp'
    local.mkdir(exist_ok=True)
    tmp.mkdir(exist_ok=True)
    cache = tmp / (name + '.whl')
    with tempfile.TemporaryDirectory(dir=tmp) as directory:
        stage = Path(directory)
        path = cache if cache.is_file() else stage/cache.name
        if path != cache:
            print(f'Downloading {name}…', flush=True)
            with urllib.request.urlopen(url, timeout=90) as src, path.open('wb') as dst:
                shutil.copyfileobj(src, dst)
        with path.open('rb') as src:
            if hashlib.file_digest(src, 'sha256').hexdigest() != expected:
                raise ValueError(f'SHA-256 mismatch for {name}. Check {cache}')
        if path != cache:
            path.replace(cache)
        try:
            with ZipFile(cache) as archive:
                archive.extractall(stage, [p for p in archive.namelist() if p.startswith(package+'/')])
        except BadZipFile as exc:
            raise ValueError(f'Invalid archive {cache}') from exc
        (stage/package).rename(local/package)
        # A cold start may already have cached the missing local/ directory.
        importlib.invalidate_caches()


def zig_binary(env):
    def supported(path):
        return subprocess.check_output([path, 'version'], env=env).strip() == b'0.13.0'

    exe = 'zig.exe' if os.name == 'nt' else 'zig'
    zig = ROOT/'local/ziglang'/exe
    if not zig.is_file():
        spec = importlib.util.find_spec('ziglang')
        if spec and spec.submodule_search_locations:
            for package in spec.submodule_search_locations:
                installed = Path(package).resolve()/exe
                if installed.is_file() and supported(installed):
                    return installed
        if os.name != 'nt':
            raise ValueError('Requires ziglang 0.13.0')
        wheel('zig', 'https://files.pythonhosted.org/packages/e0/0c/'
              '66f4710aedf5544e15779ff9c6e770322986e15daf9299b1a4df0be19e09/ziglang-0.13.0-py3-none-win_amd64.whl',
              'b64b2aa936ebbfeecfbb2611df331a5474edebe1246b98c2f56d6ae4d58b71fc', 'ziglang')
    if not supported(zig):
        raise ValueError('Requires Zig 0.13.0')
    return zig


def read_elf(data):
    """Load pyelftools only for modules that inspect sections and symbols."""
    from io import BytesIO

    if importlib.util.find_spec('elftools') is None:
        local = ROOT/'local'
        if not (local/'elftools/__init__.py').is_file():
            wheel('pyelftools', 'https://files.pythonhosted.org/packages/af/43/'
                  '700932c4f0638c3421177144a2e86448c0d75dbaee2c7936bda3f9fd0878/pyelftools-0.32-py3-none-any.whl',
                  '013df952a006db5e138b1edf6d8a68ecc50630adbd0d83a2d41e7f846163d738', 'elftools')
        sys.path.insert(1, str(local))
    import elftools
    if elftools.__version__ != '0.32':
        raise ValueError('Requires pyelftools 0.32')
    from elftools.elf.elffile import ELFFile
    return ELFFile(BytesIO(data))


def compile_elf(name, compile_args, *, source_root=None, linker_script=None) -> bytes:
    """Use the Zig driver directly or link a single object with a linker script."""
    tmp = ROOT/'tmp'
    tmp.mkdir(exist_ok=True)
    env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=str(tmp/'zig-global'), ZIG_LOCAL_CACHE_DIR=str(tmp/'zig-cache'))
    with tempfile.TemporaryDirectory(dir=tmp) as directory:
        work = Path(directory)
        target = work/f'{name}.elf'
        output = target if linker_script is None else work/f'{name}.o'
        try:
            zig = zig_binary(env)
            if '-g' in compile_args:
                # Map checkout, toolchain headers and generated files to stable debug paths.
                compile_args = [*compile_args, '-fdebug-compilation-dir=.', f'-fdebug-prefix-map={ROOT}=.',
                                f'-fdebug-prefix-map={zig.parent}=./ziglang']
                if (source_root or work).is_relative_to(tmp):
                    compile_args.append(f'-fdebug-prefix-map={source_root or work}=./generated')
            subprocess.run([zig, *compile_args, '-o', output], cwd=source_root or work, env=env, check=True)
            if linker_script is not None:
                subprocess.run([zig, 'ld.lld', '--fatal-warnings', '-T', linker_script.resolve(),
                                '-o', target.name, output.name], cwd=work, env=env, check=True)
        except subprocess.CalledProcessError as exc:
            raise ValueError(f'Failed to build {name}.elf') from exc
        return target.read_bytes()
