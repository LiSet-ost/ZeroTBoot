#!/usr/bin/env python3
"""
ztb_diff_gen.py - ZeroTBoot 星型固定基线流式差分补丁生成与自校验工具（零第三方依赖）

星型差分架构（1 黄金基线槽 Slot 0 + N-1 滚动子槽）：
  以出厂黄金基线固件（golden_ztb.bin，存于 Slot 0）为唯一基准，生成面向新固件（new_ztb.bin）的
  ZDIF v1 补丁包（24B Header + OP_COPY/OP_DATA/OP_ADD/OP_END 指令流），单补丁可通发所有子槽版本设备。
  生成后自动在内存中执行一次完整反向还原校验，确保字节级 100% 一致。

用法示例:
    python tools/ztb_diff_gen.py golden_ztb.bin new_ztb.bin patch.zdiff
"""
import argparse
import struct
import zlib
from pathlib import Path

ZTB_DIFF_MAGIC   = 0x4649445A  # "ZDIF"
ZTB_DIFF_VERSION = 1
OP_END           = 0x00
OP_COPY          = 0x01
OP_DATA          = 0x02
OP_ADD           = 0x03

MIN_MATCH = 16  # 最小 COPY 匹配长度（低于 16B 用 DATA 更省）


def build_index(base: bytes, k: int = 8) -> dict[bytes, list[int]]:
    idx: dict[bytes, list[int]] = {}
    limit = len(base) - k + 1
    for i in range(0, max(0, limit)):
        key = base[i:i + k]
        bucket = idx.get(key)
        if bucket is None:
            idx[key] = [i]
        elif len(bucket) < 16:
            bucket.append(i)
    return idx


def generate_patch(base: bytes, target: bytes) -> bytes:
    base_crc = zlib.crc32(base) & 0xFFFFFFFF
    new_crc  = zlib.crc32(target) & 0xFFFFFFFF
    out = bytearray(struct.pack("<IIIIII", ZTB_DIFF_MAGIC, ZTB_DIFF_VERSION,
                                len(base), base_crc, len(target), new_crc))

    idx = build_index(base, k=8)
    n = len(target)
    i = 0
    pending_data = bytearray()

    def flush_data() -> None:
        if pending_data:
            out.append(OP_DATA)
            out.extend(struct.pack("<I", len(pending_data)))
            out.extend(pending_data)
            pending_data.clear()

    while i < n:
        best_off = -1
        best_len = 0
        if i + MIN_MATCH <= n:
            candidates = idx.get(target[i:i + 8])
            if candidates:
                for off in candidates:
                    mlen = 8
                    max_m = min(n - i, len(base) - off)
                    while mlen < max_m and base[off + mlen] == target[i + mlen]:
                        mlen += 1
                    if mlen >= MIN_MATCH and mlen > best_len:
                        best_len = mlen
                        best_off = off
                        if best_len >= 4096:
                            break
        if best_off >= 0:
            flush_data()
            out.append(OP_COPY)
            out.extend(struct.pack("<II", best_off, best_len))
            i += best_len
        else:
            pending_data.append(target[i])
            i += 1

    flush_data()
    out.append(OP_END)
    return bytes(out)


def verify_patch(base: bytes, patch: bytes, expected_target: bytes) -> None:
    magic, ver, blen, bcrc, nlen, ncrc = struct.unpack_from("<IIIIII", patch, 0)
    assert magic == ZTB_DIFF_MAGIC and ver == ZTB_DIFF_VERSION
    assert blen == len(base) and bcrc == (zlib.crc32(base) & 0xFFFFFFFF)
    pos = 24
    rebuilt = bytearray()
    while pos < len(patch):
        op = patch[pos]
        pos += 1
        if op == OP_END:
            break
        elif op == OP_COPY:
            off, clen = struct.unpack_from("<II", patch, pos)
            pos += 8
            rebuilt.extend(base[off:off + clen])
        elif op == OP_DATA:
            (dlen,) = struct.unpack_from("<I", patch, pos)
            pos += 4
            rebuilt.extend(patch[pos:pos + dlen])
            pos += dlen
        elif op == OP_ADD:
            off, alen = struct.unpack_from("<II", patch, pos)
            pos += 8
            for j in range(alen):
                rebuilt.append((base[off + j] + patch[pos + j]) & 0xFF)
            pos += alen
        else:
            raise ValueError(f"Unknown opcode: 0x{op:02X}")
    assert len(rebuilt) == nlen
    assert (zlib.crc32(rebuilt) & 0xFFFFFFFF) == ncrc
    assert bytes(rebuilt) == expected_target


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate ZeroTBoot ZDIF v1 star-topology delta patch (Golden Slot 0 -> New).")
    parser.add_argument("golden_img", type=Path, help="Golden Slot 0 baseline firmware image (with ZIMG v1 header)")
    parser.add_argument("new_img", type=Path, help="Target new firmware image (with ZIMG v1 header)")
    parser.add_argument("output", type=Path, help="Output .zdiff patch path")
    args = parser.parse_args()

    base = args.golden_img.read_bytes()
    target = args.new_img.read_bytes()
    patch = generate_patch(base, target)
    verify_patch(base, patch, target)

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(patch)

    ratio = (len(patch) * 100.0 / len(target)) if target else 0.0
    print(f"[ztb_diff] Golden: {args.golden_img} ({len(base)} bytes)")
    print(f"[ztb_diff] New   : {args.new_img} ({len(target)} bytes)")
    print(f"[ztb_diff] Patch : {args.output} ({len(patch)} bytes, {ratio:.1f}% of full image)")
    print("[ztb_diff] Self-verify: PASS (100% byte-exact match)")
    if len(patch) >= len(target):
        print("[ztb_diff] Note: patch is not smaller than full image; prefer full image transfer.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
