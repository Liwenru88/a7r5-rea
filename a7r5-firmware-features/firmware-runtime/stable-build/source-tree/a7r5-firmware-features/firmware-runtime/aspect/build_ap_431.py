"""构建稳定版自定义纵横比 AP 代码并集成到 appFw.so。"""

from __future__ import annotations

import hashlib
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
FEATURES_DIR = HERE.parent.parent
ASPECT_SRC = FEATURES_DIR / "photo-aspect-ratios" / "src"

if str(ASPECT_SRC) not in sys.path:
    sys.path.insert(0, str(ASPECT_SRC))

import build_ap as base_ap  # noqa: E402

CLANG = shutil.which("clang", path="/opt/homebrew/opt/llvm/bin:/usr/bin:/bin") or "/opt/homebrew/opt/llvm/bin/clang"
LD = shutil.which("ld.lld", path="/opt/homebrew/opt/lld/bin:/opt/homebrew/opt/llvm/bin:/usr/bin:/bin") or "/opt/homebrew/opt/lld/bin/ld.lld"

STOCK_GUIDE_RECT_DRAW = 0x182DA28
STOCK_GRID_DRAW_FIRST = 0x1841AC4
AP_GRID_HOOK_VA = 0x1841F70
AP_GRID_HOOK_PREIMAGE = bytes.fromhex("d5feff97")

AP_SOURCES_431 = [
    HERE / "ap_transport_431.S",
    ASPECT_SRC / "ap_menu.S",
    ASPECT_SRC / "ap_menu.c",
    ASPECT_SRC / "ap_state.c",
    HERE / "ap_persist_431.c",
    HERE / "ap_guide_431.S",
    HERE / "ap_guide_431.c",
    ASPECT_SRC / "geometry.c",
    ASPECT_SRC / "playback.S",
    ASPECT_SRC / "ap_zoom.S",
    ASPECT_SRC / "ap_playback_info.S",
]


def _make_linker_script(work: Path, shift: int) -> Path:
    source = (ASPECT_SRC / "ap.ld").read_text(encoding="utf-8")
    if shift:
        source = re.sub(
            r"0x8f[01][0-9a-f]{4}",
            lambda m: hex(int(m[0], 16) + shift),
            source,
        )
    if "stock_guide_rect_draw" not in source:
        source = source.rstrip() + f"\nstock_guide_rect_draw = 0x{STOCK_GUIDE_RECT_DRAW:x};\n"
    if "stock_grid_draw_first" not in source:
        source = source.rstrip() + f"\nstock_grid_draw_first = 0x{STOCK_GRID_DRAW_FIRST:x};\n"
    out = work / "aspect-ap-431.ld"
    out.write_text(source, encoding="utf-8")
    return out


def compile_ap_431(work: Path, raw: bytes, *, source_sha: str | None = None) -> tuple[bytes, Path]:
    expected_sha = base_ap.SOURCE if source_sha is None else source_sha
    actual_sha = hashlib.sha256(raw).hexdigest()
    if actual_sha != expected_sha:
        raise SystemExit(f"意外的 appFw.so SHA-256: {actual_sha} != {expected_sha}")

    work.mkdir(parents=True, exist_ok=True)
    base_ap.generate(work)
    existing = base_ap.layout(raw, expected_sha)
    shift = existing[5] if existing and len(existing) > 5 else 0
    linker = _make_linker_script(work, shift)

    if existing:
        hooks = [
            f"-Wl,--defsym={key}={hex(value)}"
            for key, value in zip(("prior_register", "prior_icon", "prior_icon_alt"), existing[2:])
        ]
    else:
        hooks = [
            "-DR5_ASPECT_STOCK",
            "-Wl,--defsym=prior_register=0x1c91e94",
            "-Wl,--defsym=prior_icon=r5_aspect_stock_icon",
            "-Wl,--defsym=prior_icon_alt=r5_aspect_stock_icon_alt",
        ]

    row_file = work / "aspect-ap-rows.bin"
    row_file.write_bytes(base_ap.rows(raw))
    assembly = work / "aspect-ap-rows.S"
    assembly.write_text(
        '.section .rodata.rows,"a"\n.balign 8\n'
        ".global r5_aspect_rows\nr5_aspect_rows:\n"
        f".incbin {json.dumps(str(row_file.resolve()))}\n",
        encoding="utf-8",
    )

    elf = work / "aspect-ap-431.elf"
    objs: list[str] = []
    common_flags = [
        CLANG,
        "--target=aarch64-none-elf",
        "-Oz",
        "-ffreestanding",
        "-fno-builtin",
        "-fno-stack-protector",
        "-mno-outline-atomics",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I",
        str(work),
        "-I",
        str(ASPECT_SRC),
    ]
    for src in [*AP_SOURCES_431, assembly]:
        obj = work / f"{src.name}.o"
        extra: list[str] = []
        if src.suffix == ".c":
            extra.append("-mgeneral-regs-only")
        elif existing is None:
            extra.extend(hooks[:1])
        subprocess.run(
            [*common_flags, *extra, "-c", str(src), "-o", str(obj)],
            check=True,
        )
        objs.append(str(obj))

    subprocess.run(
        [
            CLANG,
            "--target=aarch64-none-elf",
            "-nostdlib",
            f"--ld-path={LD}",
            "-Wl,--build-id=none",
            f"-Wl,-T,{linker}",
            *(h for h in hooks if h.startswith("-Wl,")),
            *objs,
            "-o",
            str(elf),
        ],
        check=True,
    )
    return elf.read_bytes(), elf


def patch_ap_431(raw: bytes, work: Path, *, source_sha: str | None = None) -> tuple[bytes, Path, dict]:
    expected_sha = hashlib.sha256(raw).hexdigest() if source_sha is None else source_sha
    elf_bytes, elf_path = compile_ap_431(work, raw, source_sha=expected_sha)
    patched, meta = base_ap.apply_ap(raw, elf_bytes, source_sha=expected_sha)
    grid_sym = meta["symbols"]["r5_aspect_grid_crop_call"]
    buf = bytearray(patched)
    if bytes(buf[AP_GRID_HOOK_VA : AP_GRID_HOOK_VA + 4]) != AP_GRID_HOOK_PREIMAGE:
        raise ValueError(f"构图网格裁切钩子前像不符: {AP_GRID_HOOK_VA:#x}")
    delta = grid_sym - AP_GRID_HOOK_VA
    if delta % 4 != 0 or not -(1 << 27) <= delta < (1 << 27):
        raise ValueError(f"构图网格裁切钩子跳转超限: {AP_GRID_HOOK_VA:#x} -> {grid_sym:#x}")
    bl_word = 0x94000000 | ((delta >> 2) & 0x03FFFFFF)
    buf[AP_GRID_HOOK_VA : AP_GRID_HOOK_VA + 4] = bl_word.to_bytes(4, "little")
    patched = bytes(buf)
    meta["target_sha256"] = hashlib.sha256(patched).hexdigest()
    meta["grid_crop_hook"] = {
        "va": hex(AP_GRID_HOOK_VA),
        "target": hex(grid_sym),
        "before": AP_GRID_HOOK_PREIMAGE.hex(),
        "after": bl_word.to_bytes(4, "little").hex(),
    }
    return patched, elf_path, meta
