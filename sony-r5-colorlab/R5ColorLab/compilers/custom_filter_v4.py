"""R5配方编解码：保留v4十二槽与v5二十四槽，扩展4.32固件的v6（R5CUST6，含高光基线与8项质感预设），不访问设备。"""
from pathlib import Path
import argparse
import hashlib
import json
import struct
import zlib

ROOT = Path(__file__).resolve().parents[1]
AP_SHA = '8ee4d5876b7e127df39f8f820b9d21834c300ff895e02ca522636ed4733efc4b'
CP_SHA = '8e9e26bf2e4b93fa5142e961dcf21cb0f43f8871283814be2dcfb0a694cb5a32'
NATIVE_NAMES = ('ST', 'PT', 'NT', 'VV', 'VV2', 'FL', 'FL2', 'FL3', 'IN', 'SH', 'BW', 'SE')
SCHEMA = 'r5-custom-filter-config/4'
MAGIC = b'R5CUST4\0'
SCHEMAS = {
    4: SCHEMA,
    5: 'r5-custom-filter-config/5',
    6: 'r5-custom-filter-config/6',
}
MAGICS = {4: MAGIC, 5: b'R5CUST5\0', 6: b'R5CUST6\0'}
SLOT_LIMIT = 24
HEADER, RECORD, RECORD_V6 = 128, 2452, 2476
MAXIMUM = HEADER + RECORD_V6 * SLOT_LIMIT
MAX_JSON = 2 * 1024 * 1024
CC1_ENDPOINT_MIN = (-1024,) * 4 + (0,) * 4
CC1_ENDPOINT_MAX = 1023
MATRIX_MIN, MATRIX_MAX = -8192, 8191
BASE_ENTRY_KEYS = frozenset(
    'number short_name full_name cc1_delta block13 gamma_native_129 grid_5x9x9'.split()
)
V6_EXT_KEYS = frozenset(
    'knee_mode ygain0 knee_point knee_slope tune_mask tune_preset'.split()
)
TUNE_LO = (-9, -9, -9, 0, -9, 0, 1, 0)
TUNE_HI = (9, 9, 9, 9, 9, 9, 5, 9)
HIGHLIGHT_BASELINES = {
    'st': (0, 0, 0, 0),
    'fl': (1, 0, 0, 0),
    'pt': (1, 0, 0, 0),
}
DEFAULT_HIGHLIGHT_BASELINE = 'pt'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def unique(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError('Duplicate key: ' + key)
        result[key] = value
    return result


def load(path):
    def nonfinite(value):
        raise ValueError('Nonfinite value: ' + value)
    if Path(path).stat().st_size > MAX_JSON:
        raise ValueError('Configuration exceeds 2 MiB')
    return json.loads(Path(path).read_text(), object_pairs_hook=unique, parse_constant=nonfinite)


def keys(obj, required):
    if type(obj) is not dict or set(obj) != set(required.split()):
        raise ValueError('Unexpected or missing configuration fields')


def integers(values, dimensions, lo, hi):
    if type(values) is not list or len(values) != dimensions[0]:
        raise ValueError('Wrong parameter dimensions')
    if len(dimensions) > 1:
        return [v for row in values for v in integers(row, dimensions[1:], lo, hi)]
    if any(type(v) is not int or not lo <= v <= hi for v in values):
        raise ValueError('Integer parameter outside supported range')
    return values


def name_bytes(value, capacity):
    if type(value) is not str or any(ord(c) < 32 or 127 <= ord(c) <= 159 or
                                   0xd800 <= ord(c) <= 0xdfff for c in value):
        raise ValueError('Name must contain UTF-8 text without control characters')
    encoded = value.encode('utf-8')
    if not 1 <= len(encoded) < capacity:
        raise ValueError(f'Name must contain 1..{capacity-1} UTF-8 bytes')
    return encoded


def zero_grid():
    return dict(coefficients=[[[[0]*9 for _ in range(9)] for _ in range(5)] for _ in range(3)])


def knee_valid(mode, y0, kp, ks):
    """核验高光基线参数（与 4.32 固件 derive.py knee_valid 完全一致）。"""
    if any(type(v) is not int for v in (mode, y0, kp, ks)):
        return False
    if mode in (0, 1):
        return (y0 | kp | ks) == 0
    if mode == 2:
        return 256 <= y0 <= 1024 and 256 <= kp <= 4096 and 256 <= ks <= 4096
    return False


def tune_preset_valid(mask, preset):
    """核验 8 项空间质感预设（与 4.32 固件 derive.py tune_preset_valid 完全一致）。"""
    if type(mask) is not int or not 0 <= mask <= 255:
        return False
    if type(preset) is not list or len(preset) != 8 or any(type(v) is not int for v in preset):
        return False
    for i, val in enumerate(preset):
        if mask & (1 << i):
            if not TUNE_LO[i] <= val <= TUNE_HI[i]:
                return False
        elif val != 0:
            return False
    return True


def resolve_highlight_baseline(spec):
    """将高光基线标识（pt / st / fl / 自定义 dict）解析为 (knee_mode, ygain0, knee_point, knee_slope)。"""
    if isinstance(spec, str):
        key = spec.strip().lower()
        if key in HIGHLIGHT_BASELINES:
            return HIGHLIGHT_BASELINES[key]
        raise ValueError(f'不支持的高光基线：{spec}（可选 st / fl 或自定义 dict）')
    if isinstance(spec, dict):
        if 'mode' in spec and 'knee_mode' not in spec:
            m = spec['mode']
            if isinstance(m, str) and m.strip().lower() in HIGHLIGHT_BASELINES:
                return HIGHLIGHT_BASELINES[m.strip().lower()]
            if isinstance(m, str) and m.strip().lower() == 'custom':
                mode = 2
            else:
                mode = m
        else:
            mode = spec.get('knee_mode', 0)
        y0 = spec.get('ygain0', 0)
        kp = spec.get('knee_point', 0)
        ks = spec.get('knee_slope', 0)
        if not knee_valid(mode, y0, kp, ks):
            raise ValueError('自定义高光基线参数超出合法范围')
        return (mode, y0, kp, ks)
    raise ValueError('高光基线配置格式无效')


def apply_highlight_baseline(entries, spec):
    """为一组条目写入统一高光基线扩展字段（不修改原列表），用于打包 R5CUST6。"""
    mode, y0, kp, ks = resolve_highlight_baseline(spec)
    result = []
    for entry in entries:
        item = dict(entry)
        item['knee_mode'] = mode
        item['ygain0'] = y0
        item['knee_point'] = kp
        item['knee_slope'] = ks
        item.setdefault('tune_mask', 0)
        item.setdefault('tune_preset', [0] * 8)
        result.append(item)
    return result


def enforce_v6_baseline(value, baseline=DEFAULT_HIGHLIGHT_BASELINE):
    """校验原配置后统一注入固定高光基线，并强制升级为 R5CUST6 (v6) 配方结构。"""
    pack(value)
    entries = apply_highlight_baseline(value['entries'], baseline)
    upgraded = config(entries, version=6)
    for k in ('model', 'baseline_ap_sha256', 'baseline_cp_sha256'):
        if value.get(k):
            upgraded[k] = value[k]
    return upgraded


def config(entries, version=None):
    if type(entries) is not list or any(type(e) is not dict or type(e.get('number')) is not int for e in entries):
        raise ValueError('配置必须是带整数槽号的列表')
    if version is None:
        if any(V6_EXT_KEYS.intersection(e.keys()) for e in entries):
            version = 6
        else:
            version = 5 if any(e['number'] > 12 for e in entries) else 4
    if type(version) is not int or version not in SCHEMAS:
        raise ValueError('仅支持BIN v4、v5或v6')
    return dict(schema=SCHEMAS[version], model='ILCE-7RM5', baseline_ap_sha256=AP_SHA,
                baseline_cp_sha256=CP_SHA, entries=entries)


def format_version(value):
    for version, schema in SCHEMAS.items():
        if value.get('schema') == schema:
            return version
    raise ValueError('Expected R5 custom filter v4/v5/v6 schema')


def pack(value):
    keys(value, 'schema model baseline_ap_sha256 baseline_cp_sha256 entries')
    version = format_version(value)
    limit = 12 if version == 4 else SLOT_LIMIT
    rec_size = RECORD_V6 if version == 6 else RECORD
    if (value['model'] != 'ILCE-7RM5' or
            value['baseline_ap_sha256'] != AP_SHA or value['baseline_cp_sha256'] != CP_SHA):
        raise ValueError('Expected R5 custom filter v4/v5/v6 and verified baseline')
    entries = value['entries']
    if type(entries) is not list or not 0 <= len(entries) <= limit:
        raise ValueError(f'Expected 0..{limit} custom filter records')
    records, slots = [], set()
    for entry in entries:
        if version == 6:
            if type(entry) is not dict or not BASE_ENTRY_KEYS.issubset(entry.keys()) or not set(entry).issubset(BASE_ENTRY_KEYS | V6_EXT_KEYS):
                raise ValueError('Unexpected or missing v6 configuration fields')
        else:
            keys(entry, 'number short_name full_name cc1_delta block13 gamma_native_129 grid_5x9x9')
        slot = entry['number']
        if type(slot) is not int or not 1 <= slot <= limit or slot in slots:
            raise ValueError('Invalid/duplicate configuration number')
        slots.add(slot)
        short = name_bytes(entry['short_name'], 24)
        full = name_bytes(entry['full_name'], 64)
        cc1 = integers(entry['cc1_delta'], [3, 8], -32768, 32767)
        for group in range(3):
            absolute = [cc1[i] + (cc1[8*group+i] if group else 0) for i in range(8)]
            if any(not lo <= v <= CC1_ENDPOINT_MAX for lo, v in zip(CC1_ENDPOINT_MIN, absolute)):
                raise ValueError('CC1 absolute endpoint exceeds native range')
        matrix = integers(entry['block13'], [3, 16, 6], MATRIX_MIN, MATRIX_MAX)
        gamma = integers(entry['gamma_native_129'], [129], 0, 131071)
        if gamma[0] != 0 or any(a > b for a, b in zip(gamma, gamma[1:])):
            raise ValueError('Gamma must be monotone with zero origin')
        keys(entry['grid_5x9x9'], 'coefficients')
        grid = integers(entry['grid_5x9x9']['coefficients'], [3, 5, 9, 9], -64, 63)
        record = bytearray(rec_size)
        struct.pack_into('<I24s64s24h288h129I1215b', record, 0,
                         slot, short, full, *cc1, *matrix, *gamma, *grid)
        if version == 6:
            knee_mode = entry.get('knee_mode', 0)
            ygain0 = entry.get('ygain0', 0)
            knee_point = entry.get('knee_point', 0)
            knee_slope = entry.get('knee_slope', 0)
            if not knee_valid(knee_mode, ygain0, knee_point, knee_slope):
                raise ValueError('Invalid v6 knee/ygain parameters')
            tune_mask = entry.get('tune_mask', 0)
            tune_preset = entry.get('tune_preset', [0] * 8)
            if not tune_preset_valid(tune_mask, tune_preset):
                raise ValueError('Invalid v6 tune_mask/tune_preset parameters')
            struct.pack_into('<4HB8b', record, 2448,
                             knee_mode, ygain0, knee_point, knee_slope,
                             tune_mask, *tune_preset)
        records.append((slot, record))
    output = bytearray(HEADER + rec_size*len(records))
    struct.pack_into('<8s6I16s32s32s', output, 0, MAGICS[version], version, HEADER, len(output), len(records),
                     sum(1 << (s-1) for s in slots), 0, b'ILCE-7RM5',
                     bytes.fromhex(AP_SHA), bytes.fromhex(CP_SHA))
    for index, (_, record) in enumerate(sorted(records)):
        output[HEADER+index*rec_size:HEADER+(index+1)*rec_size] = record
    struct.pack_into('<I', output, 112, zlib.crc32(output))
    return bytes(output)


def unpack(data):
    """Strict decode by canonical reconstruction; rejects old formats/padding."""
    if not HEADER <= len(data) <= MAXIMUM:
        raise ValueError('Invalid BIN size')
    version = struct.unpack_from('<I', data, 8)[0]
    if (version not in MAGICS or data[:8] != MAGICS[version] or
            struct.unpack_from('<2I', data, 12) != (HEADER, len(data))):
        raise ValueError('Expected custom filter v4/v5/v6 BIN')
    limit = 12 if version == 4 else SLOT_LIMIT
    rec_size = RECORD_V6 if version == 6 else RECORD
    count = struct.unpack_from('<I', data, 20)[0]
    if count > limit or len(data) != HEADER + rec_size*count:
        raise ValueError('Invalid record count')
    entries = []
    for i in range(count):
        at = HEADER+i*rec_size
        def text_at(offset, capacity):
            raw = data[at+offset:at+offset+capacity]
            return raw.split(b'\0', 1)[0].decode('utf-8')
        cc1 = struct.unpack_from('<24h', data, at+92)
        block = struct.unpack_from('<288h', data, at+140)
        grid = struct.unpack_from('<1215b', data, at+1232)
        entry = dict(number=struct.unpack_from('<I', data, at)[0],
            short_name=text_at(4, 24), full_name=text_at(28, 64),
            cc1_delta=[list(cc1[g*8:g*8+8]) for g in range(3)],
            block13=[[list(block[g*96+s*6:g*96+s*6+6]) for s in range(16)] for g in range(3)],
            gamma_native_129=list(struct.unpack_from('<129I', data, at+716)),
            grid_5x9x9=dict(coefficients=[[[list(grid[c*405+y*81+u*9:c*405+y*81+u*9+9])
                for u in range(9)] for y in range(5)] for c in range(3)]))
        if version == 6:
            knee_mode, ygain0, knee_point, knee_slope = struct.unpack_from('<4H', data, at+2448)
            tune_mask = data[at+2456]
            tune_preset = list(struct.unpack_from('<8b', data, at+2457))
            entry.update(
                knee_mode=knee_mode,
                ygain0=ygain0,
                knee_point=knee_point,
                knee_slope=knee_slope,
                tune_mask=tune_mask,
                tune_preset=tune_preset,
            )
        entries.append(entry)
    result = config(entries, version)
    if pack(result) != data:
        raise ValueError('Invalid CRC, baseline, order, text padding or reserved bytes')
    return result


def from_fit(path, capture, slot, short_name, full_name, gamma_endpoint128=None):
    """Quantize the existing checked fit parameters into the independent v4 format."""
    import sys
    sys.path[:0] = [str(ROOT/'scripts')]
    from edit_native_recipe import read
    recipe = load(path)
    if (recipe.get('additional_compensation_matrix_enabled') is not False or
            recipe.get('compensation_grid_enabled') is not False or 'pc_residual' in recipe):
        raise ValueError('Only uncompensated native fits accepted')
    validated, _ = read(path, capture, recipe['source']['context'], None)
    parameters = validated['parameters']
    raw = parameters['cc1_direct_raw']
    rounded = [raw[i] for i in (1, 2, 3, 0)] + [min(1023, (raw[i]+1)//2) for i in (5, 6, 7, 4)]
    payload = bytes.fromhex(parameters['matrix_780f_hex'])
    matrix = [[struct.unpack_from('<h', payload, 24+2*(16*k+(s^1)))[0] >> 2
               for k in range(6)] for s in range(16)]
    preset=json.loads((ROOT/'data/presets.json').read_text(encoding='utf-8'))
    if preset['source_cp_sha256']!=CP_SHA:raise ValueError('CP provenance mismatch')
    curve=preset['native_ST_gamma_file_offset'];native_endpoint=preset['ST_gamma'][128]
    endpoint = native_endpoint if gamma_endpoint128 is None else gamma_endpoint128
    if type(endpoint) is not int or not 0 <= endpoint <= 131071:
        raise ValueError('Native final ordinate outside supported range')
    from native_gamma import from_raw, raw_projection, validate
    target = parameters['gamma_7806_y']
    if 'gamma_native_129' in parameters:
        gamma = validate(parameters['gamma_native_129']).tolist()
        endpoint = gamma[-1]
    else:
        gamma = from_raw(target).tolist()
        if gamma_endpoint128 is not None:
            gamma[-1] = endpoint
    endpoint = gamma[-1]
    result = config([dict(number=slot, short_name=short_name, full_name=full_name,
        cc1_delta=[rounded, [0]*8, [0]*8], block13=[matrix, matrix, matrix],
        gamma_native_129=gamma, grid_5x9x9=zero_grid())])
    pack(result)
    back = [rounded[i] for i in (3, 0, 1, 2)] + [2*rounded[i] for i in (7, 4, 5, 6)]
    audit = dict(schema='r5-custom-filter-fit-conversion/4', recipe_sha256=sha(Path(path).read_bytes()),
        source_cp_sha256=CP_SHA, native_ST_gamma_file_offset=hex(curve),
        firmware_required='native24-combined' if format_version(result) == 5 else '4.23',
        format_version=format_version(result), config_number_is_independent=True, grid_required=True, grid_is_zero=True,
        cc1_raw_max_quantization_error=max(abs(a-b) for a, b in zip(raw, back)),
        gamma_raw_max_quantization_error=max(abs(a-int(b)) for a,b in zip(target,raw_projection(gamma))),
        gamma_point128=endpoint, original_ST_gamma_point128=native_endpoint,
        gamma_ancillary_policy='runtime actual Creative Look tail preserved; never serialized',
        matrix_coefficients_bitfield_equal=all(((matrix[s][k]<<2)&0xfffc) ==
            (struct.unpack_from('<H', payload, 24+2*(16*k+(s^1)))[0]&0xfffc)
            for s in range(16) for k in range(6)), camera_tested=False)
    return result, audit


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('config', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--format', choices=('auto', '4', '5', '6'), default='6',
                        help='默认输出 R5CUST6；auto 按配置自动判定；强制 v4/v5 需配合 --highlight-baseline none')
    parser.add_argument('--highlight-baseline', choices=('pt', 'st', 'fl', 'none'), default=None,
                        help='固定所有槽位高光基线（默认 pt=原厂PT/FL基线，st=原厂ST基线，fl=FL基线，none=不写入扩展字段）')
    args = parser.parse_args()
    value = load(args.config)
    pack(value)
    entries = value['entries']
    target_version = None if args.format == 'auto' else int(args.format)
    hb = args.highlight_baseline
    if target_version in (4, 5):
        if hb not in (None, 'none'):
            raise ValueError('固定高光基线需要 R5CUST6（不可与 --format 4/5 混用）')
        entries = [{k: v for k, v in e.items() if k not in V6_EXT_KEYS} for e in entries]
        value = config(entries, target_version)
    elif hb == 'none':
        if target_version == 6:
            entries = apply_highlight_baseline(entries, DEFAULT_HIGHLIGHT_BASELINE)
        value = config(entries, target_version)
    else:
        baseline = DEFAULT_HIGHLIGHT_BASELINE if hb is None else hb
        value = enforce_v6_baseline(value, baseline=baseline)
    payload = pack(value)
    with args.output.open('xb') as stream:
        stream.write(payload)
    version = format_version(value)
    firmware = '4.32' if version == 6 else ('native24-combined' if version == 5 else '4.23')
    print(json.dumps(dict(bytes=len(payload), sha256=sha(payload), version=version,
                          firmware=firmware)))


if __name__ == '__main__':
    main()
