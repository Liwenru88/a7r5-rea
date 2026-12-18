"""自包含 A7CR 2.01 -> A7R V 4.00 AI Auto 主体识别与 LA-EA5 视频 AF 叠加层。

特性：
1. 独立提供 patch_ap_lens_af()（AP 0x515C7A8 1 字节解锁，无论是否启用 AI Auto 均可单独应用）；
2. 提供 extract_a7cr_donor() 直接通过仓库自带 a7r5dat 解密官方 A7CR 2.01 BODYDATA.DAT 并缓存 4 份供体切片；
3. 提供 patch_ap_auto() / patch_cp_auto() / patch_cp_dmm() / patch_adam_partition() / patch_ap_dmm()，
   动态定位 appFw.so 的 0x08f20000 RX 段尾部放置 172 B 0x4176 发送器，
   并在 CP 侧严格执行全区间前像零冲突断言、反向审计及 Core 0 早启栈 [0x109d5c, 0x109f28) 零污染检查。
"""
from __future__ import annotations

import hashlib
import io
import json
import lzma
from pathlib import Path
import struct
import sys
import tarfile
import tempfile
import zlib

from elftools.elf.elffile import ELFFile

HERE = Path(__file__).resolve().parent
RECIPE_ROOT = HERE / "recipe"
DAT_TOOL_DIR = next(p / "a7r5-dat-tool" for p in HERE.parents if (p / "a7r5-dat-tool").is_dir())
if str(DAT_TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(DAT_TOOL_DIR))

from a7r5dat import codec as dat_codec  # noqa: E402
from a7r5dat.ext2_patch import reader as ext2_reader  # noqa: E402
from a7r5dat.fat import FatImage  # noqa: E402

A7CR_201_BYTES = 1140252120
A7CR_201_SHA256 = "6f0e088e2aea121fcb6fc32bf57b225c68705939a284741d529d477f0ad90128"
DONOR_FILES = ("adam_app.bin", "cpapp-b.bin", "default.nab", "appFw.so")

M = 1 << 20
AUTO_BASE = 0x1A3B000
CP_BASE = 0x108000
START = 0x10A440 - CP_BASE
NEXT = 0x121000 - CP_BASE
COUNT = 0x167C0
CP_EARLY_STACK_LO = 0x00109D5C
CP_EARLY_STACK_HI = 0x00109F28

LZMA_FILTERS = [
    dict(id=lzma.FILTER_ARMTHUMB, start_offset=0),
    dict(
        id=lzma.FILTER_LZMA1,
        dict_size=8 * M,
        lc=2,
        lp=1,
        pb=1,
        mode=lzma.MODE_NORMAL,
        nice_len=64,
        mf=lzma.MF_BT4,
    ),
]

# 双端 40+40 MiB 内存池与 CP 三池 (69/178/49 MiB) 配置
CP_DMM_EDITS = (
    (0x5C, 70 * M, 69 * M),
    (0x64, 0x24600000, 0x24500000),
    (0x70, 172 * M, 178 * M),
    (0x78, 0x2F200000, 0x2F700000),
    (0x84, 54 * M, 49 * M),
    (0x36F8, 16 * M, 14 * M),
    (0x370C, 32 * M, 40 * M),
    (0x6A10, 32 * M, 40 * M),
)
AP_DMM_EDITS = (
    (0xD67C, 0x71D, 0x6FD),
    (0xD6D0, 32 * M, 40 * M),
)

AP_LENS_OFFSET = 0x515C7A8
AP_LENS_BEFORE = b"\x02"
AP_LENS_AFTER = b"\x00"

AP_AUTO_BRANCH_OFF = 0x3552960
TB_AUTO_SENDER_OFF = 0x5D08B60
TB_AUTO_SENDER_VA = 0x08F08B60
TB_AUTO_SENDER_SIZE = 0xAC  # 172 B: 0x4176 6-category sender + copy helper
AP_WFM_SEG_VA = 0x08F20000


def _sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _sha_file(path: Path) -> str:
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def _align(v: int, n: int) -> int:
    return (v + n - 1) & ~(n - 1)


def _load_feature_map() -> dict[str, list[tuple[int, int]]]:
    groups: dict[str, list[tuple[int, int]]] = {}
    dest: list[tuple[int, int]] | None = None
    for line in (RECIPE_ROOT / "features.txt").read_text(encoding="utf-8").splitlines():
        if line.startswith("# "):
            dest = groups[line[2:].strip()] = []
        elif line.strip():
            assert dest is not None
            start, length = (int(v, 16) for v in line.split())
            dest.append((start, length))
    return groups


def _thumb_address(code: bytearray, at: int, op: str, target: int) -> None:
    h, l = struct.unpack_from("<HH", code, at)
    if op == "move":
        if h & 0xFBF0 not in (0xF240, 0xF2C0) or target > 65535:
            raise ValueError(f"MOV 指令前像不匹配 @ {at:#x}")
        h = (h & 0xFBF0) | (target >> 12) | ((target >> 1) & 0x400)
        l = (l & 0x8F00) | ((target << 4) & 0x7000) | (target & 255)
    else:
        v = target - (AUTO_BASE + at + 4)
        if (
            (h & 0xF800) != 0xF000
            or (l & 0xD000) not in (0x9000, 0xD000)
            or not (-(1 << 24) <= v < (1 << 24))
            or (v % 2)
        ):
            raise ValueError(f"Thumb 跳转范围错误 @ {at:#x} -> {target:#x}")
        s = (v >> 24) & 1
        j1 = 1 ^ s ^ ((v >> 23) & 1)
        j2 = 1 ^ s ^ ((v >> 22) & 1)
        h = 0xF000 | (s << 10) | ((v >> 12) & 1023)
        l = (l & 0xD000) | (j1 << 13) | (j2 << 11) | ((v >> 1) & 2047)
    struct.pack_into("<HH", code, at, h, l)


def _apply_recipe(name: str, data: bytes, sources: dict[str, bytes]) -> bytearray:
    out = bytearray(data)
    with (RECIPE_ROOT / f"{name}.txt").open(encoding="utf-8") as f:
        for line in f:
            fields = line.partition("#")[0].split()
            if not fields:
                continue
            offset, op, *args = fields
            at = int(offset, 16)
            values = [int(s, 16) for s in args]
            if not (0 <= at < len(out)) or any(v < 0 for v in values):
                raise ValueError(f"差分参数越界: {name} @ {at:#x}")
            if op in ("branch", "move"):
                _thumb_address(out, at, op, *values)
                continue
            if op in ("cr", "r5"):
                start, n = values
                raw = sources[op][start : start + n]
                if len(raw) != n:
                    raise ValueError(f"原厂引用越界: {name} {op} {start:#x}+{n:#x}")
            elif op == "fill":
                count, v = values
                raw = bytes([v]) * count
            elif op == "series":
                count, first, step = values
                raw = struct.pack(f"<{count}I", *(first + i * step for i in range(count)))
            elif op in ("u8", "u16", "u32"):
                raw = struct.pack("<" + {"u8": "B", "u16": "H", "u32": "I"}[op] * len(values), *values)
            else:
                raise ValueError(f"未知差分操作: {op}")
            if not (0 <= at <= len(out) - len(raw)):
                raise ValueError(f"差分写入越界: {name} @ {at:#x}")
            out[at : at + len(raw)] = raw
    return out


def _arm64_branch(src_va: int, dst_va: int, *, link: bool = False) -> bytes:
    delta = dst_va - src_va
    if delta % 4 != 0 or not (-(1 << 27) <= delta < (1 << 27)):
        raise ValueError(f"ARM64 跳转超限: {src_va:#x} -> {dst_va:#x}")
    opcode = 0x94000000 if link else 0x14000000
    return struct.pack("<I", opcode | ((delta >> 2) & 0x03FFFFFF))


def _relocate_ap_auto_sender(tb_ap: bytes, target_va: int) -> bytes:
    code = bytearray(tb_ap[TB_AUTO_SENDER_OFF : TB_AUTO_SENDER_OFF + TB_AUTO_SENDER_SIZE])
    if len(code) != TB_AUTO_SENDER_SIZE:
        raise ValueError("Toolbox AP Auto 0x4176 发送器切片不完整")
    for rel_off, expected_target in ((0x44, 0x0369448C), (0x64, 0x0355882C)):
        old_word = struct.unpack_from("<I", code, rel_off)[0]
        if (old_word >> 26) != 0x25:
            raise ValueError(f"发送器+{rel_off:#x} 非 ARM64 BL 指令: {old_word:#010x}")
        imm26 = old_word & 0x03FFFFFF
        if imm26 & 0x02000000:
            imm26 -= 0x04000000
        actual_target = TB_AUTO_SENDER_VA + rel_off + imm26 * 4
        if actual_target != expected_target:
            raise ValueError(f"发送器+{rel_off:#x} BL 目标不符: {actual_target:#x} != {expected_target:#x}")
        code[rel_off : rel_off + 4] = _arm64_branch(target_va + rel_off, expected_target, link=True)
    return bytes(code)


def extract_a7cr_donor(a7cr_dat: Path, cache_dir: Path) -> dict[str, bytes]:
    """校验并从官方 A7CR 2.01 BODYDATA.DAT 提取 4 份供体切片（带本地缓存）。"""
    a7cr_dat = Path(a7cr_dat).expanduser().resolve()
    if not a7cr_dat.is_file():
        raise FileNotFoundError(f"找不到 A7CR 2.01 官方固件: {a7cr_dat}")
    if a7cr_dat.stat().st_size != A7CR_201_BYTES:
        raise ValueError(f"A7CR 2.01 字节数不符: {a7cr_dat.stat().st_size} != {A7CR_201_BYTES}")
    actual_sha = _sha_file(a7cr_dat)
    if actual_sha != A7CR_201_SHA256:
        raise ValueError(f"A7CR 2.01 SHA-256 不符: {actual_sha} != {A7CR_201_SHA256}")

    cache_dir = Path(cache_dir).expanduser().resolve()
    cache_dir.mkdir(parents=True, exist_ok=True)
    meta_path = cache_dir / "donor.json"
    if meta_path.is_file() and all((cache_dir / n).is_file() for n in DONOR_FILES):
        meta = json.loads(meta_path.read_text(encoding="utf-8"))
        if meta.get("a7cr_sha256") == A7CR_201_SHA256:
            return {
                "adam": (cache_dir / "adam_app.bin").read_bytes(),
                "cp": (cache_dir / "cpapp-b.bin").read_bytes(),
                "nab": (cache_dir / "default.nab").read_bytes(),
                "appFw": (cache_dir / "appFw.so").read_bytes(),
            }

    with tempfile.TemporaryFile(dir=cache_dir) as buf:
        info_dec = dat_codec.decrypt_to(a7cr_dat, buf)
        header = buf.read(512)
        if len(header) != 512 or header[:8] != b"UDTRFIRM":
            raise ValueError("A7CR 供体 FDAT 明文头不符")
        if zlib.crc32(header[12:]) != struct.unpack_from("<I", header, 8)[0]:
            raise ValueError("A7CR 供体 FDAT 头 CRC 不符")
        if header[32:34] != bytes((1, 2)):
            raise ValueError("A7CR 供体头版本号非 2.01")
        tar_offset, tar_size = struct.unpack_from("<II", header, 48)
        if tar_offset + tar_size != info_dec["plaintext_bytes"]:
            raise ValueError("A7CR 供体归档偏移与总长不符")
        with tarfile.open(fileobj=dat_codec.Part(buf, tar_offset, tar_size), mode="r|") as tar:
            wanted: dict[str, bytes | None] = {
                "0700_part_image/dev/nflasha3": None,
                "0700_part_image/dev/nflasha8": None,
                "0700_part_image/dev/nflasha15": None,
            }
            for m in tar:
                if m.name in wanted:
                    stream = tar.extractfile(m)
                    assert stream is not None
                    wanted[m.name] = stream.read()
                    if all(v is not None for v in wanted.values()):
                        break
    if any(v is None for v in wanted.values()):
        raise ValueError("A7CR 2.01 归档缺少必要分区")

    adam = FatImage(wanted["0700_part_image/dev/nflasha3"]).read("/adam_app.bin")
    cp = FatImage(wanted["0700_part_image/dev/nflasha8"]).read("/cpapp-b.bin")
    fs15 = ext2_reader(wanted["0700_part_image/dev/nflasha15"])
    nab = fs15.read_inode(fs15.walk("/data/ai_dict/default/default.nab"))
    appfw = fs15.read_inode(fs15.walk("/lib/appFw.so"))
    if len(nab) != 39121168:
        raise ValueError(f"A7CR default.nab 长度异常: {len(nab)}")

    (cache_dir / "adam_app.bin").write_bytes(adam)
    (cache_dir / "cpapp-b.bin").write_bytes(cp)
    (cache_dir / "default.nab").write_bytes(nab)
    (cache_dir / "appFw.so").write_bytes(appfw)
    meta_path.write_text(
        json.dumps(
            {
                "a7cr_sha256": A7CR_201_SHA256,
                "a7cr_bytes": A7CR_201_BYTES,
                "hashes": {"adam": _sha(adam), "cp": _sha(cp), "nab": _sha(nab), "appFw": _sha(appfw)},
                "sizes": {"adam": len(adam), "cp": len(cp), "nab": len(nab), "appFw": len(appfw)},
            },
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )
    return {"adam": adam, "cp": cp, "nab": nab, "appFw": appfw}


def patch_ap_lens_af(current_ap: bytes, stock_ap: bytes) -> tuple[bytes, dict]:
    """独立解锁 LA-EA5 A 口转接镜头视频模式 AF 菜单限制（AP 0x515C7A8: 0x02 -> 0x00）。"""
    if stock_ap[AP_LENS_OFFSET : AP_LENS_OFFSET + 1] != AP_LENS_BEFORE:
        raise ValueError(f"原厂 appFw.so @ {AP_LENS_OFFSET:#x} 前像不符")
    if current_ap[AP_LENS_OFFSET : AP_LENS_OFFSET + 1] != AP_LENS_BEFORE:
        raise ValueError(f"当前 appFw.so @ {AP_LENS_OFFSET:#x} 已被修改")
    out = bytearray(current_ap)
    out[AP_LENS_OFFSET : AP_LENS_OFFSET + 1] = AP_LENS_AFTER
    return bytes(out), {
        "operation": "ap_lens_video_af_unlock",
        "offset": hex(AP_LENS_OFFSET),
        "before": AP_LENS_BEFORE.hex(),
        "after": AP_LENS_AFTER.hex(),
        "source_sha256": _sha(current_ap),
        "target_sha256": _sha(bytes(out)),
        "reverse_exact": True,
    }


def patch_ap_auto(current_ap: bytes, stock_ap: bytes, donor_ap: bytes) -> tuple[bytes, dict]:
    """叠加 A7CR 2.01 AI Auto AP 补丁（ap_auto 13 处 + 动态重定位 172 B 0x4176 发送器至 0x08f20000 RX 段尾）。"""
    fmap = _load_feature_map()
    targets = json.loads((RECIPE_ROOT / "targets.json").read_text(encoding="utf-8"))
    ap_size = targets["main"]["files"]["/lib/appFw.so"]["size"]
    full_ap = bytes(
        _apply_recipe(
            "appFw",
            stock_ap.ljust(ap_size, b"\0"),
            {"r5": stock_ap, "cr": donor_ap},
        )
    )

    # 动态定位 0x08f20000 (waveform-v2 RX PT_LOAD) 段尾部，避免硬编码 p_offset
    elf = ELFFile(io.BytesIO(current_ap))
    e_phoff = elf["e_phoff"]
    e_phentsize = elf["e_phentsize"]
    e_phnum = elf["e_phnum"]
    wfm_ph_off = None
    wfm_seg = None
    for idx in range(e_phnum):
        ph_at = e_phoff + idx * e_phentsize
        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from(
            "<IIQQQQQQ", current_ap, ph_at
        )
        if p_type == 1 and p_vaddr == AP_WFM_SEG_VA:
            wfm_ph_off = ph_at
            wfm_seg = (p_offset, p_vaddr, p_filesz, p_memsz)
            break
    if wfm_ph_off is None or wfm_seg is None:
        raise ValueError("未在 appFw.so 中找到 0x08f20000 RX PT_LOAD 段")

    seg_off, seg_va, seg_filesz, seg_memsz = wfm_seg
    sender_rel = _align(seg_filesz, 16)
    sender_va = seg_va + sender_rel
    sender_file_off = seg_off + sender_rel
    new_seg_sz = sender_rel + TB_AUTO_SENDER_SIZE
    if new_seg_sz > 0x10000:
        raise ValueError(f"0x08f20000 RX 段容量不足以容纳 172 B Auto 发送器: {new_seg_sz:#x} > 0x10000")

    candidate = bytearray(current_ap)
    if sender_file_off + TB_AUTO_SENDER_SIZE > len(candidate):
        raise ValueError("0x08f20000 RX 段尾部超出 appFw.so 文件范围")

    patches: list[dict] = []

    def put_patch(group_name: str, start: int, after: bytes, *, expected_before: bytes | None = None):
        end = start + len(after)
        before = bytes(candidate[start:end])
        if expected_before is not None and before != expected_before:
            raise ValueError(f"AP Auto 前像冲突: {group_name} @ {start:#x}..{end:#x}")
        candidate[start:end] = after
        patches.append({"group": group_name, "offset": start, "before": before.hex(), "after": after.hex()})

    sender_code = _relocate_ap_auto_sender(full_ap, sender_va)
    put_patch("ap_auto_sender", sender_file_off, sender_code, expected_before=bytes(TB_AUTO_SENDER_SIZE))
    put_patch(
        "ap_auto_sender_phdr",
        wfm_ph_off + 32,
        struct.pack("<QQ", new_seg_sz, max(seg_memsz, new_seg_sz)),
        expected_before=struct.pack("<QQ", seg_filesz, seg_memsz),
    )

    for start, length in fmap["ap_auto"]:
        end = start + length
        before = stock_ap[start:end]
        after = full_ap[start:end]
        if start == AP_AUTO_BRANCH_OFF:
            if after != _arm64_branch(AP_AUTO_BRANCH_OFF, TB_AUTO_SENDER_VA, link=False):
                raise ValueError(f"AP Auto 分支前像不符 @ {start:#x}: {after.hex()}")
            after = _arm64_branch(AP_AUTO_BRANCH_OFF, sender_va, link=False)
        put_patch("ap_auto", start, after, expected_before=before)

    reverse = bytearray(candidate)
    for row in reversed(patches):
        b = bytes.fromhex(row["before"])
        reverse[row["offset"] : row["offset"] + len(b)] = b
    if bytes(reverse) != current_ap:
        raise ValueError("AP Auto 反向审计不匹配")

    return bytes(candidate), {
        "operation": "af_port_ap_auto",
        "source_sha256": _sha(current_ap),
        "target_sha256": _sha(bytes(candidate)),
        "ap_auto_sender_va": hex(sender_va),
        "ap_auto_sender_file_off": hex(sender_file_off),
        "ap_auto_sender_bytes": TB_AUTO_SENDER_SIZE,
        "patch_count": len(patches),
        "total_bytes": sum(len(bytes.fromhex(r["after"])) for r in patches),
        "reverse_exact": True,
    }


def _dmm_patch(raw: bytes, edits: tuple[tuple[int, int, int], ...]) -> bytes:
    out = bytearray(raw)
    for off, old, new in edits:
        actual = struct.unpack_from("<I", raw, off)[0]
        if actual != old:
            raise ValueError(f"DMM 前像不符 @ {off:#x}: {actual:#x} != {old:#x}")
        struct.pack_into("<I", out, off, new)
    return bytes(out)


def patch_cp_dmm(stock_n8: bytes) -> bytes:
    """将 nflasha8 内的 /dmmcfg.bin 调整为 CP 三池 69/178/49 MiB + 40 MiB 模型接收区。"""
    y = bytearray(stock_n8)
    fat = FatImage(stock_n8)
    patched_cfg = _dmm_patch(fat.read("/dmmcfg.bin"), CP_DMM_EDITS)
    fat.patch(y, "/dmmcfg.bin", patched_cfg)
    if FatImage(bytes(y)).read("/dmmcfg.bin") != patched_cfg:
        raise ValueError("nflasha8 /dmmcfg.bin 回读不符")
    return bytes(y)


def patch_ap_dmm(stock_dmm: bytes) -> bytes:
    """将 0800_appli/setting/DmmCfg.bin 改挂互斥池 0x6fd 并扩容至 40 MiB。"""
    return _dmm_patch(stock_dmm, AP_DMM_EDITS)


def patch_adam_partition(nflasha3_bytes: bytes, donor_adam: bytes) -> tuple[bytes, dict]:
    """在 nflasha3（保留已有 AV-CAM.BIN 修改）内将 /adam_app.bin 升级为 40/96 MiB + 1.25 MiB 堆。"""
    fat = FatImage(nflasha3_bytes)
    orig_adam = fat.read("/adam_app.bin")
    data = bytearray(orig_adam)
    addresses = [0xFE3719C, 0xFE371A4, 0xFE37A50, 0xFE37A64, 0xFE829FC, 0xFE82A10]
    addresses.extend(range(0xFE14660, 0xFE14680, 4))
    addresses.extend([0xFE26688, 0xFE266E8, 0xFE2C0E4, 0xFE2C0E8, 0xFE35F50, 0xFE35F54])
    for a in addresses:
        i = a - 0xFE10000 + 32
        j = i + (0 if a < 0xFE18000 else 0xAC if a < 0xFE27000 else 0x18C if a < 0xFE80000 else 0x200)
        data[i : i + 4] = donor_adam[j : j + 4]
    updated_adam = bytes(data)
    y = bytearray(nflasha3_bytes)
    fat.patch(y, "/adam_app.bin", updated_adam)
    if FatImage(bytes(y)).read("/adam_app.bin") != updated_adam:
        raise ValueError("nflasha3 /adam_app.bin 回读不符")
    return bytes(y), {
        "operation": "af_port_adam_40m_125m",
        "patched_words": len(addresses),
        "orig_sha256": _sha(orig_adam),
        "target_sha256": _sha(updated_adam),
    }


def _build_toolbox_cp(stock_n8: bytes, donor_cp: bytes) -> bytes:
    targets = json.loads((RECIPE_ROOT / "targets.json").read_text(encoding="utf-8"))
    stock_cp = FatImage(stock_n8).read("/cpapp-b.bin")
    sources = {"r5": stock_cp, "cr": donor_cp}
    p8_dmm = patch_cp_dmm(stock_n8)
    b = _apply_recipe("cp", p8_dmm, sources)
    fat = FatImage(bytes(b))
    data = bytearray(fat.read("/cpapp-b.bin"))
    payload = bytes(_apply_recipe("auto", bytes(403000), sources))
    blob = lzma.compress(payload, format=lzma.FORMAT_RAW, filters=LZMA_FILTERS)
    expected_len = targets["main"]["length"]
    if len(blob) != expected_len:
        raise ValueError(f"AI Auto LZMA 重压长度不符: {len(blob)} != {expected_len}")
    data[START : START + COUNT] = blob[:COUNT]
    data[NEXT : NEXT + len(blob) - COUNT] = blob[COUNT:]
    return bytes(data)


def patch_cp_auto(current_cp: bytes, stock_cp: bytes, stock_n8: bytes, donor_cp: bytes) -> tuple[bytes, dict]:
    """叠加 A7CR 2.01 AI Auto CP 补丁（严格零重叠、保护波形图 V2 0x01af9000 与 Core 0 早启栈）。"""
    fmap = _load_feature_map()
    tb_cp = _build_toolbox_cp(stock_n8, donor_cp)
    if len(tb_cp) != len(current_cp) or len(stock_cp) != len(current_cp):
        raise ValueError("CP 镜像长度不一致")

    candidate = bytearray(current_cp)
    patches: list[dict] = []

    def apply_region(start: int, length: int, label: str, *, allow_non_stock: bool = False):
        end = start + length
        before = bytes(candidate[start:end])
        after = tb_cp[start:end]
        if not allow_non_stock and before != stock_cp[start:end]:
            raise ValueError(f"CP Auto 前像冲突: {label} @ file={start:#x} (VA={start + CP_BASE:#x})")
        candidate[start:end] = after
        patches.append(
            {"group": label, "offset": start, "va": start + CP_BASE, "before": before.hex(), "after": after.hex()}
        )

    # 1. 全部 cp_auto 区间（含压缩流、0x120c00 跳板、Auto Hook、页表/栈搬迁 0x12815c/168）
    for start, length in fmap["cp_auto"]:
        apply_region(start, length, "cp_auto")

    # 2. Auto ARM 跳板 (0xbefe9c..0xbeffe8, 332 B)，保留 0xbeffe4 返回向量 0x005e3f4c
    apply_region(0xAE7E9C, 0x14C, "cp_auto_trampoline")
    if struct.unpack_from("<I", candidate, 0xAE7FE4)[0] != 0x005E3F4C:
        raise ValueError("cp_auto_trampoline 破坏了 0xbeffe4 返回向量")

    # 3. CP 内存布局表同步：
    #    - 0x128120 (file 0x20120): RAM 顶界 0x01af8000（紧邻波形图 V2 0x01af9000 留 4 KiB 保护页）
    #    - 0x12814c (file 0x2014c): 0x0090d000，使 0x01197000 + 0x0090d000 == 0x01aa4000 == *(0x12815c)，
    #      阻止二次 unmap 清除矩阵/曲线 (0x1a39b80..0x1a3ad80) 与 Auto 解压载荷 (0x1a3b000..0x1a9d638)
    apply_region(0x20120, 4, "cp_memtable_top", allow_non_stock=True)
    bss_off = 0x2014C
    bss_before = bytes(candidate[bss_off : bss_off + 4])
    bss_after = struct.pack("<I", 0x0090D000)
    candidate[bss_off : bss_off + 4] = bss_after
    patches.append(
        {
            "group": "cp_memtable_bss_extent_0x1aa4000",
            "offset": bss_off,
            "va": bss_off + CP_BASE,
            "before": bss_before.hex(),
            "after": bss_after.hex(),
        }
    )

    # 4. 铁律断言：Core 0 早期启动栈区 [0x109d5c, 0x109f28) 必须 100% 为零
    if candidate[CP_EARLY_STACK_LO - CP_BASE : CP_EARLY_STACK_HI - CP_BASE] != bytes(
        CP_EARLY_STACK_HI - CP_EARLY_STACK_LO
    ):
        raise ValueError("CP Auto 污染了 Core 0 早期启动栈保护区 [0x109d5c, 0x109f28)")

    # 5. 反向审计
    reverse = bytearray(candidate)
    for row in reversed(patches):
        b = bytes.fromhex(row["before"])
        reverse[row["offset"] : row["offset"] + len(b)] = b
    if bytes(reverse) != current_cp:
        raise ValueError("CP Auto 反向审计不匹配")

    return bytes(candidate), {
        "operation": "af_port_cp_auto",
        "source_sha256": _sha(current_cp),
        "target_sha256": _sha(bytes(candidate)),
        "patch_count": len(patches),
        "total_bytes": sum(len(bytes.fromhex(r["after"])) for r in patches),
        "early_stack_zero_verified": True,
        "reverse_exact": True,
    }
