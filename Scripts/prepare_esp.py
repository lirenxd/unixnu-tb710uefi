#!/usr/bin/env python3
"""Stage an unsigned standalone boot_a and the files for one TB710FU ESP.

This is the stock Android v4 path, independent of the older KPMF repacker.
It reads local files only and never signs, partitions or flashes a device.
"""
import argparse
import gzip
import hashlib
import json
import lzma
from pathlib import Path
import struct
import tempfile
import tomllib
import zlib

from check_profile import check, require

PAGE = 4096
SHIM = "f7ee5e091c70ece86710bcc99256974a66b41134b5b07d77ceea2cfa9f758d16"
ANDROID = {(0x21FBA00, 0x146FA8CA), (0x21C9A00, 0x146F28BB)}
PAYLOADS = ("kernel.macho", "kernel.macho.adt", "kernel.macho.gpuaddon",
            "kernel.macho.trustcache", "kernel.macho.vroot", "scratch-data.img")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def stock_inputs(boot):
    require(len(boot) >= PAGE and boot[:8] == b"ANDROID!", "expected stock Android boot image")
    size, ramdisk, _, header_size = struct.unpack_from("<4I", boot, 8)
    require(header_size == 1584 and struct.unpack_from("<I", boot, 40)[0] == 4 and
            ramdisk == 0 and struct.unpack_from("<I", boot, 1580)[0] == 0 and
            64 <= size <= len(boot) - PAGE, "expected v4 with separate init_boot and vendor_boot")
    data = boot[PAGE:PAGE+size]
    if data.startswith(b"\x1f\x8b"):
        dec = zlib.decompressobj(31)
        data = dec.decompress(data, 0x2400001)
        require(dec.eof and not dec.unused_data and not dec.unconsumed_tail, "unexpected Android gzip layout")
    require(len(data) >= 64 and data[56:60] == b"ARM\x64" and
            (len(data), struct.unpack_from("<I", data, 4)[0]) in ANDROID,
            "unrecognised Android Image, verify this build before adding a new boot target")
    return boot[:PAGE], data


def boot_image(header, shim, fd):
    require(sha(shim) == SHIM and len(fd) == 3 << 20, "expected Mu BootShim for 3 MiB FD at 0xA7100000")
    payload = gzip.compress(shim + fd, compresslevel=9, mtime=0)
    head = bytearray(header)
    struct.pack_into("<I", head, 8, len(payload))
    return bytes(head) + payload + b"\0" * (-len(payload) % PAGE)


def check_boot(blob, header, shim, fd):
    n, = struct.unpack_from("<I", blob, 8)
    require(blob[:8] == header[:8] and blob[12:PAGE] == header[12:] and
            len(blob) == PAGE + n + (-n % PAGE) and not any(blob[PAGE+n:]), "unexpected v4 header or padding")
    dec = zlib.decompressobj(31)
    decoded = dec.decompress(blob[PAGE:PAGE+n], (3 << 20) + 193)
    require(dec.eof and not dec.unused_data and not dec.unconsumed_tail and decoded == shim + fd and
            sha(shim) == SHIM, "standalone payload readback mismatch")


def macos_files(path, result_path):
    result = json.loads(result_path.read_bytes())
    require(result["stage"] == "prelinked" and result["prelink_skipped"] is False and
            result["mach_o_filetype"] == 12 and result["xnu_page_policy"]["arm_pgshift"] == 14 and
            result["xnu_page_policy"]["kernel_page_bytes"] == 16384, "expected a prelinked 16 KiB kernel")
    cfg = (path / "unixnu.toml").read_bytes()
    doc = tomllib.loads(cfg.decode())
    entries = [e for e in doc["entry"] if e["id"] == doc["boot"]["default"]]
    require(len(entries) == 1, "missing or duplicate default")
    e = entries[0]
    require(e.get("enabled", True) is True and e["type"] == "xnu" and "confirm" not in e and
            e["path"] == "Payloads/kernel.macho" and e["initrd"] == "Payloads/scratch-data.img" and
            len(e["args"].encode("ascii")) < 1024 and not any(
                word.split("=")[0] == "data-reset" for word in e["args"].split()), "unexpected XNU default")
    out = {"EFI/UniXNU/unixnu.toml": cfg}
    for name in PAYLOADS:
        payload = (path / "Payloads" / name).read_bytes()
        require(payload, "empty " + name)
        out["EFI/UniXNU/Payloads/" + name] = payload
    packed = out["EFI/UniXNU/Payloads/kernel.macho"]
    props, dictionary, size = struct.unpack_from("<BIQ", packed)
    require(props == 0x5d and 4096 <= dictionary <= 64 << 20 and 32 <= size <= 256 << 20 and
            size == result["bytes"], "unexpected LZMA kernel")
    dec = lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=[
        dict(id=lzma.FILTER_LZMA1, dict_size=dictionary, lc=3, lp=0, pb=2)])
    raw = dec.decompress(packed[13:], max_length=size + 1)
    require(len(raw) == size and dec.eof and not dec.unused_data and sha(raw) == result["sha256"] and
            struct.unpack_from("<4I", raw) == (0xfeedfacf, 0x100000c, 0xc0000002, 12),
            "prelinked arm64e kernel mismatch")
    return out


def linux_files(path):
    data = path.read_bytes()
    require(len(data) >= 64 and data[:2] == b"MZ", "missing Linux EFI loader")
    off, = struct.unpack_from("<I", data, 60)
    require(off + 94 <= len(data) and data[off:off+6] == b"PE\0\0\x64\xaa" and
            struct.unpack_from("<H", data, off + 92)[0] == 10, "expected AArch64 EFI application")
    return {"EFI/BOOT/BOOTAA64.EFI": data}


def prepare(firmware, boot, output, *, unixnu=None, kernel_result=None, grub=None):
    require(not output.exists() and not output.is_symlink(), "use a new output directory")
    manifest = json.loads((firmware / "profile.json").read_bytes())
    system = manifest["os"]
    ram = manifest["memory"]["ram_gib"]
    fd = (firmware / "SILICIUM_UEFI.fd").read_bytes()
    menu = (firmware / "MENU.EFI").read_bytes()
    shim = (firmware / "BootShim.bin").read_bytes()
    require(check(fd, menu, ram, system) == manifest, "mismatched FD / menu / profile")
    stock = boot.read_bytes()
    header, android = stock_inputs(stock)
    image = boot_image(header, shim, fd)
    files = {"EFI/TB710FU/MENU.EFI": menu, "EFI/TB710FU/ANDROID.IMG": android}
    if system == "macos":
        require(unixnu and kernel_result and not grub, "macOS needs --unixnu and --kernel-result only")
        files.update(macos_files(unixnu, kernel_result))
    else:
        require(grub and not unixnu and not kernel_result, "Linux needs --grub only")
        files.update(linux_files(grub))
    report = dict(profile=manifest, stock_boot_sha256=sha(stock), shim_sha256=sha(shim),
                  boot_unsigned_sha256=sha(image), signed=False, hardware_tested=False,
                  files={name: dict(bytes=len(data), sha256=sha(data)) for name, data in files.items()})
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        stage = Path(tmp) / "stage"
        stage.mkdir()
        carrier = stage / "boot_a.unsigned.img"
        carrier.write_bytes(image)
        check_boot(carrier.read_bytes(), header, shim, fd)
        for name, data in files.items():
            dest = stage / "ESP" / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(data)
            require(dest.read_bytes() == data, "failed ESP readback for " + name)
        (stage / "manifest.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf8")
        stage.rename(output)
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--firmware", type=Path, required=True, help="one built profile directory")
    parser.add_argument("--stock-boot", type=Path, required=True, help="matching Android boot_a v4 backup")
    parser.add_argument("--output", type=Path, required=True, help="new offline staging directory")
    choice = parser.add_mutually_exclusive_group(required=True)
    choice.add_argument("--unixnu", type=Path, help="the prepared EFI/UniXNU directory")
    choice.add_argument("--grub", type=Path, help="standalone GRUB BOOTAA64.EFI with its own configuration")
    parser.add_argument("--kernel-result", type=Path, help="prelink build-result.json for macOS")
    args = parser.parse_args()
    print(json.dumps(prepare(args.firmware, args.stock_boot, args.output, unixnu=args.unixnu,
                             kernel_result=args.kernel_result, grub=args.grub), indent=2))
