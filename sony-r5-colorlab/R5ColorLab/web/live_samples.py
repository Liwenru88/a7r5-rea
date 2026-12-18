"""纯内存实时多图多色温样片渲染引擎；不在磁盘写入或留存任何滤镜渲染图片缓存。"""
from __future__ import annotations

from collections import OrderedDict
import hashlib
import io
import json
import os
from pathlib import Path
import re
import threading

import numpy as np
from PIL import Image, ImageOps
from rawpy import _rawpy as rawpy

import baseline
from compute_backend import render_native
import core
from edit_parameter_context import ParameterContext, RuntimeColor
import filter_library
import gpu_color
import gpu_runtime
from grid_models import default_response
import measured_response
import photo_preview as pp
import white_balance

DEFAULT_LONG_EDGE = 960
THUMB_LONG_EDGE = 160
MAX_DECODED_SCENES = 10
MAX_RENDER_CACHE = 160
BUNDLED_BASES_DIR = Path(__file__).resolve().parents[1] / 'data' / 'sample_bases'

TEMPERATURES = (
    {
        'id': 'rel_warm',
        'group': 'relative',
        'group_label': '相对原拍白平衡',
        'short_label': '偏暖 +700 · A1',
        'label': '相对原拍偏暖 (+700 / A1)',
        'kind': 'relative',
        'shift': 700,
        'endpoint': 1,
    },
    {
        'id': 'rel_shot',
        'group': 'relative',
        'group_label': '相对原拍白平衡',
        'short_label': '原拍基准 · B',
        'label': '原片实拍白平衡 (0 / B)',
        'kind': 'relative',
        'shift': 0,
        'endpoint': 0,
    },
    {
        'id': 'rel_cool',
        'group': 'relative',
        'group_label': '相对原拍白平衡',
        'short_label': '偏冷 -700 · A2',
        'label': '相对原拍偏冷 (-700 / A2)',
        'kind': 'relative',
        'shift': -700,
        'endpoint': 2,
    },
    {
        'id': 'abs_3200k',
        'group': 'absolute',
        'group_label': '固定绝对白平衡',
        'short_label': '3200K · A1',
        'label': '固定 3200K (A1)',
        'kind': 'absolute',
        'wb': (1819.0, 1024.0, 2749.0),
        'endpoint': 1,
    },
    {
        'id': 'abs_5500k',
        'group': 'absolute',
        'group_label': '固定绝对白平衡',
        'short_label': '5500K · B',
        'label': '固定 5500K 日光 (B)',
        'kind': 'absolute',
        'wb': (2645.0, 1024.0, 1803.0),
        'endpoint': 0,
    },
    {
        'id': 'abs_7500k',
        'group': 'absolute',
        'group_label': '固定绝对白平衡',
        'short_label': '7500K · A2',
        'label': '固定 7500K (A2)',
        'kind': 'absolute',
        'wb': (3019.0, 1024.0, 1515.0),
        'endpoint': 2,
    },
)
TEMP_BY_ID = {t['id']: t for t in TEMPERATURES}

_STATE_LOCK = threading.RLock()
_DECODE_LOCK = threading.Lock()
_MPS_LOCK = threading.Lock()
_CTX: ParameterContext | None = None
_SCENES_KEY: tuple | None = None
_SCENES_LIST: list[dict] = []
_SCENE_SOURCES: dict[str, tuple[str, Path, Path | None]] = {}
_THUMB_CACHE: dict[str, bytes] = {}
_DECODED_LRU: OrderedDict[tuple[str, int, int], dict] = OrderedDict()
_RENDER_LRU: OrderedDict[tuple, bytes] = OrderedDict()


def _natural_key(name: str) -> list:
    return [int(tok) if tok.isdigit() else tok.lower() for tok in re.split(r'(\d+)', name)]


def _scene_id(path: Path) -> str:
    stem_safe = re.sub(r'[^0-9A-Za-z._-]+', '_', path.stem).strip('_') or 'scene'
    suffix = hashlib.sha1(str(path).encode('utf-8')).hexdigest()[:6]
    return f'{stem_safe}_{suffix}'


def sample_source_dir() -> Path | None:
    override = os.environ.get('R5_SAMPLE_ARW_DIR')
    if override is not None:
        if not override.strip():
            return None
        p = Path(override).expanduser().resolve()
        return p if p.is_dir() else None
    if (BUNDLED_BASES_DIR / 'manifest.json').is_file():
        return BUNDLED_BASES_DIR.resolve()
    default_dir = (Path.home() / 'Desktop' / '样片').resolve()
    return default_dir if default_dir.is_dir() else None


def _context() -> ParameterContext:
    global _CTX
    with _STATE_LOCK:
        if _CTX is None:
            _CTX = ParameterContext(RuntimeColor.from_capture(*baseline.resolve(baseline.V45_ID)))
        return _CTX


def list_scenes() -> list[dict]:
    """扫描内置 sample_bases 或外部 ARW 目录（带修改时间感知，纯内存不落盘）。"""
    global _SCENES_KEY, _SCENES_LIST, _SCENE_SOURCES
    source_dir = sample_source_dir()
    if source_dir is None:
        with _STATE_LOCK:
            _SCENES_KEY = None
            _SCENES_LIST = []
            _SCENE_SOURCES = {}
        return []

    manifest_path = source_dir / 'manifest.json'
    if manifest_path.is_file():
        st = manifest_path.stat()
        key = ('base', str(source_dir), st.st_mtime_ns, st.st_size)
        with _STATE_LOCK:
            if _SCENES_KEY == key:
                return [dict(item) for item in _SCENES_LIST]

        manifest = json.loads(manifest_path.read_text(encoding='utf-8'))
        scenes: list[dict] = []
        sources: dict[str, tuple[str, Path, Path | None]] = {}
        for idx, entry in enumerate(manifest.get('scenes', []), start=1):
            sid = str(entry.get('id', '')).strip()
            npz_name = str(entry.get('npz', '')).strip()
            if not sid or not npz_name:
                continue
            npz_path = (source_dir / npz_name).resolve()
            if not npz_path.is_relative_to(source_dir) or not npz_path.is_file():
                continue
            thumb_name = str(entry.get('thumb', '')).strip()
            thumb_path = (source_dir / thumb_name).resolve() if thumb_name else None
            if thumb_path is not None and (not thumb_path.is_relative_to(source_dir) or not thumb_path.is_file()):
                thumb_path = None
            stem = str(entry.get('stem', sid))
            filename = str(entry.get('filename', npz_name))
            sources[sid] = ('base', npz_path, thumb_path)
            scenes.append({
                'id': sid,
                'index': int(entry.get('index', idx)),
                'stem': stem,
                'filename': filename,
                'label': str(entry.get('label', f'{idx:02d} · {stem}')),
                'thumb_url': f'/api/filter-samples/thumb/{sid}.jpg',
            })
    else:
        arws = sorted(
            [p for p in source_dir.iterdir() if p.is_file() and p.suffix.lower() == '.arw'],
            key=lambda p: _natural_key(p.name),
        )
        sig_items = []
        for p in arws:
            try:
                st = p.stat()
                sig_items.append((p.name, st.st_mtime_ns, st.st_size))
            except OSError:
                continue
        key = ('arw', str(source_dir), tuple(sig_items))

        with _STATE_LOCK:
            if _SCENES_KEY == key:
                return [dict(item) for item in _SCENES_LIST]

        scenes = []
        sources = {}
        for idx, p in enumerate(arws, start=1):
            try:
                pp.raw_camera_identity(p)
            except Exception:
                continue
            sid = _scene_id(p)
            sources[sid] = ('arw', p, None)
            scenes.append({
                'id': sid,
                'index': idx,
                'stem': p.stem,
                'filename': p.name,
                'label': f'{idx:02d} · {p.stem}',
                'thumb_url': f'/api/filter-samples/thumb/{sid}.jpg',
            })

    with _STATE_LOCK:
        if _SCENES_KEY != key:
            _SCENES_KEY = key
            _SCENES_LIST = scenes
            _SCENE_SOURCES = sources
            # 清理已移除场景的内存缓存
            valid_ids = set(sources)
            for k in list(_THUMB_CACHE):
                if k not in valid_ids:
                    _THUMB_CACHE.pop(k, None)
            for dk in list(_DECODED_LRU):
                if dk[0] not in valid_ids:
                    _DECODED_LRU.pop(dk, None)
            for rk in list(_RENDER_LRU):
                if rk[1] not in valid_ids:
                    _RENDER_LRU.pop(rk, None)
    return [dict(item) for item in scenes]


def public_metadata() -> dict:
    scenes = list_scenes()
    source_dir = sample_source_dir()
    return {
        'sample_mode': 'live' if scenes else 'none',
        'sample_source_dir': str(source_dir) if source_dir else '',
        'sample_long_edge': DEFAULT_LONG_EDGE,
        'sample_scenes': scenes,
        'sample_temperatures': [
            {k: t[k] for k in ('id', 'group', 'group_label', 'short_label', 'label', 'endpoint')}
            for t in TEMPERATURES
        ],
    }


def thumb_jpeg(scene_id: str) -> bytes:
    """读取内置缩略图或从 ARW 内嵌缩略图提取 160px JPEG，仅保留于内存。"""
    list_scenes()
    with _STATE_LOCK:
        cached = _THUMB_CACHE.get(scene_id)
        if cached is not None:
            return cached
        source = _SCENE_SOURCES.get(scene_id)
    if source is None:
        raise ValueError('样片场景不存在')
    mode, path, thumb_path = source
    if mode == 'base' and thumb_path is not None and thumb_path.is_file():
        data = thumb_path.read_bytes()
        with _STATE_LOCK:
            _THUMB_CACHE[scene_id] = data
        return data
    if not path.is_file():
        raise ValueError('样片场景不存在')

    with _DECODE_LOCK:
        with _STATE_LOCK:
            cached = _THUMB_CACHE.get(scene_id)
            if cached is not None:
                return cached
        raw = rawpy.RawPy()
        try:
            raw.open_file(str(path))
            thumb = raw.extract_thumb()
        finally:
            raw.close()

        if thumb.format == rawpy.ThumbFormat.JPEG:
            img = ImageOps.exif_transpose(Image.open(io.BytesIO(thumb.data))).convert('RGB')
        else:
            img = Image.fromarray(thumb.data).convert('RGB')
        img.thumbnail((THUMB_LONG_EDGE, THUMB_LONG_EDGE), Image.Resampling.BILINEAR)
        buf = io.BytesIO()
        img.save(buf, format='JPEG', quality=80, icc_profile=pp.SRGB_ICC)
        data = buf.getvalue()
        with _STATE_LOCK:
            _THUMB_CACHE[scene_id] = data
        return data


def _decoded_scene(scene_id: str) -> dict:
    """按需加载内置 base NPZ 或解码单张 ARW 为紧凑 960px uint16 9-邻域数组（内存 LRU）。"""
    list_scenes()
    with _STATE_LOCK:
        source = _SCENE_SOURCES.get(scene_id)
    if source is None:
        raise ValueError('样片场景不存在')
    mode, path, _ = source
    if not path.is_file():
        raise ValueError('样片场景不存在')
    st = path.stat()
    cache_key = (scene_id, st.st_mtime_ns, st.st_size)

    with _STATE_LOCK:
        cached = _DECODED_LRU.get(cache_key)
        if cached is not None:
            _DECODED_LRU.move_to_end(cache_key)
            return cached

    with _DECODE_LOCK:
        with _STATE_LOCK:
            cached = _DECODED_LRU.get(cache_key)
            if cached is not None:
                _DECODED_LRU.move_to_end(cache_key)
                return cached

        if mode == 'base':
            with np.load(path, allow_pickle=False) as arc:
                payload = {
                    'neigh': arc['neigh'],
                    'wb': np.asarray(arc['wb'], dtype=float),
                    'rot': int(arc['rot']),
                    'h': int(arc['h']),
                    'w': int(arc['w']),
                }
        else:
            raw = rawpy.RawPy()
            try:
                raw.open_file(str(path))
                raw.unpack()
                sizes = raw.sizes
                wb = np.array(raw.camera_whitebalance[:3], dtype=float)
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
            finally:
                raw.close()

            xs, ys = pp.preview_coordinates(sizes, long_edge=DEFAULT_LONG_EDGE)
            rot = {3: 2, 5: 1, 6: 3}.get(sizes.flip, 0)
            neigh = np.stack([cam[y, xs[:, None] + np.arange(-4, 5)[None, :]] for y in ys], axis=0)
            # neigh shape: (H, W, 9, 3) uint16
            payload = {
                'neigh': neigh,
                'wb': wb,
                'rot': rot,
                'h': len(ys),
                'w': len(xs),
            }
        with _STATE_LOCK:
            _DECODED_LRU[cache_key] = payload
            _DECODED_LRU.move_to_end(cache_key)
            while len(_DECODED_LRU) > MAX_DECODED_SCENES:
                _DECODED_LRU.popitem(last=False)
        return payload


def _resolve_filter_entry(filter_key: str) -> tuple[dict, str]:
    if filter_key == '_base':
        st_entry = core.presets()[0][0]
        return st_entry, 'stock-st'
    base = filter_library.filters_root().resolve()
    bin_path = (base / f'{filter_key}.bin').resolve()
    if not bin_path.is_relative_to(base) or not bin_path.is_file():
        raise ValueError(f'滤镜不存在：{filter_key}')
    cfg, file_sha = filter_library._read_bin_entry(bin_path)
    return cfg['entries'][0], file_sha


def render_sample_jpeg(
    filter_key: str,
    scene_id: str,
    temp_id: str,
    *,
    size: str = 'full',
) -> bytes:
    """纯内存实时生成指定滤镜 × 场景 × 色温的 JPEG，不在磁盘留存。"""
    temp = TEMP_BY_ID.get(temp_id)
    if temp is None:
        raise ValueError(f'未知色温档：{temp_id}')
    if size not in ('full', 'grid'):
        raise ValueError(f'未知尺寸档：{size}')

    entry, entry_sha = _resolve_filter_entry(filter_key)
    scene_data = _decoded_scene(scene_id)
    render_key = (
        entry_sha,
        scene_id,
        int(scene_data['h']),
        int(scene_data['w']),
        temp_id,
        size,
    )
    with _STATE_LOCK:
        cached = _RENDER_LRU.get(render_key)
        if cached is not None:
            _RENDER_LRU.move_to_end(render_key)
            return cached

    ctx = _context()
    wb_shot = scene_data['wb']
    if temp['kind'] == 'relative':
        gains = white_balance.photo_gains(
            ctx.base, wb_shot, {'temperature_shift': temp['shift'], 'tint': 0}
        )
        eff_wb = wb_shot * gains
    else:
        eff_wb = np.asarray(temp['wb'], dtype=float)

    neigh = scene_data['neigh']
    if size == 'grid':
        neigh = neigh[::2, ::2]
    h, w = neigh.shape[:2]
    front_flat = pp.approximate_front(neigh.reshape(-1, 9, 3), eff_wb, ctx.base)

    model = ctx.build(**core.slot_native_parameters(ctx, entry, int(temp['endpoint'])))
    rgb_flat = render_native(model, front_flat)[:, 4].astype(np.float32) / 16383.0
    grid = np.asarray(entry['grid_5x9x9']['coefficients'], dtype=np.float32).reshape(3, 405).T

    resp_id = default_response()
    if gpu_runtime.available():
        with _MPS_LOCK:
            rgb_grid = gpu_color.paired_numpy(rgb_flat, grid, resp_id)
    else:
        rgb_grid = measured_response.get(resp_id).predict_cpu(rgb_flat, grid)

    rgb_img = np.rot90(rgb_grid.reshape(h, w, 3), scene_data['rot'])
    img = Image.fromarray(pp.quantize(rgb_img))
    buf = io.BytesIO()
    quality = 82 if size == 'grid' else 86
    img.save(buf, format='JPEG', quality=quality, icc_profile=pp.SRGB_ICC)
    jpg = buf.getvalue()

    with _STATE_LOCK:
        _RENDER_LRU[render_key] = jpg
        _RENDER_LRU.move_to_end(render_key)
        while len(_RENDER_LRU) > MAX_RENDER_CACHE:
            _RENDER_LRU.popitem(last=False)
    return jpg
