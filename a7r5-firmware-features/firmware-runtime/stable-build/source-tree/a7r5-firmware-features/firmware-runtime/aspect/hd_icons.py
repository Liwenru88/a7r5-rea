"""融合 F01–F24 高清菜单/取景图标、6 档画幅图标与 18 项原厂字形回放像素图标构建器。"""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import struct
import sys

HERE = Path(__file__).resolve().parent
RUNTIME_DIR = HERE.parent
FEATURES_DIR = RUNTIME_DIR.parent
ASPECT_SRC = FEATURES_DIR / "photo-aspect-ratios" / "src"

for _p in (str(RUNTIME_DIR), str(ASPECT_SRC)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

from icon_codec import native_lz77_stream  # noqa: E402
import build_resources as aspect_res  # noqa: E402

ART_PATH = HERE / "hd_icons_art.json"
INK = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ@#"

# 18 项回放像素图标对应原厂 00/01 图库索引（元组表示双数字拼接），覆盖 6 档画幅 × (L/M/S)。
MP_SPECS = (
    (0x26ED, 0x21CD),
    0x2EA6,
    0x189E,
    0x26ED,
    0x2EA6,
    0x26F6,
    0x26EF,
    0x21CD,
    0x126B,
    (0x1D45, 0x21CC),
    0x558,
    0x557,
    (0x1D45, 0x21CC),
    0x558,
    0x557,
    0x1D44,
    0x21CC,
    0x271A,
)

HEADER = bytes.fromhex("757864070000000008000000")


def _records(data: bytes):
    count = struct.unpack_from("<I", data, 12)[0] // 4097
    base = (16 + count * 2 + 3) & ~3
    for i in range(count):
        p = struct.unpack_from("<H", data, 16 + i * 2)[0]
        if p == 0xFFFF:
            continue
        at = base + 4 * p
        tag, f, w, h = struct.unpack_from("<IIHH", data, at)
        if (tag & 0x1FFF) != i:
            raise ValueError(f"图标索引错配: {tag:#x} vs {i:#x}")
        field = 32 if f & 0x8000000 else 12
        n, o = struct.unpack_from("<II", data, at + field)
        t = at + 4 + o
        if t + n > len(data):
            raise ValueError(f"图标载荷越界: {i:#x}")
        yield tag & 0xFFFF, (at, field, t, w, h, data[t : t + n])


def _decode_block(data: bytes, pos: int) -> tuple[int, bytes]:
    if data[pos] != 0xF0:
        raise ValueError(f"图标 LZ77 块类型异常: {data[pos]:#x}")
    pos += 1
    out = bytearray()
    while True:
        flags = data[pos]
        pos += 1
        for i in range(8):
            if flags & (1 << i):
                value = struct.unpack_from(">H", data, pos)[0]
                pos += 2
                if not value:
                    return pos, bytes(out)
                back = value & 4095
                if not (0 < back <= len(out)):
                    raise ValueError("图标回溯越界")
                n = (*range(3, 17), 32, 64)[value >> 12]
                for _ in range(n):
                    out.append(out[-back])
            else:
                out.append(data[pos])
                pos += 1
            if len(out) > 4096:
                raise ValueError("图标解压缩块超 4096 B")


def decode_pixels(stream: bytes) -> bytes:
    pos = 0
    result = bytearray()
    while pos < len(stream):
        pos, blk = _decode_block(stream, pos)
        result.extend(blk)
    return bytes(result)


def _compose_mp(spec, stock_fn, orientation: int) -> bytes:
    if isinstance(spec, int):
        return stock_fn(spec)
    left, right = [struct.unpack("<1536H", stock_fn(i)) for i in spec]

    def edges(bitmap):
        prev = False
        xs = []
        for x in range(48):
            active = any((v >> 12) >= 9 and (v & 15) == 15 for v in bitmap[x::48])
            if active != prev:
                xs.append(x)
            prev = active
        return xs[:3]

    start, end, next_digit = edges(left)
    _, last, second = edges(right)
    delta = second - (2 if orientation == 32 and next_digit - end <= 2 else 3) - end
    result = [v if i % 48 >= max(second - 2, last + 1) else 0 for i, v in enumerate(right)]
    for y in range(32):
        for x in range(max(0, start - 2), min(48, end + 2, next_digit - 1)):
            if 0 <= x + delta < 48:
                i = y * 48 + x
                s, d = left[i], result[i + delta]
                if (s & 15) and (s & 15, s >> 12) > (d & 15, d >> 12):
                    result[i + delta] = s
    return struct.pack("<1536H", *result)


def _paint_art(row, stock_fn) -> bytes:
    w, h, template, colors, lines = row
    out = bytearray(stock_fn(template)) if template else bytearray(2 * w * h)
    if len(out) != 2 * w * h or len(lines) != h:
        raise ValueError(f"画稿尺寸不符: {w}x{h}")
    palette = {k: bytes.fromhex(v)[::-1] for k, v in zip(INK, colors)}
    for y, line in enumerate(lines):
        if len(line) > w:
            raise ValueError("画稿行宽越界")
        for x, ch in enumerate(line):
            if ch != ".":
                p = 2 * (w * y + x)
                out[p : p + 2] = palette[ch]
    return bytes(out)


def build_hd_uxc(bank0: bytes, bank1: bytes, orientation: int) -> tuple[bytes, dict]:
    """基于原厂 image_00/01 图库生成含 F01–F24 高清图标 + 6 档画幅 + 18 项原厂数字回放图标的 UXC。"""
    if orientation not in (23, 32):
        raise ValueError(f"不支持的图库方向: {orientation}")
    if bank0[:12] != HEADER:
        raise ValueError("原厂 UXC 头部不符")
    packed = struct.unpack_from("<I", bank0, 12)[0]
    orig_count = packed & 0x1FFF
    if orig_count != 0x1EA4 or packed != (orig_count | (orig_count << 12)):
        raise ValueError(f"原厂 UXC 槽数不符: {orig_count:#x}")

    art_all = json.loads(ART_PATH.read_text(encoding="utf-8"))
    art_ori = art_all["orientations"][str(orientation)]
    groups = art_ori["groups"]
    drawings = art_ori["drawings"]

    old = dict(_records(bank0))
    other = dict(_records(bank1))

    def stock(idx: int) -> bytes:
        src = other if idx >= 8192 else old
        return decode_pixels(src[idx][5])

    # 收集所有要新增的槽位：(index, w, h, raw_rgba4444_bytes)
    entries: list[tuple[int, int, int, bytes]] = []
    # 1. F01–F24 高清图标 (0x1EA4..0x1ED3, 48 项, 70x35)
    for i, key in enumerate(groups["f01_24"]):
        entries.append((0x1EA4 + i, 70, 35, _paint_art(drawings[key], stock)))
    # 2. 6 档画幅小图标 (0x1E8A..0x1E8F, 76x40)：前 4 档高清 + 后 2 档本地渲染
    for i in range(4):
        entries.append((0x1E8A + i, 76, 40, _paint_art(drawings[groups["aspect_small4"][i]], stock)))
    for i in (4, 5):
        entries.append((0x1E8A + i, 76, 40, aspect_res.pixels(aspect_res.LABELS[i], 0, 76, 40)))
    # 3. 6 档画幅菜单双态图标 (0x1E90..0x1E9B, 70x60)：前 4 档高清 + 后 2 档本地渲染
    for i in range(8):
        entries.append((0x1E90 + i, 70, 60, _paint_art(drawings[groups["aspect_menu8"][i]], stock)))
    for i in (4, 5):
        for variant in (0, 1):
            entries.append((0x1E90 + 2 * i + variant, 70, 60, aspect_res.pixels(aspect_res.LABELS[i], variant, 70, 60)))
    # 4. 6 档回放画幅徽章 (0x1EF0..0x1EF5, 47x32)：前 4 档高清 + 后 2 档本地渲染
    for i in range(4):
        entries.append((0x1EF0 + i, 47, 32, _paint_art(drawings[groups["aspect_play4"][i]], stock)))
    for i in (4, 5):
        entries.append((0x1EF0 + i, 47, 32, aspect_res.pixels(aspect_res.LABELS[i], 0, 47, 32)))
    # 5. 18 项原厂数字拼接回放像素图标 (0x1F00..0x1F11, 48x32)
    for i, spec in enumerate(MP_SPECS):
        entries.append((0x1F00 + i, 48, 32, _compose_mp(spec, stock, orientation)))

    new_count = 0x1F00 + len(MP_SPECS)  # 0x1F12
    old_base = (16 + orig_count * 2 + 3) & ~3
    new_base = (16 + new_count * 2 + 3) & ~3
    shift = new_base - old_base
    boundary = min(v[2] for v in old.values())
    extra_desc = 20 * len(entries)

    for index, _, _, _ in entries:
        if index < orig_count and index in old:
            raise ValueError(f"目标图标槽已被原厂占用: {index:#x}")

    out = bytearray(
        bank0[:old_base]
        + b"\xff" * shift
        + bank0[old_base:boundary]
        + bytes(extra_desc)
        + bank0[boundary:]
    )
    struct.pack_into("<I", out, 12, new_count | (new_count << 12))
    for at, field, payload_at, _, _, _ in old.values():
        struct.pack_into("<I", out, at + shift + field + 4, payload_at + extra_desc - at - 4)

    desc_at = boundary + shift
    for index, w, h, raw_px in entries:
        stream = native_lz77_stream(raw_px)
        payload_off = len(out)
        out.extend(stream)
        out.extend(bytes((-len(out)) % 4))
        ptr = (desc_at - new_base) // 4
        if not (0 <= ptr < 0xFFFF):
            raise ValueError(f"图标描述符偏移越界: {index:#x}")
        struct.pack_into("<H", out, 16 + 2 * index, ptr)
        struct.pack_into(
            "<IIHHII",
            out,
            desc_at,
            0x1A000000 + index,
            0xC0000000,
            w,
            h,
            len(stream),
            payload_off - desc_at - 4,
        )
        desc_at += 20

    result = bytes(out)
    # 闭环自检：解码验证全部新增槽位
    verified = dict(_records(result))
    for index, w, h, raw_px in entries:
        rec = verified.get(index)
        if rec is None or rec[3] != w or rec[4] != h:
            raise ValueError(f"新增图标回读元数据不符: {index:#x}")
        if decode_pixels(rec[5]) != raw_px:
            raise ValueError(f"新增图标 LZ77 解码回读不一致: {index:#x}")

    proof = {
        "orientation": orientation,
        "orig_bytes": len(bank0),
        "target_bytes": len(result),
        "added_icons": len(entries),
        "f01_24_hd": 48,
        "aspect_icons": 24,
        "mp_playback_native_icons": len(MP_SPECS),
        "target_sha256": hashlib.sha256(result).hexdigest(),
        "roundtrip_verified": True,
    }
    return result, proof
