#!/usr/bin/env python3
"""
ztb_pack.py - ZeroTBoot 固件镜像打包工具
为原始固件 .bin 添加 32 字节 ZIMG v1 镜像头，便于通过 ZeroTBoot 下发升级。

用法示例:
    python tools/ztb_pack.py app.bin app_ztb.bin --load-addr 0x20000000
"""
import argparse
import hashlib
import struct
import zlib
from pathlib import Path

ZTB_IMAGE_MAGIC = 0x5A494D47    # "ZIMG"
ZTB_IMAGE_VERSION = 1
ZTB_IMAGE_HEADER_SIZE = 32


def build_header(load_addr: int, flags: int = 0, security_ver: int = 0) -> bytes:
    header = struct.pack(
        "<IIIIII",
        ZTB_IMAGE_MAGIC,
        ZTB_IMAGE_VERSION,
        ZTB_IMAGE_HEADER_SIZE,
        load_addr,
        flags,
        security_ver,
    )
    return header + b"\xFF" * (ZTB_IMAGE_HEADER_SIZE - len(header))


def main() -> int:
    parser = argparse.ArgumentParser(description="Pack raw firmware binary with 32B ZeroTBoot ZIMG v1 header.")
    parser.add_argument("input", type=Path, help="Input raw firmware .bin path")
    parser.add_argument("output", type=Path, help="Output packed .bin path")
    parser.add_argument(
        "--load-addr",
        type=lambda x: int(x, 0),
        default=0x20000000,
        help="Target RAM/XIP load address (default: 0x20000000)",
    )
    parser.add_argument(
        "--flags",
        type=lambda x: int(x, 0),
        default=0,
        help="Optional 32-bit capability flags (default: 0)",
    )
    parser.add_argument(
        "--security-ver",
        type=lambda x: int(x, 0),
        default=0,
        help="Monotonic security version for anti-rollback (default: 0)",
    )
    args = parser.parse_args()

    body = args.input.read_bytes()
    header = build_header(args.load_addr, args.flags, args.security_ver)
    packed = header + body
    fw_crc = zlib.crc32(packed) & 0xFFFFFFFF
    fw_sha = hashlib.sha256(packed).hexdigest()

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(packed)

    print(f"[ztb_pack] Input   : {args.input} ({len(body)} bytes)")
    print(f"[ztb_pack] Output  : {args.output} ({len(packed)} bytes, incl. 32B ZIMG v1 header)")
    print(f"[ztb_pack] Load    : 0x{args.load_addr:08X}, Flags: 0x{args.flags:08X}, SecVer: {args.security_ver}")
    print(f"[ztb_pack] FW CRC32: 0x{fw_crc:08X}")
    print(f"[ztb_pack] SHA-256 : {fw_sha}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
