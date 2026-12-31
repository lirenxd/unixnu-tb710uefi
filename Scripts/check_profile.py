"""Validate the linked firmware volume, boot profile and AArch64 menu, offline."""
import argparse
import hashlib
import json
import lzma
from pathlib import Path
import struct
import sys
import uuid

PKG = Path(__file__).resolve().parents[1] / "Platform/Lenovo/tb710fuPkg"
sys.path.insert(0, str(PKG / "Tools"))
import ram_profile
from boot_profile import BootProfile

MENU = "ee5bc2dc-67f2-4d95-b1d5-f81b2039d11d"
DARWIN = "1b64af87-8415-4b57-9b16-680d70913b9f"
HANDOFF = "9a6e1f40-3c2b-4a51-b8d7-2e5f0c1a7b93"
B_ONLY = {"75ca63ad-fbae-4a06-92a0-f937c671251d", "29b950cf-586d-49ea-9d71-f88645ccdaf6",
          "9b665204-a133-47a2-9396-9e2b370a4e25", "69454faf-8c51-4e01-b354-e3fb21e5c745"}
BASE = {MENU, "ef477f3d-54ad-42b3-b370-67267672935c", "27283751-03e5-41b8-bd16-19cb5c7798ae",
        "6b38f7b4-ad98-40e9-9093-aca2b5a253c4", "1fa1f39e-feff-4aae-bd7b-38a070a3b609",
        "961578fe-b6b7-44c3-af35-6bc705cd2b1f", "ff2bebbc-43e9-4cdf-821c-398d227c462a"}


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def size3(data, start):
    return int.from_bytes(data[start:start+3], "little")


def inner_volume(fd):
    i = fd.index(ram_profile.GUID) - 4
    require(fd[i+3] == 2 and fd[i+20:i+24] == b"\x18\0\x01\0", "guided section")
    decoder = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE, memlimit=128 << 20)
    data = decoder.decompress(fd[i+24:i+size3(fd, i)], max_length=(4 << 20) + 9)
    require(decoder.eof and not decoder.unused_data, "FV_Region exceeds 4 MiB or invalid stream")
    start = data.index(b"_FVH") - 40
    length, = struct.unpack_from("<Q", data, start + 32)
    require(0 <= start <= 16 and length <= (4 << 20) and start + length == len(data), "FV extent")
    return data[start:]


def files(fv):
    pos, = struct.unpack_from("<H", fv, 48)
    require(56 <= pos <= len(fv) and not (sum(struct.unpack("<%dH" % (pos // 2), fv[:pos])) & 65535),
            "FV header checksum")
    out = {}
    while pos + 24 <= len(fv):
        header = fv[pos:pos+24]
        if header == b"\xff" * 24:
            break
        n = size3(header, 20)
        require(24 <= n <= len(fv) - pos and not (sum(header[:17] + header[18:23]) & 255), "FFS header")
        if header[18] != 0xf0:
            key = str(uuid.UUID(bytes_le=header[:16]))
            require(key not in out, "duplicate FFS " + key)
            out[key] = fv[pos+24:pos+n]
        pos += (n + 7) & ~7
    require(not fv[pos:].strip(b"\xff"), "invalid FV tail")
    return out


def wide(s):
    return s.encode("utf-16le") + b"\0\0"


def check(fd, menu, ram, os):
    mac = os == "macos"
    BootProfile(os, ram)
    mem = ram_profile.verify_maps(fd, PKG / "Library/MemoryMapLib/MemoryMapLib.c", ram)
    require(mem["raw_tables"] == 1 and mem["nested_tables"] == 3, "incomplete map copies")
    fv = inner_volume(fd)
    contents = files(fv)
    need = BASE | {HANDOFF} | ({DARWIN} if mac else set())
    exclude = B_ONLY | (set() if mac else {DARWIN})
    require(need <= contents.keys() and not exclude.intersection(contents), "wrong driver set")
    require(wide(r"\EFI\TB710FU\MENU.EFI") in contents[MENU], "missing ESP launcher")
    require((wide(r"\EFI\BOOT\BOOTAA64.EFI") in contents[MENU]) != mac, "wrong launcher fallback")
    require(len(menu) >= 64 and menu[:2] == b"MZ", "missing menu PE")
    off, = struct.unpack_from("<I", menu, 60)
    require(off + 94 <= len(menu) and menu[off:off+6] == b"PE\0\0\x64\xaa" and
            struct.unpack_from("<H", menu, off+92)[0] == 10,
            "expected AArch64 UEFI application")
    require(f"TB710FU ESP {os} {ram} GiB".encode("ascii") in menu, "mismatched OS or RAM in MENU.EFI")
    require(wide("Android") in menu and wide(r"\EFI\TB710FU\ANDROID.IMG") in menu, "Android route")
    require((wide("macOS") in menu) == mac and (wide("Linux") in menu) != mac, "wrong menu OS")
    require((wide(r"\EFI\BOOT\BOOTAA64.EFI") in menu) != mac and
            (b"TB710FU: starting macOS via DarwinBoot" in menu) == mac, "wrong OS dispatch")
    if mac:
        require(wide(r"\EFI\UniXNU\unixnu.toml") in menu and
                "DARWINBOOT: LZMA kernel".encode("utf-16le") in contents[DARWIN], "XNU loader incomplete")
    return dict(os=os, layout="esp", memory=mem, fv_bytes=len(fv), modules=len(contents),
                fd_sha256=hashlib.sha256(fd).hexdigest(), menu_sha256=hashlib.sha256(menu).hexdigest(),
                hardware_tested=False)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--os", choices=("macos", "linux"), required=True)
    cli.add_argument("--ram", type=int, required=True)
    cli.add_argument("--fd", type=Path, required=True)
    cli.add_argument("--menu", type=Path, required=True)
    args = cli.parse_args()
    print(json.dumps(check(args.fd.read_bytes(), args.menu.read_bytes(), args.ram, args.os)))
