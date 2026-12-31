"""Optional attribution against an explicitly supplied Native build and its symbols."""
from hashlib import sha256
import json
from struct import unpack_from

from tools import full_ota
from tools.build import versions


class Publication:
    def __init__(self, report):
        # Offline only. Do not fetch any tools when decoding a capture.
        from importlib.util import find_spec
        if find_spec("elftools") is None:
            raise ValueError("Install the pinned pyelftools before using --build")
        from elftools.common.exceptions import ELFError
        from tools.build.compiler import read_elf

        def verified(name, digest):
            path = (report.parent / name).resolve()
            if not path.is_relative_to(report.parent.resolve()):
                raise ValueError("Artifact outside the published build")
            raw = path.read_bytes()
            if sha256(raw).hexdigest() != digest:
                raise ValueError(f"{name} hash differs from the publication")
            return raw

        try:
            info = json.loads(report.read_bytes())["application"]
            packet = verified(info["img"], info["sha256"])
            raw = verified(info["elf"], info["elf_sha256"])
            previous, version, crc = full_ota.validate(packet)
            if previous or (version, crc) != (info["version"], info["crc"]):
                raise ValueError("Expected the matching full Native packet")
            slot = full_ota.reconstruct(None, packet)
            elf = read_elf(raw)
            image = elf.get_section_by_name(".image")
            addr, size = unpack_from("<2I", slot, 24)
            if (image is None or image["sh_addr"] != addr or image.data() != slot[512:512+size]
                    or elf.header["e_entry"] != unpack_from("<I", slot, 16)[0]):
                raise ValueError("ELF does not match the Native application")
            self.version, self.crc = version, crc
            self.file, self.elf = info["elf"], elf
            self.name = None
            if (version, info["name"]) == (versions.TARGET, versions.NATIVE_NAME):
                self.name = info["name"]
        except (KeyError, TypeError, ELFError) as error:
            raise ValueError("Invalid Native publication") from error

    def matches(self, version, crc):
        return (version, crc) == (self.version, self.crc)

    def label(self, row, version, crc):
        if self.name and self.matches(version, crc):
            row["native_name"] = self.name
