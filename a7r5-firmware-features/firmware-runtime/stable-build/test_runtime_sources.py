"""验证当前稳定版保留的运行时行为约束。"""
import ctypes
import json
from pathlib import Path
import struct
import subprocess

HERE = Path(__file__).resolve().parent
RUNTIME_TREE = HERE / 'source-tree/a7r5-firmware-features/firmware-runtime'
UPSTREAM_INC = HERE.parent / 'dependencies/native12-combined/upstream/firmware/r5/src/import'


def test_stable_sources_preserve_debounce_and_lens_support():
    unified_text = (RUNTIME_TREE / 'runtime/unified-look.c').read_text()
    build_text = (RUNTIME_TREE / 'build.py').read_text()
    assert 'if(flow.queued && flow.next_slot==slot && flow.next_row==row && !r5_tune_pending_changed(slot))return 0;' in unified_text
    assert 'if(!flow.active && !busy())pump(1);' in unified_text
    assert 'if(flow.active || busy()){flow.queued=1;flow.next_slot=slot;flow.next_row=mid();return;}' in unified_text
    for forbidden in ('confirm_target', 'sync_custom_tab', 'r5_filter_recovery_retry', 'r5_filter_e4_stalled'):
        assert forbidden not in unified_text
    assert 'apply_lens_af' in build_text
    assert '0x356152c' in build_text
    assert 'six_apply_ap' not in build_text


def test_r5_tune_overlay_sanitizes_bw_and_se_for_custom_looks(tmp_path):
    """实测编译 r5_tune425.c，验证自定义滤镜生效时将 BW(5)/SE(13) 覆写为 ST(0)，退出时原样放行。"""
    harness = tmp_path / 'harness.c'
    harness.write_text(r'''
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "r5_tune425.h"
#include "r5_stable_io425.h"
#include "r5_filter_selection423.h"

/* 最小化离线测试桩 */
static uint8_t mock_tune_file[8192];
static size_t mock_tune_len = 0;
uint8_t r5_stable_scratch425[R5_STABLE_SCRATCH_BYTES];
int r5_stable_read425(struct r5_lut_directory *d, unsigned id, uint8_t *b, size_t c, size_t *n) {
    (void)d;
    if (id == R5_STABLE_TUNE && mock_tune_len > 0 && mock_tune_len <= c) {
        memcpy(b, mock_tune_file, mock_tune_len);
        if (n) *n = mock_tune_len;
        return 0;
    }
    if (n) *n = 0;
    return 1;
}
int r5_stable_publish425(struct r5_lut_directory *d, unsigned id, const uint8_t *b, size_t n) {
    (void)d;
    if (id == R5_STABLE_TUNE && n <= sizeof(mock_tune_file)) {
        memcpy(mock_tune_file, b, n);
        mock_tune_len = n;
    }
    return 0;
}
int r5_stable_remove425(struct r5_lut_directory *d, unsigned id) { (void)d; (void)id; return 0; }
unsigned r5_filter_selection_recovery(void) { return 0; }
int r5_filter_selection_save(struct r5_lut_directory *d, unsigned n) { (void)d; (void)n; return 0; }

void reset_mock_tune_file(void) { mock_tune_len = 0; }

void load_mock_tune_file(const uint8_t *buf, size_t n) {
    if (n <= sizeof(mock_tune_file)) {
        memcpy(mock_tune_file, buf, n);
        mock_tune_len = n;
    }
}

int setup_slot1_active(int active) {
    static struct r5_look_set set;
    memset(&set, 0, sizeof(set));
    set.valid_mask = 1u;
    set.look[0].cc1[0][0] = 0x1234;
    struct r5_lut_directory d;
    memset(&d, 0, sizeof(d));
    if (r5_tune_library(&d, &set) != 0) return -1;
    int32_t init[8] = {0, 0, 0, 0, 0, 3, 3, 0};
    if (r5_tune_seed(1u, init) != 0) return -2;
    return r5_tune_prepare(active ? 1u : 0u, 0);
}

int setup_slot1_with_preset_and_identity(uint8_t tune_mask, const int8_t preset[8], uint8_t out_key[32]) {
    static struct r5_look_set set;
    memset(&set, 0, sizeof(set));
    set.valid_mask = 1u;
    set.look[0].cc1[0][0] = 0x5678;
    set.look[0].tune_mask = tune_mask;
    memcpy(set.look[0].tune_preset, preset, 8);
    if (out_key) r5_tune_identity(&set.look[0], out_key);
    struct r5_lut_directory d;
    memset(&d, 0, sizeof(d));
    if (r5_tune_library(&d, &set) != 0) return -1;
    return r5_tune_prepare(1u, 0);
}
''', encoding='utf-8')
    contract = json.loads((RUNTIME_TREE / 'layout.json').read_text(encoding='utf-8'))
    contract_hdr = '#ifndef R5_NATIVE24_CONTRACT_H\n#define R5_NATIVE24_CONTRACT_H\n'
    contract_hdr += ''.join(
        f'#define R5_N24_{key.upper()} {value}u\n'
        for key, value in contract.items()
        if isinstance(value, int)
    )
    contract_hdr += '#endif\n'
    (tmp_path / 'r5_native24_contract.h').write_text(contract_hdr, encoding='utf-8')

    # 与 derive.py 一致的 24 槽 v6 sd_native_look.h 派生头
    sd_look_text = (UPSTREAM_INC / 'sd_native_look.h').read_text(encoding='utf-8')
    sd_look_text = sd_look_text.replace('#define R5_LOOK_SLOTS 12u', '#define R5_LOOK_SLOTS 24u', 1)
    sd_look_text = sd_look_text.replace(
        '#define R5_LOOK_RECORD 2452u',
        '#define R5_LOOK_RECORD_V4 2452u\n#define R5_LOOK_RECORD 2476u',
        1,
    )
    sd_look_text = sd_look_text.replace(
        '    uint8_t grid_padding;\n};',
        '    uint8_t grid_padding;\n'
        '    uint16_t knee_mode, ygain0, knee_point, knee_slope;\n'
        '    uint8_t tune_mask;\n'
        '    int8_t tune_preset[8];\n'
        '    uint8_t ext_padding[3];\n'
        '};',
        1,
    )
    (tmp_path / 'sd_native_look.h').write_text(sd_look_text, encoding='utf-8')

    so = tmp_path / 'libr5tune_test.dylib'
    res = subprocess.run([
        '/usr/bin/clang', '-O2', '-shared', '-fPIC', '-Wall', '-Wextra', '-Werror',
        '-I', str(tmp_path),
        '-I', str(RUNTIME_TREE / 'runtime'),
        '-I', str(UPSTREAM_INC),
        str(RUNTIME_TREE / 'runtime/r5_tune425.c'),
        str(harness),
        '-o', str(so),
    ], capture_output=True, text=True)
    assert res.returncode == 0, res.stderr + res.stdout

    lib = ctypes.CDLL(str(so))
    lib.setup_slot1_active.argtypes = [ctypes.c_int]
    lib.setup_slot1_active.restype = ctypes.c_int
    lib.r5_tune_overlay.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    lib.r5_tune_overlay.restype = ctypes.c_int

    wire_ids = (0x4030, 0x40f3, 0x40f4, 0x40f5, 0x4031, 0x4032, 0x40f6, 0x40f7)
    wire_offs = (0x1cc, 0x6dc, 0x6e8, 0x6f4, 0x1d8, 0x1e4, 0x700, 0x70c)

    def make_big_packet(look_wire: int, tune_in=(0, 0, 0, 0, 0, 3, 3, 0)):
        buf = bytearray(0x960)
        buf[0x1c0] = 5
        struct.pack_into('<H', buf, 0x1c2, 0x402f)
        buf[0x1c8] = look_wire
        for wid, off, val in zip(wire_ids, wire_offs, tune_in):
            buf[off] = 5
            struct.pack_into('<H', buf, off + 2, wid)
            buf[off + 8] = val & 0xff
        return (ctypes.c_ubyte * 0x960).from_buffer(buf), buf

    def make_single_402f(look_wire: int):
        buf = bytearray(12)
        buf[0] = 5
        struct.pack_into('<H', buf, 2, 0x402f)
        buf[8] = look_wire
        return (ctypes.c_ubyte * 12).from_buffer(buf), buf

    # 1. 自定义滤镜启用态：无论入包 0x402f 是哪一种原厂外观还是自定义外观 1..6 映射值（全部 0..25 非 0/0xff 值），
    #    均无条件锚定为 ST(0)，8 项空间微调无论原厂入包带什么值均锚定到 ST 中性 (0,0,0,0,0,3,3,0)；0xff (PP/关) 保持不动
    lib.reset_mock_tune_file()
    assert lib.setup_slot1_active(1) == 0
    vv_like_tune = (3, -2, 2, 1, 4, 6, 4, 2)
    st_neutral = (0, 0, 0, 0, 0, 3, 3, 0)
    for wire_in in range(0, 26):
        cbuf, raw = make_big_packet(wire_in, vv_like_tune)
        assert lib.r5_tune_overlay(cbuf, 0x960) == 255
        assert raw[0x1c8] == 0
        out_tune = tuple(struct.unpack('<b', bytes([raw[off + 8]]))[0] for off in wire_offs)
        assert out_tune == st_neutral

        sbuf, sraw = make_single_402f(wire_in)
        assert lib.r5_tune_overlay(sbuf, 12) == 0
        assert sraw[8] == 0

    # 0xff (关闭/图片配置文件) 原样保留
    sbuf, sraw = make_single_402f(0xff)
    assert lib.r5_tune_overlay(sbuf, 12) == 0
    assert sraw[8] == 0xff

    # 2. 自定义滤镜关闭态（原厂外观）：全部原厂外观 ID 与原厂 8 项参数 100% 原样放行！
    assert lib.setup_slot1_active(0) == 0
    for wire_in in (0, 1, 2, 5, 13, 15, 16, 18, 20):
        cbuf, raw = make_big_packet(wire_in, vv_like_tune)
        assert lib.r5_tune_overlay(cbuf, 0x960) == 0
        assert raw[0x1c8] == wire_in
        out_tune = tuple(struct.unpack('<b', bytes([raw[off + 8]]))[0] for off in wire_offs)
        assert out_tune == vv_like_tune

        sbuf, sraw = make_single_402f(wire_in)
        assert lib.r5_tune_overlay(sbuf, 12) == 0
        assert sraw[8] == wire_in

    # 3. 历史 R5TUNE.BIN 污染自愈测试：
    #    构造含旧版 VV 非 ST 初始基准 (2,1,-1,1,3,6,5,2) + 用户相对偏移 (1,-1,0,0,0,1,0,0) 的 v2 R5TUNE.BIN，
    #    重新加载带 v6 预设（mask=0x03, contrast=-2, highlights=+3）的滤镜后，
    #    验证 initial[8] 被刷新为 (-2,+3,0,0,0,3,3,0) 且用户相对偏移完整保留 -> 最终输出 (-1,+2,0,0,0,4,3,0)！
    import zlib
    lib.load_mock_tune_file.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    lib.setup_slot1_with_preset_and_identity.argtypes = [ctypes.c_ubyte, ctypes.c_void_p, ctypes.c_void_p]
    lib.setup_slot1_with_preset_and_identity.restype = ctypes.c_int

    preset_arr = (ctypes.c_byte * 8)(-2, 3, 0, 0, 0, 0, 0, 0)
    key_out = (ctypes.c_ubyte * 32)()
    lib.reset_mock_tune_file()
    assert lib.setup_slot1_with_preset_and_identity(0x03, preset_arr, key_out) == 0

    legacy_initial = (2, 1, -1, 1, 3, 6, 5, 2)
    user_offset = (1, -1, 0, 0, 0, 1, 0, 0)
    tune_blob = bytearray(64 + 48)
    tune_blob[0:8] = b'R5TUNE2\x00'
    struct.pack_into('<IIIIII', tune_blob, 8, 2, 1, 1, 0, 0, 0)
    tune_blob[64:96] = bytes(key_out)
    for j in range(8):
        tune_blob[96 + j] = legacy_initial[j] & 0xff
        tune_blob[104 + j] = user_offset[j] & 0xff
    crc_val = zlib.crc32(bytes(tune_blob[:24]) + b'\x00\x00\x00\x00' + bytes(tune_blob[28:])) & 0xffffffff
    struct.pack_into('<I', tune_blob, 24, crc_val)

    raw_blob = (ctypes.c_ubyte * len(tune_blob)).from_buffer(tune_blob)
    lib.load_mock_tune_file(raw_blob, len(tune_blob))
    assert lib.setup_slot1_with_preset_and_identity(0x03, preset_arr, None) == 0

    cbuf, raw = make_big_packet(5, vv_like_tune)
    assert lib.r5_tune_overlay(cbuf, 0x960) == 255
    assert raw[0x1c8] == 0
    out_tune = tuple(struct.unpack('<b', bytes([raw[off + 8]]))[0] for off in wire_offs)
    # 预期基线 (-2, 3, 0, 0, 0, 3, 3, 0) + 用户相对偏移 (1, -1, 0, 0, 0, 1, 0, 0) = (-1, 2, 0, 0, 0, 4, 3, 0)
    assert out_tune == (-1, 2, 0, 0, 0, 4, 3, 0)
