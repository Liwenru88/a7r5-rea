import sys
from pathlib import Path

WEB_DIR = Path(__file__).resolve().parents[1] / 'web'
if str(WEB_DIR) not in sys.path:
    sys.path.insert(0, str(WEB_DIR))

import pytest
import core
import export_policy423
import filter_library


import io
from PIL import Image
import live_samples


def test_catalog_scans_all_filters():
    cat = filter_library.catalog()
    assert cat['slot_limit'] == 24
    assert len(cat['categories']) >= 9
    assert len(cat['filters']) >= 101
    by_key = {item['key']: item for item in cat['filters']}
    assert 'Kodak/Gold200' in by_key
    assert 'Kodak/500T' in by_key
    assert 'Fuji Negative/PRO400H' in by_key
    assert not (Path(cat['filters_dir']) / '_samples').exists()
    assert cat['base_samples'] == []
    assert cat['sample_long_edge'] == 960
    temp_ids = [t['id'] for t in cat['sample_temperatures']]
    assert temp_ids == [
        'rel_warm',
        'rel_shot',
        'rel_cool',
        'abs_3200k',
        'abs_5500k',
        'abs_7500k',
    ]


def test_live_samples_memory_render_and_empty_fallback(monkeypatch):
    meta = live_samples.public_metadata()
    if meta['sample_mode'] == 'live':
        assert len(meta['sample_scenes']) == 15
        scene0 = meta['sample_scenes'][0]
        thumb_bytes = live_samples.thumb_jpeg(scene0['id'])
        thumb_img = Image.open(io.BytesIO(thumb_bytes))
        assert max(thumb_img.size) <= live_samples.THUMB_LONG_EDGE

        full_bytes = live_samples.render_sample_jpeg('Kodak/Gold200', scene0['id'], 'rel_warm', size='full')
        full_img = Image.open(io.BytesIO(full_bytes))
        assert max(full_img.size) == 960

        grid_bytes = live_samples.render_sample_jpeg('_base', scene0['id'], 'abs_5500k', size='grid')
        grid_img = Image.open(io.BytesIO(grid_bytes))
        assert max(grid_img.size) == 480
        assert not (filter_library.filters_root() / '_samples').exists()

    monkeypatch.setenv('R5_SAMPLE_ARW_DIR', '')
    monkeypatch.setattr(live_samples, 'list_scenes', lambda: [])
    cat_empty = filter_library.catalog()
    assert cat_empty['sample_mode'] == 'none'
    assert cat_empty['sample_scenes'] == []
    assert len(cat_empty['sample_temperatures']) == 6


def test_pack_v4_and_v5_bundles():
    cat = filter_library.catalog()
    all_keys = [item['key'] for item in cat['filters']]
    assert len(all_keys) == 248
    assert all(item['format_version'] == 6 for item in cat['filters'])

    # 默认强制导出 R5CUST6 + 固定 PT 高光基线 (knee_mode=1)
    payload_default, cfg_default, audit_default = filter_library.pack_bundle(all_keys[:3])
    assert payload_default[:8] == b'R5CUST6\0'
    assert len(payload_default) == 128 + 2476 * 3
    assert audit_default['format_version'] == 6
    assert audit_default['highlight_baseline'] == 'pt'
    unpacked_default = core.compiler.unpack(payload_default)
    assert [e['number'] for e in unpacked_default['entries']] == [1, 2, 3]
    assert all(e['knee_mode'] == 1 and e['ygain0'] == 0 for e in unpacked_default['entries'])

    # 24 filters -> 默认仍为 v6 + PT
    payload_24, cfg_24, audit_24 = filter_library.pack_bundle(all_keys[:24])
    assert payload_24[:8] == b'R5CUST6\0'
    assert len(payload_24) == 128 + 2476 * 24
    assert audit_24['format_version'] == 6
    unpacked_24 = core.compiler.unpack(payload_24)
    assert [e['number'] for e in unpacked_24['entries']] == list(range(1, 25))
    assert all(e['knee_mode'] == 1 for e in unpacked_24['entries'])

    # 显式传 format_version=4/5 与 highlight_baseline=None 时按兼容分支回退旧格式
    payload_v4, _, audit_v4 = filter_library.pack_bundle(all_keys[:3], highlight_baseline=None, format_version=4)
    assert len(payload_v4) == 128 + 2452 * 3 and audit_v4['format_version'] == 4
    payload_v5, _, audit_v5 = filter_library.pack_bundle(all_keys[:24], highlight_baseline=None, format_version=5)
    assert len(payload_v5) == 128 + 2452 * 24 and audit_v5['format_version'] == 5


def test_pack_rejects_out_of_range_counts():
    cat = filter_library.catalog()
    all_keys = [item['key'] for item in cat['filters']]
    with pytest.raises(ValueError):
        filter_library.pack_bundle([])
    with pytest.raises(ValueError):
        filter_library.pack_bundle(all_keys[:25])


def test_import_bundle_to_project_validates(tmp_path):
    cat = filter_library.catalog()
    sample_keys = [item['key'] for item in cat['filters'][:15]]
    imported = filter_library.import_bundle_to_project(sample_keys, tmp_path)
    validated_cfg, receipts = export_policy423.validate(imported['project'], tmp_path)
    assert len(validated_cfg['entries']) == 15
    assert len(receipts) == 15


def test_synced_upstream_filters_and_v6_highlight_baseline(tmp_path):
    cat = filter_library.catalog()
    by_key = {item['key']: item for item in cat['filters']}
    # 验证最新同步的 Other/FC 及全部 GFX100S II / X-E5 双色温富士滤镜均可正常加载
    for key in ('Canon/CST', 'Other/FC', '富士数码-gfx100s2/NC', '富士数码-xe5/CC-XE5'):
        assert key in by_key, f'缺少同步滤镜：{key}'

    # 默认（无高光参数）强制使用 PT 高光基线打包 R5CUST6 (knee_mode=1)
    keys = ['Canon/CST', 'Other/FC', '富士数码-gfx100s2/NC', '富士数码-xe5/CC-XE5']
    payload_pt, _, audit_pt = filter_library.pack_bundle(keys)
    assert payload_pt[:8] == b'R5CUST6\0'
    assert audit_pt['format_version'] == 6 and audit_pt['highlight_baseline'] == 'pt'
    assert all(e['knee_mode'] == 1 and e['ygain0'] == 0 for e in core.compiler.unpack(payload_pt)['entries'])

    # 显式固定 ST 高光基线打包 R5CUST6
    payload_st, cfg_st, audit_st = filter_library.pack_bundle(keys, highlight_baseline='st')
    assert payload_st[:8] == b'R5CUST6\0'
    assert len(payload_st) == 128 + 2476 * 4
    assert audit_st['format_version'] == 6
    assert audit_st['firmware'] == '4.32'
    assert audit_st['highlight_baseline'] == 'st'
    unpacked_st = core.compiler.unpack(payload_st)
    assert all(e['knee_mode'] == 0 and e['ygain0'] == 0 for e in unpacked_st['entries'])

    # FL 高光基线与自定义三元组打包及工程导入校验
    imported = filter_library.import_bundle_to_project(
        [
            {'key': 'Canon/CST'},
            {'key': 'Other/FC', 'highlight_baseline': 'fl'},
            {'key': '富士数码-gfx100s2/NC', 'knee_mode': 2, 'ygain0': 540, 'knee_point': 2048, 'knee_slope': 928},
        ],
        tmp_path,
        highlight_baseline='st',
    )
    validated_cfg, receipts = export_policy423.validate(imported['project'], tmp_path)
    assert [e['knee_mode'] for e in validated_cfg['entries']] == [0, 1, 2]
    assert len(receipts) == 3
