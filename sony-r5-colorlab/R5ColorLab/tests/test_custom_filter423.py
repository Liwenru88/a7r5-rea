"""Independent file-format and export-contract checks for firmware 4.23."""
import copy
import json
import struct
import unittest
import zlib
import core


class CustomFilter423Tests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.entries = core.presets()[0]

    def test_sorted_roundtrip_all_slots_utf8_and_required_grid_plane_order(self):
        entries = copy.deepcopy(self.entries)
        entries[0]['short_name'] = '测试一'
        entries[0]['full_name'] = '独立配置的完整名称'
        entries[0]['grid_5x9x9']['coefficients'][2][4][8][8] = -64
        entries[11]['grid_5x9x9']['coefficients'][0][0][0][0] = 63
        binary, path, firmware, version = core.compile_config(core.config(entries[::-1]))
        self.assertEqual((firmware, version, len(binary)), ('4.23', 4, 29552))
        self.assertEqual(binary[:8], b'R5CUST4\0')
        self.assertEqual(binary[128+1232+1214], 192)
        self.assertEqual(binary[128+11*2452+1232], 63)
        self.assertEqual(core.compiler.unpack(binary), core.config(entries))
        self.assertEqual(path, core.COMPILER_PATH)

    def test_empty_set_canonical_clear_and_all_zero_grid(self):
        clear = core.compiler.pack(core.config([]))
        self.assertEqual(len(clear), 128)
        self.assertEqual(core.compiler.unpack(clear)['entries'], [])
        binary = core.compiler.pack(core.config(self.entries[:1]))
        self.assertEqual(binary[128+1232:128+2447], bytes(1215))
        self.assertNotIn('enabled', self.entries[0]['grid_5x9x9'])

    def test_legacy_schemas_switches_missing_grid_and_names_rejected(self):
        for schema in ['r5-native-overwrite-config/2', 'r5-native-overwrite-config/3']:
            value = core.config(copy.deepcopy(self.entries[:1]))
            value['schema'] = schema
            with self.assertRaises(ValueError): core.compile_config(value)
        for key in ['compensation_grid_enabled', 'additional_compensation_matrix_enabled']:
            value = core.config(copy.deepcopy(self.entries[:1])); value[key] = False
            with self.assertRaises(ValueError): core.compile_config(value)
        for key in ['grid_5x9x9', 'short_name', 'full_name']:
            value = core.config(copy.deepcopy(self.entries[:1])); del value['entries'][0][key]
            with self.assertRaises(ValueError): core.compile_config(value)
        value = core.config(copy.deepcopy(self.entries[:1]))
        value['entries'][0]['grid_5x9x9']['enabled'] = True
        with self.assertRaises(ValueError): core.compile_config(value)

    def test_name_byte_boundaries_and_control_characters(self):
        for key, limit in [('short_name', 23), ('full_name', 63)]:
            entry = copy.deepcopy(self.entries[0]); entry[key] = 'a'*limit
            core.compiler.pack(core.config([entry]))
            for bad in ['', 'a'*(limit+1), 'a\0b', 'a\nb', '\x80', '\ud800']:
                entry[key] = bad
                with self.subTest(key=key, bad=repr(bad)):
                    with self.assertRaises(ValueError): core.compiler.pack(core.config([entry]))

    def test_grid_dimensions_types_and_signed7_limits(self):
        for bad in [-65, 64, True, 1.0, '0']:
            entry = copy.deepcopy(self.entries[0])
            entry['grid_5x9x9']['coefficients'][0][0][0][0] = bad
            with self.assertRaises(ValueError): core.compiler.pack(core.config([entry]))
        entry = copy.deepcopy(self.entries[0]); entry['grid_5x9x9']['coefficients'][0].pop()
        with self.assertRaises(ValueError): core.compiler.pack(core.config([entry]))

    def test_repaired_crc_cannot_hide_padding_baseline_order_or_invalid_utf8(self):
        original = core.compiler.pack(core.config(self.entries[:2]))
        for offset, replacement in [(28, b'\x01'), (32, b'X'), (48, b'X'), (80, b'X'),
                                    (116, b'\x01'), (128+2447, b'\x01'),
                                    (128+4, b'\xc0\x80'), (128+7, b'X')]:
            bad = bytearray(original); bad[offset:offset+len(replacement)] = replacement
            struct.pack_into('<I', bad, 112, 0)
            struct.pack_into('<I', bad, 112, zlib.crc32(bad))
            with self.subTest(offset=offset):
                with self.assertRaises(ValueError): core.compiler.unpack(bytes(bad))
        bad = bytearray(original)
        bad[128:128+2452], bad[128+2452:] = bad[128+2452:], bad[128:128+2452]
        struct.pack_into('<I', bad, 112, 0);struct.pack_into('<I', bad, 112, zlib.crc32(bad))
        with self.assertRaises(ValueError): core.compiler.unpack(bytes(bad))

    def test_v6_roundtrip_highlight_baselines_and_validation(self):
        entries = copy.deepcopy(self.entries[:3])
        entries[0].update(knee_mode=0, ygain0=0, knee_point=0, knee_slope=0, tune_mask=0, tune_preset=[0] * 8)
        entries[1].update(knee_mode=1, ygain0=0, knee_point=0, knee_slope=0, tune_mask=0, tune_preset=[0] * 8)
        entries[2].update(
            knee_mode=2, ygain0=520, knee_point=1800, knee_slope=960,
            tune_mask=0b10100101, tune_preset=[2, 0, -3, 0, 0, 4, 0, 3],
        )
        binary, path, firmware, version = core.compile_config(core.config(entries, version=6))
        self.assertEqual((firmware, version, len(binary)), ('4.32', 6, 128 + 2476 * 3))
        self.assertEqual(binary[:8], b'R5CUST6\0')
        unpacked = core.compiler.unpack(binary)
        self.assertEqual(unpacked['schema'], 'r5-custom-filter-config/6')
        self.assertEqual(unpacked['entries'][0]['knee_mode'], 0)
        self.assertEqual(unpacked['entries'][1]['knee_mode'], 1)
        self.assertEqual(unpacked['entries'][2]['ygain0'], 520)
        self.assertEqual(unpacked['entries'][2]['tune_preset'], [2, 0, -3, 0, 0, 4, 0, 3])
        # 非零尾填充必须被拒绝
        bad = bytearray(binary)
        bad[128 + 2465] = 1
        struct.pack_into('<I', bad, 112, 0)
        struct.pack_into('<I', bad, 112, zlib.crc32(bad))
        with self.assertRaises(ValueError):
            core.compiler.unpack(bytes(bad))
        # 非法 knee / tune 参数必须被拒绝
        for bad_ext in [
            dict(knee_mode=0, ygain0=540, knee_point=0, knee_slope=0),
            dict(knee_mode=2, ygain0=100, knee_point=2048, knee_slope=928),
            dict(knee_mode=3, ygain0=0, knee_point=0, knee_slope=0),
            dict(tune_mask=0b10000000, tune_preset=[0, 0, 0, 0, 0, 0, 0, -1]),
            dict(tune_mask=0, tune_preset=[1, 0, 0, 0, 0, 0, 0, 0]),
        ]:
            e = copy.deepcopy(self.entries[0])
            e.update(bad_ext)
            with self.assertRaises(ValueError):
                core.compiler.pack(core.config([e], version=6))

    def test_enforce_v6_pt_baseline_default_and_preserve_tune_preset(self):
        base = copy.deepcopy(self.entries[:2])
        base[0]['number'] = 1
        base[1]['number'] = 24
        base[1]['tune_mask'] = 0b00000101
        base[1]['tune_preset'] = [2, 0, -1, 0, 0, 0, 0, 0]
        v5_cfg = core.compiler.config(
            [{k: v for k, v in e.items() if k not in core.compiler.V6_EXT_KEYS} for e in base],
            version=5,
        )
        enforced = core.enforce_v6_baseline(v5_cfg)
        self.assertEqual(core.compiler.format_version(enforced), 6)
        self.assertEqual([e['knee_mode'] for e in enforced['entries']], [1, 1])
        # 已有 tune_mask/tune_preset 应被保留
        with_preset = core.enforce_v6_baseline(core.compiler.config(base, version=6))
        self.assertEqual(with_preset['entries'][1]['knee_mode'], 1)
        self.assertEqual(with_preset['entries'][1]['tune_mask'], 0b00000101)
        self.assertEqual(with_preset['entries'][1]['tune_preset'], [2, 0, -1, 0, 0, 0, 0, 0])

    def test_cli_defaults_to_v6_pt_and_supports_explicit_v5_fallback(self):
        import json, subprocess, sys, tempfile
        from pathlib import Path
        script = Path(core.COMPILER_PATH)
        cfg = core.compiler.config(copy.deepcopy(self.entries[:2]), version=4)
        cfg['entries'][1]['number'] = 24
        cfg['schema'] = core.compiler.SCHEMAS[5]
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            src = td_path / 'in.json'
            src.write_text(json.dumps(cfg))
            out_v6 = td_path / 'out_v6.bin'
            res = subprocess.run([sys.executable, str(script), str(src), '--output', str(out_v6)],
                                 capture_output=True, text=True, check=True)
            meta = json.loads(res.stdout)
            self.assertEqual(meta['version'], 6)
            unpacked = core.compiler.unpack(out_v6.read_bytes())
            self.assertEqual([e['knee_mode'] for e in unpacked['entries']], [1, 1])

            out_v5 = td_path / 'out_v5.bin'
            res_v5 = subprocess.run(
                [sys.executable, str(script), str(src), '--format', '5', '--highlight-baseline', 'none', '--output', str(out_v5)],
                capture_output=True, text=True, check=True,
            )
            self.assertEqual(json.loads(res_v5.stdout)['version'], 5)
            self.assertEqual(out_v5.read_bytes()[:8], b'R5CUST5\0')

            bad = subprocess.run([sys.executable, str(script), str(src), '--format', '4', '--output', str(td_path / 'bad.bin')],
                                 capture_output=True, text=True)
            self.assertNotEqual(bad.returncode, 0)


if __name__ == '__main__': unittest.main()
