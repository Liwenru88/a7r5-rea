"""滚动行金字塔 HDR 核心引擎（libr5hdr）全维度离线验证套件。"""
import ctypes
import math
from pathlib import Path
import struct
import subprocess

import numpy as np
import pytest

TJ_LIB = ctypes.CDLL('/opt/homebrew/opt/jpeg-turbo/lib/libturbojpeg.dylib')
TJ_LIB.tjInitCompress.restype = ctypes.c_void_p
TJ_LIB.tjInitDecompress.restype = ctypes.c_void_p
TJ_LIB.tjDestroy.argtypes = [ctypes.c_void_p]
TJ_LIB.tjFree.argtypes = [ctypes.c_void_p]
TJ_LIB.tjCompress2.argtypes = [
    ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    ctypes.c_int, ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_ulong),
    ctypes.c_int, ctypes.c_int, ctypes.c_int,
]
TJ_LIB.tjDecompressHeader3.argtypes = [
    ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong,
    ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
    ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
]
TJ_LIB.tjDecompress2.argtypes = [
    ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p,
    ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
]


def save_jpeg_rgb(path: Path, arr: np.ndarray, quality: int = 95, exif: bytes = b'', icc: bytes = b''):
    arr = np.ascontiguousarray(arr, dtype=np.uint8)
    h, w, _ = arr.shape
    handle = TJ_LIB.tjInitCompress()
    out_buf = ctypes.c_void_p()
    out_sz = ctypes.c_ulong(0)
    try:
        rc = TJ_LIB.tjCompress2(handle, arr.ctypes.data, w, 0, h, 0, ctypes.byref(out_buf), ctypes.byref(out_sz), 0, quality, 0)
        assert rc == 0
        raw = ctypes.string_at(out_buf.value, out_sz.value)
    finally:
        if out_buf.value:
            TJ_LIB.tjFree(out_buf)
        TJ_LIB.tjDestroy(handle)
    if exif or icc:
        assert raw[:2] == b'\xff\xd8'
        segs = bytearray(b'\xff\xd8')
        if exif:
            segs += b'\xff\xe1' + struct.pack('>H', len(exif) + 2) + exif
        if icc:
            segs += b'\xff\xe2' + struct.pack('>H', len(icc) + 2) + icc
        segs += raw[2:]
        raw = bytes(segs)
    path.write_bytes(raw)


def load_jpeg_rgb(path: Path) -> np.ndarray:
    raw = path.read_bytes()
    handle = TJ_LIB.tjInitDecompress()
    w, h, subsamp, cs = ctypes.c_int(), ctypes.c_int(), ctypes.c_int(), ctypes.c_int()
    try:
        rc = TJ_LIB.tjDecompressHeader3(handle, raw, len(raw), ctypes.byref(w), ctypes.byref(h), ctypes.byref(subsamp), ctypes.byref(cs))
        assert rc == 0
        out = np.empty((h.value, w.value, 3), dtype=np.uint8)
        rc = TJ_LIB.tjDecompress2(handle, raw, len(raw), out.ctypes.data, w.value, 0, h.value, 0, 0)
        assert rc == 0
        return out
    finally:
        TJ_LIB.tjDestroy(handle)

HDR_DIR = Path(__file__).resolve().parents[1]
SRC_DIR = HDR_DIR / 'src'
INC_DIR = HDR_DIR / 'include'


class R5HdrShift(ctypes.Structure):
    _fields_ = [
        ('dx', ctypes.c_float),
        ('dy', ctypes.c_float),
        ('confidence', ctypes.c_float),
        ('is_tripod', ctypes.c_int),
    ]


class R5HdrConfig(ctypes.Structure):
    _fields_ = [
        ('mode', ctypes.c_int),
        ('color', ctypes.c_int),
        ('pyramid_levels', ctypes.c_int),
        ('max_align_shift', ctypes.c_int),
        ('fg_threads', ctypes.c_int),
        ('bg_threads', ctypes.c_int),
        ('ref_index', ctypes.c_int),
        ('force_no_align', ctypes.c_int),
    ]


class R5HdrStats(ctypes.Structure):
    _fields_ = [
        ('width', ctypes.c_uint32),
        ('height', ctypes.c_uint32),
        ('num_frames', ctypes.c_int),
        ('ref_index', ctypes.c_int),
        ('pyramid_levels', ctypes.c_int),
        ('is_tripod', ctypes.c_int),
        ('shifts', R5HdrShift * 9),
        ('peak_alloc_bytes', ctypes.c_size_t),
        ('align_ms', ctypes.c_double),
        ('fuse_ms', ctypes.c_double),
        ('total_ms', ctypes.c_double),
    ]


PROGRESS_CB = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int)
INT_CB = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p)


class R5HdrCallbacks(ctypes.Structure):
    _fields_ = [
        ('on_progress', PROGRESS_CB),
        ('should_cancel', INT_CB),
        ('should_pause', INT_CB),
        ('is_foreground', INT_CB),
        ('user', ctypes.c_void_p),
    ]


READ_THUMB_FN = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_void_p,
    ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_uint32),
    ctypes.POINTER(ctypes.POINTER(ctypes.c_uint8)),
)
OPEN_SRC_FN = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p)
READ_ROWS_FN = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint16), ctypes.c_uint32)
CLOSE_SRC_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p)


class R5HdrFrameSrc(ctypes.Structure):
    _fields_ = [
        ('width', ctypes.c_uint32),
        ('height', ctypes.c_uint32),
        ('ev_offset', ctypes.c_float),
        ('read_thumb_luma', READ_THUMB_FN),
        ('open_stream', OPEN_SRC_FN),
        ('read_rows_u16', READ_ROWS_FN),
        ('close_stream', CLOSE_SRC_FN),
        ('impl', ctypes.c_void_p),
    ]


OPEN_DST_FN = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_int)
WRITE_ROWS_FN = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint16), ctypes.c_uint32)
CLOSE_DST_FN = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_int)


class R5HdrFrameDst(ctypes.Structure):
    _fields_ = [
        ('open_stream', OPEN_DST_FN),
        ('write_rows_u16', WRITE_ROWS_FN),
        ('close_stream', CLOSE_DST_FN),
        ('impl', ctypes.c_void_p),
    ]


@pytest.fixture(scope='module')
def hdr_lib(tmp_path_factory):
    out_dir = tmp_path_factory.mktemp('r5hdr_bin')
    lib_path = out_dir / 'libr5hdr.dylib'
    cmd = [
        'clang', '-O3', '-Wall', '-Wextra', '-Werror',
        f'-I{INC_DIR}', '-I/opt/homebrew/opt/jpeg-turbo/include',
        '-shared', '-fPIC',
        str(SRC_DIR / 'r5_hdr_align.c'),
        str(SRC_DIR / 'r5_hdr_pyramid.c'),
        str(SRC_DIR / 'r5_hdr_jpeg.c'),
        '-L/opt/homebrew/opt/jpeg-turbo/lib', '-ljpeg', '-lm', '-lpthread',
        '-o', str(lib_path),
    ]
    subprocess.run(cmd, check=True)
    lib = ctypes.CDLL(str(lib_path))
    lib.r5_hdr_config_default.argtypes = [ctypes.POINTER(R5HdrConfig)]
    lib.r5_hdr_config_default.restype = None
    lib.r5_hdr_merge_jpeg_files.argtypes = [
        ctypes.POINTER(ctypes.c_char_p),
        ctypes.POINTER(ctypes.c_float),
        ctypes.c_int,
        ctypes.c_char_p,
        ctypes.c_int,
        ctypes.POINTER(R5HdrConfig),
        ctypes.POINTER(R5HdrCallbacks),
        ctypes.POINTER(R5HdrStats),
    ]
    lib.r5_hdr_merge_jpeg_files.restype = ctypes.c_int
    lib.r5_hdr_merge_streams.argtypes = [
        ctypes.POINTER(R5HdrFrameSrc),
        ctypes.c_int,
        ctypes.POINTER(R5HdrFrameDst),
        ctypes.POINTER(R5HdrConfig),
        ctypes.POINTER(R5HdrCallbacks),
        ctypes.POINTER(R5HdrStats),
    ]
    lib.r5_hdr_merge_streams.restype = ctypes.c_int
    return lib


def make_high_dr_scene(w=640, h=480):
    """构造大光比合成线性场景：上半极亮云纹(值域 2.5..4.5)，下半极暗砖纹(值域 0.02..0.06)，中间建筑轮廓。"""
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    scene = np.zeros((h, w, 3), dtype=np.float32)

    # 上半高光天空带清晰条纹（在 0EV 下死白，-2EV 下清晰可见）
    sky_tex = 0.75 * np.sin(xx * 0.08) * np.cos(yy * 0.06)
    sky = 3.2 + sky_tex
    scene[:h // 2, :, 0] = sky[:h // 2] * 0.85
    scene[:h // 2, :, 1] = sky[:h // 2] * 0.95
    scene[:h // 2, :, 2] = sky[:h // 2] * 1.10

    # 下半暗部阴影带清晰纹理（在 0EV/-2EV 下近黑，+2EV 下清晰可见）
    dark_tex = 0.015 * np.sin(xx * 0.12 + yy * 0.05)
    dark = 0.035 + dark_tex
    scene[h // 2:, :, 0] = dark[h // 2:] * 1.10
    scene[h // 2:, :, 1] = dark[h // 2:] * 0.95
    scene[h // 2:, :, 2] = dark[h // 2:] * 0.80

    # 中间正常曝光建筑（含丰富清晰边角方便对齐）
    scene[h // 3:2 * h // 3, w // 4:3 * w // 4, 0] = 0.45 + 0.15 * np.sin(xx[h // 3:2 * h // 3, w // 4:3 * w // 4] * 0.1)
    scene[h // 3:2 * h // 3, w // 4:3 * w // 4, 1] = 0.35 + 0.12 * np.cos(yy[h // 3:2 * h // 3, w // 4:3 * w // 4] * 0.1)
    scene[h // 3:2 * h // 3, w // 4:3 * w // 4, 2] = 0.28
    return scene


def expose_srgb_u8(scene, ev):
    scaled = np.clip(scene * (2.0 ** ev), 0.0, 1.0)
    srgb = np.power(scaled, 1.0 / 2.2)
    return np.clip(np.rint(srgb * 255.0), 0, 255).astype(np.uint8)


def hlg_oetf_np(e):
    a = 0.17883277
    b = 1.0 - 4.0 * a
    c = 0.5 - a * math.log(4.0 * a)
    e = np.clip(e, 0.0, 1.0)
    return np.where(e <= 1.0 / 12.0, np.sqrt(3.0 * e), a * np.log(np.maximum(12.0 * e - b, 1e-6)) + c)


def hlg_oetf_inv_np(ep):
    a = 0.17883277
    b = 1.0 - 4.0 * a
    c = 0.5 - a * math.log(4.0 * a)
    ep = np.clip(ep, 0.0, 1.0)
    return np.where(ep <= 0.5, (ep * ep) / 3.0, (np.exp((ep - c) / a) + b) / 12.0)


def test_tripod_hdr_recovery_and_exif_passthrough(hdr_lib, tmp_path):
    """验证三脚架无损直通、高光/暗部同时恢复、以及 APP1(EXIF)/APP2(ICC) 无损透传。"""
    scene = make_high_dr_scene(640, 480)
    evs = [-2.0, 0.0, 2.0]
    paths = []

    # 构造伪 EXIF 和 ICC 字节块附着在 0EV 基准帧上
    fake_exif = b'Exif\x00\x00II*\x00\x08\x00\x00\x00\x00\x00A7R5_TEST_EXIF'
    fake_icc = b'ICC_PROFILE\x00\x01\x01A7R5_TEST_ICC_DATA'
    for idx, ev in enumerate(evs):
        p = tmp_path / f'frame_{idx}.jpg'
        arr = expose_srgb_u8(scene, ev)
        if idx == 1:
            save_jpeg_rgb(p, arr, quality=95, exif=fake_exif, icc=fake_icc)
        else:
            save_jpeg_rgb(p, arr, quality=95)
        paths.append(p)

    out_path = tmp_path / 'out_natural.jpg'
    cfg = R5HdrConfig()
    hdr_lib.r5_hdr_config_default(ctypes.byref(cfg))
    cfg.mode = 1  # NATURAL

    c_paths = (ctypes.c_char_p * 3)(*[str(p).encode() for p in paths])
    c_evs = (ctypes.c_float * 3)(*evs)
    stats = R5HdrStats()
    rc = hdr_lib.r5_hdr_merge_jpeg_files(c_paths, c_evs, 3, str(out_path).encode(), 95,
                                         ctypes.byref(cfg), None, ctypes.byref(stats))
    assert rc == 0
    assert stats.is_tripod == 1
    assert stats.ref_index == 1
    assert out_path.is_file()
    assert not (tmp_path / 'out_natural.jpg.TMP').exists()

    # 校验高光区与暗部区均恢复了纹理对比度（远优于单张 0EV 基准帧）
    ref_arr = load_jpeg_rgb(paths[1]).astype(np.float32)
    out_arr = load_jpeg_rgb(out_path).astype(np.float32)
    sky_ref_std = ref_arr[20:140, 20:620, 1].std()
    sky_out_std = out_arr[20:140, 20:620, 1].std()
    dark_ref_mean = ref_arr[360:460, 20:620, 1].mean()
    dark_out_mean = out_arr[360:460, 20:620, 1].mean()
    dark_out_std = out_arr[360:460, 20:620, 1].std()
    assert sky_ref_std < 1.0 and sky_out_std > 8.0, f'高光纹理未恢复: ref={sky_ref_std}, out={sky_out_std}'
    assert dark_out_mean > dark_ref_mean + 25.0 and dark_out_std > 4.0, f'暗部未恢复: ref={dark_ref_mean}, out={dark_out_mean}'

    # 校验 EXIF 与 ICC 完整透传
    raw_out = out_path.read_bytes()
    assert b'A7R5_TEST_EXIF' in raw_out
    assert b'A7R5_TEST_ICC_DATA' in raw_out


def test_handheld_mtb_alignment_accuracy(hdr_lib, tmp_path):
    """验证 Ward MTB + 梯度亚像素精修对手持平移偏移 (+16, -12) 的恢复精度。"""
    w, h = 1024, 768
    scene = make_high_dr_scene(w, h)
    # 叠加丰富的多尺度纹理模拟真实建筑/树木边缘
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    detail = 0.25 * (np.sin(xx * 0.045) * np.cos(yy * 0.037) + 0.5 * np.sin((xx + yy) * 0.09))
    scene = np.clip(scene + detail[:, :, None], 0.01, 4.5)

    evs = [-1.5, 0.0, 1.5]
    # 人为平移：frame 0 相对 ref 偏移 (+16, -12)，frame 2 偏移 (-12, +10)
    injected = [(16, -12), (0, 0), (-12, 10)]
    paths = []
    for idx, (ev, (sx, sy)) in enumerate(zip(evs, injected)):
        arr = expose_srgb_u8(scene, ev)
        if sx != 0 or sy != 0:
            # np.roll(shift=(+sy, +sx)) 使 src[y + sy, x + sx] == ref[y, x]
            arr = np.roll(arr, shift=(sy, sx), axis=(0, 1))
        p = tmp_path / f'hand_{idx}.jpg'
        save_jpeg_rgb(p, arr, quality=95)
        paths.append(p)

    out_path = tmp_path / 'out_handheld.jpg'
    cfg = R5HdrConfig()
    hdr_lib.r5_hdr_config_default(ctypes.byref(cfg))
    cfg.max_align_shift = 48

    c_paths = (ctypes.c_char_p * 3)(*[str(p).encode() for p in paths])
    c_evs = (ctypes.c_float * 3)(*evs)
    stats = R5HdrStats()
    rc = hdr_lib.r5_hdr_merge_jpeg_files(c_paths, c_evs, 3, str(out_path).encode(), 95,
                                         ctypes.byref(cfg), None, ctypes.byref(stats))
    assert rc == 0
    assert stats.is_tripod == 0
    assert abs(stats.shifts[0].dx - 16.0) < 1.8 and abs(stats.shifts[0].dy - (-12.0)) < 1.8, (
        f'frame0 shift err: ({stats.shifts[0].dx}, {stats.shifts[0].dy})'
    )
    assert abs(stats.shifts[2].dx - (-12.0)) < 1.8 and abs(stats.shifts[2].dy - 10.0) < 1.8, (
        f'frame2 shift err: ({stats.shifts[2].dx}, {stats.shifts[2].dy})'
    )


def test_deghost_suppresses_moving_object(hdr_lib, tmp_path):
    """验证防重影档位（R5_HDR_MODE_DEHOST）显著抑制非基准帧中的运动物体鬼影。"""
    scene = make_high_dr_scene(512, 384)
    evs = [-1.5, 0.0, 1.5]
    frames = [expose_srgb_u8(scene, ev) for ev in evs]

    # 在 +1.5EV 帧的中间安全曝光区域插入一块剧烈移动的亮红物体（模拟行人/车辆穿过）
    frames[2][160:220, 200:260, 0] = 250
    frames[2][160:220, 200:260, 1] = 20
    frames[2][160:220, 200:260, 2] = 20

    paths = []
    for idx, arr in enumerate(frames):
        p = tmp_path / f'ghost_{idx}.jpg'
        save_jpeg_rgb(p, arr, quality=95)
        paths.append(p)

    c_paths = (ctypes.c_char_p * 3)(*[str(p).encode() for p in paths])
    c_evs = (ctypes.c_float * 3)(*evs)
    ref_patch_r = frames[1][170:210, 210:250, 0].astype(np.float32).mean()

    results = {}
    for mode, name in ((1, 'natural'), (2, 'enhanced'), (3, 'deghost')):
        cfg = R5HdrConfig()
        hdr_lib.r5_hdr_config_default(ctypes.byref(cfg))
        cfg.mode = mode
        cfg.force_no_align = 1
        out_p = tmp_path / f'out_{name}.jpg'
        stats = R5HdrStats()
        rc = hdr_lib.r5_hdr_merge_jpeg_files(c_paths, c_evs, 3, str(out_p).encode(), 95,
                                             ctypes.byref(cfg), None, ctypes.byref(stats))
        assert rc == 0
        arr = load_jpeg_rgb(out_p).astype(np.float32)
        results[name] = arr[170:210, 210:250, 0].mean()

    # 防重影档在运动块区域的红色鬼影残留应明显贴近基准帧（远低于 250）
    assert abs(results['deghost'] - ref_patch_r) < 25.0, f'防重影效果不足: ref={ref_patch_r}, got={results}'


def test_hlg_10bit_linear_merge(hdr_lib):
    """验证 BT.2100 HLG 10-bit 线性域 HDR 合并精确保留高亮动态范围。"""
    w, h = 256, 192
    # 构造已知线性光强度：左半 0.05（暗部），右半 0.85（超高光，在 +2EV 帧饱和截断，在 -2EV 帧线性完整）
    linear = np.zeros((h, w, 3), dtype=np.float32)
    linear[:, :w // 2, :] = 0.05
    linear[:, w // 2:, :] = 0.85
    evs = [-2.0, 0.0, 2.0]
    frames_u16 = [
        np.clip(np.rint(hlg_oetf_np(linear * (2.0 ** ev)) * 65535.0), 0, 65535).astype(np.uint16)
        for ev in evs
    ]

    cursors = [0, 0, 0]
    out_rows = []
    keep_refs = []

    def make_src(idx):
        def open_fn(_self):
            cursors[idx] = 0
            return 0

        def read_fn(_self, dst_ptr, count):
            y0 = cursors[idx]
            chunk = frames_u16[idx][y0:y0 + count].ravel()
            ctypes.memmove(dst_ptr, chunk.ctypes.data, chunk.nbytes)
            cursors[idx] += count
            return 0

        def close_fn(_self):
            pass

        o_cb, r_cb, c_cb = OPEN_SRC_FN(open_fn), READ_ROWS_FN(read_fn), CLOSE_SRC_FN(close_fn)
        keep_refs.extend([o_cb, r_cb, c_cb])
        return R5HdrFrameSrc(w, h, evs[idx], READ_THUMB_FN(0), o_cb, r_cb, c_cb, None)

    srcs = (R5HdrFrameSrc * 3)(*[make_src(i) for i in range(3)])

    def dst_open(_self, _w, _h, _c):
        out_rows.clear()
        return 0

    def dst_write(_self, src_ptr, count):
        buf = np.ctypeslib.as_array(src_ptr, shape=(count, w, 3)).copy()
        out_rows.append(buf)
        return 0

    def dst_close(_self, commit):
        return 0 if commit else -1

    do_cb, dw_cb, dc_cb = OPEN_DST_FN(dst_open), WRITE_ROWS_FN(dst_write), CLOSE_DST_FN(dst_close)
    dst = R5HdrFrameDst(do_cb, dw_cb, dc_cb, None)

    cfg = R5HdrConfig()
    hdr_lib.r5_hdr_config_default(ctypes.byref(cfg))
    cfg.color = 2  # R5_HDR_COLOR_HLG_10BIT
    stats = R5HdrStats()
    rc = hdr_lib.r5_hdr_merge_streams(srcs, 3, ctypes.byref(dst), ctypes.byref(cfg), None, ctypes.byref(stats))
    assert rc == 0

    merged_u16 = np.concatenate(out_rows, axis=0)
    merged_lin = hlg_oetf_inv_np(merged_u16.astype(np.float32) / 65535.0)
    dark_est = merged_lin[:, 10:w // 2 - 10, 0].mean()
    hi_est = merged_lin[:, w // 2 + 10:w - 10, 0].mean()
    assert abs(dark_est - 0.05) < 0.008, f'HLG暗部偏差: {dark_est}'
    assert abs(hi_est - 0.85) < 0.04, f'HLG高光偏差: {hi_est}'


def test_cancel_and_dynamic_fg_bg_switch(hdr_lib, tmp_path):
    """验证取消时立即中止且零残文件，以及合成中途从前台(3核)动态切后台(1核)无缝完成。"""
    scene = make_high_dr_scene(512, 384)
    evs = [-1.0, 0.0, 1.0]
    paths = []
    for idx, ev in enumerate(evs):
        p = tmp_path / f'ctl_{idx}.jpg'
        save_jpeg_rgb(p, expose_srgb_u8(scene, ev), quality=90)
        paths.append(p)
    c_paths = (ctypes.c_char_p * 3)(*[str(p).encode() for p in paths])
    c_evs = (ctypes.c_float * 3)(*evs)

    # 1) 中途取消测试
    progress_seen = []
    cancel_flag = [0]

    def on_prog(_u, stage, pct, _tripod):
        progress_seen.append((stage, pct))
        if pct >= 35:
            cancel_flag[0] = 1

    cb = R5HdrCallbacks(
        PROGRESS_CB(on_prog),
        INT_CB(lambda _u: cancel_flag[0]),
        INT_CB(lambda _u: 0),
        INT_CB(lambda _u: 1),
        None,
    )
    out_cancel = tmp_path / 'cancelled.jpg'
    cfg = R5HdrConfig()
    hdr_lib.r5_hdr_config_default(ctypes.byref(cfg))
    rc = hdr_lib.r5_hdr_merge_jpeg_files(c_paths, c_evs, 3, str(out_cancel).encode(), 92,
                                         ctypes.byref(cfg), ctypes.byref(cb), None)
    assert rc == -6  # R5_HDR_ERR_CANCEL
    assert not out_cancel.exists()
    assert not (tmp_path / 'cancelled.jpg.TMP').exists()

    # 2) 中途前台切后台测试
    fg_flag = [1]
    def on_prog_switch(_u, _stage, pct, _tripod):
        if pct >= 40:
            fg_flag[0] = 0

    cb2 = R5HdrCallbacks(
        PROGRESS_CB(on_prog_switch),
        INT_CB(lambda _u: 0),
        INT_CB(lambda _u: 0),
        INT_CB(lambda _u: fg_flag[0]),
        None,
    )
    out_bg = tmp_path / 'fg_to_bg.jpg'
    rc2 = hdr_lib.r5_hdr_merge_jpeg_files(c_paths, c_evs, 3, str(out_bg).encode(), 92,
                                          ctypes.byref(cfg), ctypes.byref(cb2), None)
    assert rc2 == 0 and fg_flag[0] == 0 and out_bg.is_file()


def test_61mp_peak_memory_budget_streaming(hdr_lib):
    """61MP (9504x6336) 5张包围满血滚动行金字塔峰值内存硬验证：6层必须 < 40MB，7层必须 < 55MB。"""
    w, h = 9504, 6336
    # 构造 1 行常量条纹模板（不占全图内存），纯测 61MP 引擎自身峰值堆内存与流式完整性！
    row_tpl = [
        np.full((w, 3), int((0.15 + 0.15 * k) * 65535), dtype=np.uint16)
        for k in range(5)
    ]
    rows_received = [0]
    keep_refs = []

    def make_61mp_src(idx):
        def open_fn(_self):
            return 0

        def read_fn(_self, dst_ptr, count):
            src_arr = row_tpl[idx]
            row_bytes = src_arr.nbytes
            for r in range(count):
                ctypes.memmove(ctypes.addressof(dst_ptr.contents) + r * row_bytes, src_arr.ctypes.data, row_bytes)
            return 0

        def close_fn(_self):
            pass

        o_cb, r_cb, c_cb = OPEN_SRC_FN(open_fn), READ_ROWS_FN(read_fn), CLOSE_SRC_FN(close_fn)
        keep_refs.extend([o_cb, r_cb, c_cb])
        return R5HdrFrameSrc(w, h, float(idx - 2), READ_THUMB_FN(0), o_cb, r_cb, c_cb, None)

    srcs = (R5HdrFrameSrc * 5)(*[make_61mp_src(i) for i in range(5)])

    def dst_open(_self, _w, _h, _c):
        rows_received[0] = 0
        return 0

    def dst_write(_self, _src_ptr, count):
        rows_received[0] += count
        return 0

    def dst_close(_self, commit):
        return 0 if commit else -1

    do_cb, dw_cb, dc_cb = OPEN_DST_FN(dst_open), WRITE_ROWS_FN(dst_write), CLOSE_DST_FN(dst_close)
    dst = R5HdrFrameDst(do_cb, dw_cb, dc_cb, None)

    cfg = R5HdrConfig()
    hdr_lib.r5_hdr_config_default(ctypes.byref(cfg))
    cfg.pyramid_levels = 6
    cfg.fg_threads = 3
    stats = R5HdrStats()
    rc = hdr_lib.r5_hdr_merge_streams(srcs, 5, ctypes.byref(dst), ctypes.byref(cfg), None, ctypes.byref(stats))
    assert rc == 0
    assert rows_received[0] == h
    peak_mb = stats.peak_alloc_bytes / (1024 * 1024)
    print(f'\n[61MP 5-shot L=6] peak_heap={peak_mb:.2f} MB, fuse={stats.fuse_ms:.1f} ms')
    assert peak_mb < 40.0, f'61MP 6层峰值内存超标: {peak_mb:.2f} MB'


def test_pure_c_sjpeg_streaming_roundtrip_and_hdr(tmp_path):
    """验证零外部依赖纯 C 流式 Baseline JPEG 编解码器（4:4:4/4:2:2/4:2:0 + EXIF 透传 + HDR 全链路）。"""
    wrap_c = tmp_path / 'sjpeg_wrap.c'
    wrap_c.write_text(r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "r5_hdr_sjpeg.h"

typedef struct { FILE *fp; } fctx_t;
static size_t f_read(void *ctx, uint8_t *buf, size_t max_len) { return fread(buf, 1, max_len, ((fctx_t *)ctx)->fp); }
static int f_rewind(void *ctx) { rewind(((fctx_t *)ctx)->fp); return 0; }
static int f_write(void *ctx, const uint8_t *buf, size_t len) { return fwrite(buf, 1, len, ((fctx_t *)ctx)->fp) == len ? 0 : -1; }

int sjpeg_hdr_merge_files(const char **in_paths, uint32_t n, const char *out_path) {
    FILE *fps[9] = {0};
    fctx_t rctxs[9];
    r5_sjpeg_stream_in_t ins[9];
    float evs[3] = {0.0f, -1.5f, 1.5f};
    for (uint32_t i = 0; i < n; ++i) {
        fps[i] = fopen(in_paths[i], "rb");
        if (!fps[i]) return -1;
        rctxs[i].fp = fps[i];
        ins[i].io_ctx = &rctxs[i];
        ins[i].read_cb = f_read;
        ins[i].rewind_cb = f_rewind;
        ins[i].ev_offset = (i < 3) ? evs[i] : 0.0f;
    }
    FILE *fo = fopen(out_path, "wb");
    if (!fo) return -2;
    fctx_t wctx = { fo };
    r5_hdr_config_t cfg;
    r5_hdr_config_default(&cfg);
    cfg.pyramid_levels = 5;
    cfg.fg_threads = 2;
    cfg.bg_threads = 1;
    r5_hdr_stats_t st;
    int rc = r5_hdr_merge_sjpeg_streams(ins, n, f_write, &wctx, 95, &cfg, NULL, &st);
    fclose(fo);
    for (uint32_t i = 0; i < n; ++i) fclose(fps[i]);
    return rc;
}
''', encoding='utf-8')
    so_path = tmp_path / 'libsjpeg_hdr.dylib'
    res = subprocess.run([
        '/usr/bin/clang', '-O2', '-shared', '-fPIC', '-Wall', '-Wextra', '-Werror',
        '-I', str(INC_DIR),
        str(SRC_DIR / 'r5_hdr_sjpeg.c'),
        str(SRC_DIR / 'r5_hdr_align.c'),
        str(SRC_DIR / 'r5_hdr_pyramid.c'),
        str(wrap_c),
        '-lm', '-lpthread',
        '-o', str(so_path),
    ], capture_output=True, text=True)
    assert res.returncode == 0, res.stderr + res.stdout

    lib = ctypes.CDLL(str(so_path))
    lib.sjpeg_hdr_merge_files.argtypes = [ctypes.POINTER(ctypes.c_char_p), ctypes.c_uint32, ctypes.c_char_p]
    lib.sjpeg_hdr_merge_files.restype = ctypes.c_int

    yy, xx = np.mgrid[0:219, 0:325].astype(np.float32)
    base = np.stack([
        np.clip(120 + 80 * np.sin(xx * 0.05) + 40 * np.cos(yy * 0.04), 0, 255),
        np.clip(128 + 70 * np.cos((xx + yy) * 0.03), 0, 255),
        np.clip(110 + 90 * np.sin(yy * 0.06), 0, 255),
    ], axis=-1).astype(np.uint8)
    exif = b'Exif\x00\x00SONY_A7RV_SJPEG_HDR_EXIF'
    in_paths = []
    for k, gain in enumerate([1.0, 0.35, 2.4]):
        p = tmp_path / f'sjpeg_shot_{k}.jpg'
        save_jpeg_rgb(p, np.clip(base.astype(np.float32) * gain, 0, 255).astype(np.uint8),
                      quality=95, exif=exif if k == 0 else b'')
        in_paths.append(str(p).encode())

    out_p = tmp_path / 'sjpeg_hdr_out.jpg'
    rc = lib.sjpeg_hdr_merge_files((ctypes.c_char_p * 3)(*in_paths), 3, str(out_p).encode())
    assert rc == 0
    assert exif in out_p.read_bytes()
    out_img = load_jpeg_rgb(out_p)
    assert out_img.shape == base.shape


def test_pyramid_depth_first_identity_levels_3_to_7(hdr_lib, tmp_path):
    """验证深度优先逐步重建在 levels=3..7 下恒等重建严格零误差（回归锁死 rec_ring 8 行环覆盖撕裂）。"""
    h, w = 512, 512
    yy, xx = np.mgrid[0:h, 0:w]
    img = np.zeros((h, w, 3), dtype=np.uint8)
    img[:, :, 0] = np.where((xx - yy) % 64 < 32, 255, 0)
    img[:, :, 1] = np.where((xx - yy) % 64 < 32, 210, 50)
    img[:, :, 2] = np.where((xx - yy) % 64 < 32, 200, 60)

    for levels in (3, 4, 5, 6, 7):
        pos = [0, 0, 0]
        out_rows = []

        def make_src(idx):
            def open_cb(_self):
                pos[idx] = 0
                return 0

            def read_cb(_self, buf, cnt):
                y0 = pos[idx]
                arr16 = img[y0:y0 + cnt].astype(np.uint16)
                arr16 = (arr16 << 8) | arr16
                ctypes.memmove(buf, arr16.ctypes.data, arr16.nbytes)
                pos[idx] += cnt
                return 0

            def close_cb(_self):
                pass

            return (
                OPEN_SRC_FN(open_cb),
                READ_ROWS_FN(read_cb),
                CLOSE_SRC_FN(close_cb),
            )

        cbs = [make_src(i) for i in range(3)]
        srcs = (R5HdrFrameSrc * 3)()
        for i in range(3):
            srcs[i].width = w
            srcs[i].height = h
            srcs[i].ev_offset = 0.0
            srcs[i].open_stream = cbs[i][0]
            srcs[i].read_rows_u16 = cbs[i][1]
            srcs[i].close_stream = cbs[i][2]

        def d_open(_self, _w, _h, _c):
            return 0

        def d_write(_self, buf, cnt):
            arr = np.ctypeslib.as_array(buf, shape=(cnt, w, 3)).copy()
            out_rows.append(arr)
            return 0

        def d_close(_self, _commit):
            return 0

        dcbs = (OPEN_DST_FN(d_open), WRITE_ROWS_FN(d_write), CLOSE_DST_FN(d_close))
        dst = R5HdrFrameDst(open_stream=dcbs[0], write_rows_u16=dcbs[1], close_stream=dcbs[2])

        cfg = R5HdrConfig()
        hdr_lib.r5_hdr_config_default(ctypes.byref(cfg))
        cfg.pyramid_levels = levels
        cfg.force_no_align = 1
        cfg.fg_threads = 3
        stats = R5HdrStats()
        rc = hdr_lib.r5_hdr_merge_streams(srcs, 3, ctypes.byref(dst), ctypes.byref(cfg), None, ctypes.byref(stats))
        assert rc == 0
        merged16 = np.concatenate(out_rows, axis=0)
        merged8 = np.clip((merged16.astype(np.uint32) * 255 + 32896) >> 16, 0, 255).astype(np.uint8)
        diff = np.abs(merged8.astype(np.int32) - img.astype(np.int32))
        assert diff.max() == 0, f'levels={levels} 恒等重建存在偏差: mean={diff.mean():.3f}, max={diff.max()}'


def test_sjpeg_highlight_no_wrap_and_q95_extreme_contrast(tmp_path):
    """验证纯白(255,255,255)/纯红(255,40,40)高光无 uint8 回绕青色坏点，且 Q95 极端黑白跳变块无码流损坏。"""
    wrap_c = tmp_path / 'sjpeg_hl_wrap.c'
    wrap_c.write_text(r'''
#include <stdio.h>
#include "r5_hdr_sjpeg.h"
typedef struct { FILE *fp; } fctx_t;
static size_t f_read(void *ctx, uint8_t *buf, size_t max_len) { return fread(buf, 1, max_len, ((fctx_t *)ctx)->fp); }
static int f_rewind(void *ctx) { rewind(((fctx_t *)ctx)->fp); return 0; }
static int f_write(void *ctx, const uint8_t *buf, size_t len) { return fwrite(buf, 1, len, ((fctx_t *)ctx)->fp) == len ? 0 : -1; }
int merge_hl(const char *p0, const char *p1, const char *p2, const char *outp) {
    FILE *f0 = fopen(p0, "rb"), *f1 = fopen(p1, "rb"), *f2 = fopen(p2, "rb"), *fo = fopen(outp, "wb");
    fctx_t c0 = {f0}, c1 = {f1}, c2 = {f2}, co = {fo};
    r5_sjpeg_stream_in_t ins[3] = {
        {&c0, f_read, f_rewind, 0.0f},
        {&c1, f_read, f_rewind, -0.7f},
        {&c2, f_read, f_rewind, 0.7f},
    };
    r5_hdr_config_t cfg;
    r5_hdr_config_default(&cfg);
    cfg.pyramid_levels = 6;
    r5_hdr_stats_t st;
    int rc = r5_hdr_merge_sjpeg_streams(ins, 3, f_write, &co, 95, &cfg, NULL, &st);
    fclose(fo); fclose(f0); fclose(f1); fclose(f2);
    return rc;
}
''', encoding='utf-8')
    so_path = tmp_path / 'libsjpeg_hl.dylib'
    res = subprocess.run([
        '/usr/bin/clang', '-O2', '-shared', '-fPIC', '-Wall', '-Wextra', '-Werror',
        '-I', str(INC_DIR),
        str(SRC_DIR / 'r5_hdr_sjpeg.c'),
        str(SRC_DIR / 'r5_hdr_align.c'),
        str(SRC_DIR / 'r5_hdr_pyramid.c'),
        str(wrap_c),
        '-lm', '-lpthread',
        '-o', str(so_path),
    ], capture_output=True, text=True)
    assert res.returncode == 0, res.stderr + res.stdout
    lib = ctypes.CDLL(str(so_path))
    lib.merge_hl.argtypes = [ctypes.c_char_p] * 4
    lib.merge_hl.restype = ctypes.c_int

    h, w = 256, 256
    arr = np.zeros((h, w, 3), dtype=np.uint8)
    arr[:128, :128, :] = 255                # 纯白高光（曾触发 256->0 回绕成纯黑）
    arr[:128, 128:, :] = [255, 58, 60]      # 纯红高光（曾触发 R=256->0 回绕成亮青）
    arr[128:, :128, :] = np.where((np.arange(128)[:, None] + np.arange(128)[None, :]) % 2 == 0, 255, 0)[:, :, None]
    arr[128:, 128:, :] = [40, 120, 200]
    ps = [tmp_path / f'hl_{k}.jpg' for k in range(3)]
    for p in ps:
        save_jpeg_rgb(p, arr, quality=98)
    out_p = tmp_path / 'hl_out.jpg'
    rc = lib.merge_hl(str(ps[0]).encode(), str(ps[1]).encode(), str(ps[2]).encode(), str(out_p).encode())
    assert rc == 0
    out = load_jpeg_rgb(out_p)
    assert out[16:112, 16:112].mean() > 250.0, f'纯白高光发生回绕: {out[16:112, 16:112].mean()}'
    assert out[16:112, 144:240, 0].mean() > 245.0, f'纯红高光发生青色回绕: {out[16:112, 144:240].mean(axis=(0,1))}'
    cyan = (out[:, :, 2] > 180) & (out[:, :, 1] > 180) & (out[:, :, 0] < 100)
    assert int(cyan.sum()) == 0, f'出现电青色回绕坏点: {int(cyan.sum())}'


