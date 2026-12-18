"""从 ARW 样片目录提取动态预览所需的紧凑 base 数据（960px uint16 9-邻域 + 缩略图）到项目内。"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import sys
import time

PROJECT_DIR = Path(__file__).resolve().parents[1]
WEB_DIR = PROJECT_DIR / 'web'
if str(WEB_DIR) not in sys.path:
    sys.path.insert(0, str(WEB_DIR))

import numpy as np
from PIL import Image, ImageOps
from rawpy import _rawpy as rawpy

import photo_preview as pp

DEFAULT_LONG_EDGE = 960
THUMB_LONG_EDGE = 160
DEFAULT_OUT_DIR = PROJECT_DIR / 'data' / 'sample_bases'


def _natural_key(name: str) -> list:
    return [int(tok) if tok.isdigit() else tok.lower() for tok in re.split(r'(\d+)', name)]


def _scene_id(stem: str) -> str:
    stem_safe = re.sub(r'[^0-9A-Za-z._-]+', '_', stem).strip('_') or 'scene'
    suffix = hashlib.sha1(stem.encode('utf-8')).hexdigest()[:6]
    return f'{stem_safe}_{suffix}'


def extract_one(arw_path: Path, out_dir: Path, long_edge: int) -> dict:
    raw = rawpy.RawPy()
    try:
        raw.open_file(str(arw_path))
        raw.unpack()
        sizes = raw.sizes
        wb = np.array(raw.camera_whitebalance[:3], dtype=np.float64)
        cam = raw.postprocess(
            output_color=rawpy.ColorSpace.raw,
            user_wb=[1, 1, 1, 1],
            use_camera_wb=False,
            use_auto_wb=False,
            no_auto_bright=True,
            no_auto_scale=True,
            gamma=(1, 1),
            output_bps=16,
            user_flip=0,
            demosaic_algorithm=rawpy.DemosaicAlgorithm.LINEAR,
        )
        thumb = raw.extract_thumb()
    finally:
        raw.close()

    xs, ys = pp.preview_coordinates(sizes, long_edge=long_edge)
    rot = {3: 2, 5: 1, 6: 3}.get(sizes.flip, 0)
    neigh = np.stack([cam[y, xs[:, None] + np.arange(-4, 5)[None, :]] for y in ys], axis=0)

    sid = _scene_id(arw_path.stem)
    npz_name = f'{sid}.npz'
    thumb_name = f'{sid}_thumb.jpg'

    np.savez_compressed(
        out_dir / npz_name,
        neigh=neigh,
        wb=wb,
        rot=np.int32(rot),
        h=np.int32(len(ys)),
        w=np.int32(len(xs)),
    )

    if thumb.format == rawpy.ThumbFormat.JPEG:
        img = ImageOps.exif_transpose(Image.open(io.BytesIO(thumb.data))).convert('RGB')
    else:
        img = Image.fromarray(thumb.data).convert('RGB')
    img.thumbnail((THUMB_LONG_EDGE, THUMB_LONG_EDGE), Image.Resampling.BILINEAR)
    img.save(out_dir / thumb_name, format='JPEG', quality=80, icc_profile=pp.SRGB_ICC)

    return {
        'id': sid,
        'stem': arw_path.stem,
        'filename': arw_path.name,
        'npz': npz_name,
        'thumb': thumb_name,
        'h': int(len(ys)),
        'w': int(len(xs)),
        'rot': int(rot),
        'wb': [float(v) for v in wb],
        'long_edge': int(long_edge),
        'npz_bytes': int((out_dir / npz_name).stat().st_size),
        'thumb_bytes': int((out_dir / thumb_name).stat().st_size),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description='Build compact sample base files for live preview.')
    parser.add_argument(
        '--src',
        type=Path,
        default=Path(os.environ.get('R5_SAMPLE_ARW_DIR') or (Path.home() / 'Desktop' / '样片')),
        help='源 ARW 样片目录（也可用 R5_SAMPLE_ARW_DIR 指定）',
    )
    parser.add_argument('--out', type=Path, default=DEFAULT_OUT_DIR, help='项目内输出目录')
    parser.add_argument('--long-edge', type=int, default=DEFAULT_LONG_EDGE, help='长边像素数')
    args = parser.parse_args()

    src_dir = args.src.expanduser().resolve()
    if not src_dir.is_dir():
        raise SystemExit(f'源目录不存在：{src_dir}')

    out_dir = args.out.expanduser().resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    arws = sorted(
        [p for p in src_dir.iterdir() if p.is_file() and p.suffix.lower() == '.arw'],
        key=lambda p: _natural_key(p.name),
    )

    t0 = time.time()
    scenes = []
    valid_files = set()
    for p in arws:
        try:
            pp.raw_camera_identity(p)
        except Exception as ex:
            print(f'SKIP {p.name}: {ex}', flush=True)
            continue
        t1 = time.time()
        entry = extract_one(p, out_dir, args.long_edge)
        entry['index'] = len(scenes) + 1
        entry['label'] = f"{entry['index']:02d} · {entry['stem']}"
        scenes.append(entry)
        valid_files.add(entry['npz'])
        valid_files.add(entry['thumb'])
        print(
            f"[{entry['index']:02d}/{len(arws)}] {p.name} -> {entry['npz']} "
            f"({entry['npz_bytes']/1024/1024:.2f} MB, {time.time()-t1:.2f}s)",
            flush=True,
        )

    # 清理不再存在于源目录的旧 base 文件
    for old in out_dir.iterdir():
        if old.is_file() and old.name != 'manifest.json' and old.name not in valid_files:
            old.unlink()

    manifest = {
        'schema': 'r5-sample-bases/1',
        'long_edge': int(args.long_edge),
        'thumb_long_edge': THUMB_LONG_EDGE,
        'count': len(scenes),
        'scenes': scenes,
    }
    (out_dir / 'manifest.json').write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2) + '\n',
        encoding='utf-8',
    )
    total_mb = sum(s['npz_bytes'] + s['thumb_bytes'] for s in scenes) / 1024 / 1024
    print(f'Done: {len(scenes)} scenes, {total_mb:.1f} MB total in {time.time()-t0:.1f}s -> {out_dir}', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
