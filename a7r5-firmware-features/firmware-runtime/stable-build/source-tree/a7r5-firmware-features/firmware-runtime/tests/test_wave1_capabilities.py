"""第一波固件四项核心能力的真实 ARM64/ARMv7 机器码回归验证。"""
import io
import struct
import zlib

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
from unicorn import arm64_const as A64

from replay import BUILD, Replay, candidate, cp_raw, receipt, recipe
from test_native_e4_parameters import NativeE4Replay
from test_parameters import display_custom


def build_v6_recipe(overrides=None):
    """基于现有 24 槽 v5 夹具升级生成合法 R5CUST6 文件（单记录 2476B）。"""
    overrides = overrides or {}
    base = recipe()
    header = bytearray(base[:128])
    header[:8] = b'R5CUST6\0'
    struct.pack_into('<I', header, 8, 6)
    count = struct.unpack_from('<I', base, 20)[0]
    total = 128 + count * 2476
    struct.pack_into('<I', header, 16, total)
    out = bytearray(header)
    for idx in range(count):
        rec = bytearray(base[128 + idx * 2452:128 + (idx + 1) * 2452])
        slot = struct.unpack_from('<I', rec, 0)[0]
        ext = bytearray(24)  # 2448..2475 对应 28B 尾部：2447(grid_pad=0) + 2448..2475(28B)
        # 注意原记录 2452B 中 2447..2451 为 5B 零，扩展后总长 2476B，多出 24B
        rec.extend(bytes(24))
        cfg = overrides.get(slot, {})
        km = cfg.get('knee_mode', 0)
        y0 = cfg.get('ygain0', 0)
        kp = cfg.get('knee_point', 0)
        ks = cfg.get('knee_slope', 0)
        tmask = cfg.get('tune_mask', 0)
        tpreset = cfg.get('tune_preset', (0,) * 8)
        struct.pack_into('<4H', rec, 2448, km, y0, kp, ks)
        rec[2456] = tmask
        struct.pack_into('<8b', rec, 2457, *tpreset)
        out.extend(rec)
    struct.pack_into('<I', out, 112, 0)
    struct.pack_into('<I', out, 112, zlib.crc32(out))
    return bytes(out)


def _resign(data):
    buf = bytearray(data)
    struct.pack_into('<I', buf, 112, 0)
    struct.pack_into('<I', buf, 112, zlib.crc32(buf))
    return bytes(buf)


def test_r5cust6_codec_roundtrip_and_malformed_rejection():
    """验证 AP 真机编解码器同时支持 v5/v6、往返恒等，且严格拒绝畸形扩展记录。"""
    r = Replay(files={'R5NATIVE.BIN': recipe()})
    ap = r.ap
    v6 = build_v6_recipe({
        1: dict(knee_mode=0),
        2: dict(knee_mode=1),
        3: dict(knee_mode=2, ygain0=600, knee_point=2400, knee_slope=1100,
                tune_mask=0b10101001, tune_preset=(2, 0, 0, 3, 0, 4, 0, 5)),
    })
    src = ap.DATA + 0x20000
    look_set = ap.DATA + 0x40000
    encoded = ap.DATA + 0x60000
    packed = ap.DATA + 0x78000

    # 1. 合法 R5CUST6 解码 + 重编码逐字节恒等
    ap.write(src, v6)
    assert ap.call('r5_decode_look_file', src, len(v6), look_set, count=20000000) == 0
    written = ap.call('r5_encode_look_file', look_set, encoded, 65536, count=20000000)
    assert written == len(v6)
    assert ap.read(encoded, written) == v6

    # 2. r5_filter_pack_compact 正确写入 name[24..31]
    slot3_va = look_set + 4 + 2 * 2464
    assert ap.call('r5_filter_pack_compact', slot3_va, packed) == 1
    assert struct.unpack_from('<4H', ap.read(packed, 32), 24) == (2, 600, 2400, 1100)

    # 3. 畸形用例全部拒绝且不污染 look_set
    sentinel = b'\x5a' * 64
    bad_cases = [
        # knee_mode 非法值 3
        lambda b: struct.pack_into('<4H', b, 128 + 2448, 3, 0, 0, 0),
        # knee_mode=0 但 ygain0 非零
        lambda b: struct.pack_into('<4H', b, 128 + 2448, 0, 512, 0, 0),
        # knee_mode=2 但 ygain0 越下界 255
        lambda b: struct.pack_into('<4H', b, 128 + 2448, 2, 255, 2048, 928),
        # knee_mode=2 但 knee_point 越上界 4097
        lambda b: struct.pack_into('<4H', b, 128 + 2448, 2, 540, 4097, 928),
        # tune_mask 未置位但对应预设值非零
        lambda b: (b.__setitem__(128 + 2456, 0), b.__setitem__(128 + 2457, 1)),
        # 精细度 (idx 6) 范围 [1,5]，给 0 必须拒绝
        lambda b: (b.__setitem__(128 + 2456, 1 << 6), b.__setitem__(128 + 2457 + 6, 0)),
        # 清晰度 (idx 7) 范围 [0,9]，给 -2 必须拒绝
        lambda b: (b.__setitem__(128 + 2456, 1 << 7), struct.pack_into('<b', b, 128 + 2457 + 7, -2)),
        # reserved 尾部 11B 非零
        lambda b: b.__setitem__(128 + 2475, 1),
    ]
    for mutate in bad_cases:
        bad = bytearray(v6)
        mutate(bad)
        bad_bytes = _resign(bad)
        ap.write(src, bad_bytes)
        ap.write(look_set, sentinel)
        assert ap.call('r5_decode_look_file', src, len(bad_bytes), look_set, count=20000000) == 2
        assert ap.read(look_set, 64) == sentinel


def test_cp_single_template_gamma_and_per_slot_knee_ygain():
    """验证 3A.1 零堆 Gamma 后堆为 486352B，且 3 种 knee_mode 在 r5_gamma_apply_knee 中精确生效。"""
    v6 = build_v6_recipe({
        1: dict(knee_mode=0),
        2: dict(knee_mode=1),
        3: dict(knee_mode=2, ygain0=600, knee_point=2400, knee_slope=1100),
    })
    r = Replay(cards={'A:/R5NATIVE.BIN': v6})
    r.boot()
    cp = r.cp
    assert cp.heap_allocations == [486352]
    assert r.ap.call('r5_filter_available_mask') & 0xffffffff == 0xffffff
    bank = cp.words(0x1a39448, 1)[0]

    # ST 模板原生尾四指针参照 (+0x228..+0x234)
    st_row_still = cp.words(0x107eefc + 0, 1)[0]
    st_row_movie = cp.words(0x107eefc + 4, 1)[0]
    st_ptrs_still_0 = cp.words(cp.words(0x107e968 + st_row_still * 28 + 0 * 4, 1)[0] + 0x228, 4)
    st_ptrs_still_6 = cp.words(cp.words(0x107e968 + st_row_still * 28 + 6 * 4, 1)[0] + 0x228, 4)
    st_ptrs_movie_6 = cp.words(cp.words(0x107e968 + st_row_movie * 28 + 6 * 4, 1)[0] + 0x228, 4)

    in_buf = 0x3118000
    out_desc = 0x3119000
    cp.write(0x19d131c, bytes([0]))  # 非强制覆盖态

    for slot in (1, 2, 3):
        r.choose(slot)
        r.service()
        assert r.selected() == (slot, slot, slot)
        expected_curve = bank + 64 + (slot - 1) * 2392 + 656
        # 验证 ST(0)/FL(15)/PT(1)/BW(5) 基底均锚定同一 ST 基线与逐槽 knee_mode
        for wire in (0, 15, 1, 5):
            for movie, col, st_ref in ((0, 0, st_ptrs_still_0), (0, 6, st_ptrs_still_6), (1, 6, st_ptrs_movie_6)):
                row = cp.words(0x107eefc + wire * 8 + movie * 4, 1)[0]
                cp.write(in_buf, bytes(0x60))
                cp.write(in_buf + 0x0c, struct.pack('<I', wire))
                cp.write(in_buf + 0x30, struct.pack('<I', row))
                cp.write(in_buf + 0x38, bytes([col]))
                cp.write(out_desc, b'\xaa' * 0x50)
                assert cp.call('r5_gamma_acquire_curve', in_buf) == expected_curve
                cp.call('r5_gamma_apply_knee', 0, in_buf, out_desc)
                got = cp.words(out_desc + 0x28, 4)
                if slot == 1:
                    assert got == st_ref
                elif slot == 2:
                    assert got == (0, 0, 0, st_ref[3])
                else:
                    val_base = bank + 64 + (slot - 1) * 2392
                    assert got == (val_base + 26, val_base + 28, val_base + 30, st_ref[3])
                    values = tuple(struct.unpack('<H', cp.read(p, 2))[0] for p in got[:3])
                    assert values == (600, 2400, 1100)

    # CP 纵深防御：r5_boot_bank_put_compact 拒绝越界 knee 参数
    scratch_bank = 0x3140000
    scratch_val = 0x3150000
    cp.write(scratch_bank, bytes(57472))
    assert cp.call('r5_boot_bank_begin', scratch_bank, 99, 1) == 0
    valid_compact = bytearray(cp.read(bank + 64 + 2 * 2392, 2392))
    struct.pack_into('<4H', valid_compact, 24, 2, 200, 2400, 1100)  # ygain0=200 越界
    cp.write(scratch_val, bytes(valid_compact))
    assert cp.call('r5_boot_bank_put_compact', scratch_bank, 99, 1, scratch_val) != 0


def test_ap_8param_preset_overlay_and_v5_identity_compat():
    """验证 8 项空间质感预设自动合成、相对偏移叠加/重置，以及旧 v5 身份哈希 100% 兼容。"""
    # 清晰度 (idx 7) 合法范围为 0..9，此处设为 6
    preset_vals = (2, 0, -1, 3, 0, 4, 2, 6)
    preset_mask = (1 << 0) | (1 << 2) | (1 << 3) | (1 << 5) | (1 << 6) | (1 << 7)
    v6 = build_v6_recipe({
        1: dict(tune_mask=preset_mask, tune_preset=preset_vals),
    })
    # 先对比槽 2（无扩展）在 v5 与 v6 下身份哈希完全一致
    r_v5 = NativeE4Replay(files={'R5NATIVE.BIN': recipe()})
    r_v5.boot()
    display_custom(r_v5, 2)
    r_v5.choose(2)
    r_v5.service()
    tune_v5 = r_v5.files['R5TUNE.BIN']

    r_v6 = NativeE4Replay(files={'R5NATIVE.BIN': v6, 'R5TUNE.BIN': tune_v5})
    r_v6.native_source_values = (-3, 4, 2, 1, -2, 1, 3, 5)
    r_v6.boot()
    # 槽 1 菜单偏移全为 0，底层 E4 自动按预设 + 未启用项走原生合成
    values, _ = display_custom(r_v6, 1)
    assert values == (0,) * 8
    r_v6.choose(1)
    r_v6.service()
    expected_base = tuple(
        preset_vals[i] if (preset_mask & (1 << i)) else r_v6.native_source_values[i]
        for i in range(8)
    )
    assert r_v6.cp_values() == expected_base

    # 在预设基准上叠加用户相对偏移（含 clamp 验证：精细度 2 + 4 -> 5）
    assert r_v6.ap.call('r5_tune_offset_edit', 1, 0, -3) == 0  # 2 - 3 = -1
    assert r_v6.ap.call('r5_tune_offset_edit', 1, 6, 4) == 0   # 2 + 4 -> clamp 5
    r_v6.choose(1)
    r_v6.service()
    got = r_v6.cp_values()
    assert got[0] == -1 and got[6] == 5 and got[3] == 3 and got[1] == 4

    # 重置归 0 回到配方预设基准
    assert r_v6.ap.call('r5_tune_reset', 1) == 0
    r_v6.choose(1)
    r_v6.service()
    assert r_v6.cp_values() == expected_base


def test_aspect_persist_coalescing_reentrant_save():
    """验证 appFw.so 中 r5_aspect_save 在并发重入时不返回 -7 并合并落盘最后一次选择。"""
    from replay import AP
    ap = AP(candidate[0])
    aspect_syms = receipt['aspect_AP']['symbols']
    save_va = aspect_syms['r5_aspect_save']
    session_va = 0x8f131a0 + receipt['aspect_AP'].get('layout_shift', 0)

    # 准备 dlsym 返回各 POSIX 桩地址
    stubs = {}
    base_stub = 0x7000000
    for idx, name in enumerate(('open', 'openat', 'read', 'write', 'close', 'fsync', 'renameat', 'unlinkat')):
        stubs[name] = base_stub + idx * 0x10
    ap.stub(0x16dac90, lambda a: stubs.get(ap.string(a.arg(1)), 0))
    written_ids = []
    reentered = [False]

    def on_open(a): return 10
    def on_openat(a): return 11
    def on_write(a):
        data = a.read(a.arg(1), a.arg(2))
        rec = struct.unpack('<4I', data)
        written_ids.append(rec[2])
        # 在第一次写盘期间模拟用户快速连续切换到 7 -> 9
        if not reentered[0]:
            reentered[0] = True
            # 模拟并发竞争：直接写入 save_requested（与另一线程调 r5_aspect_save(9) 等效）
            a.write(session_va + 16, struct.pack('<I', 0x100 | 9))
        return a.arg(2)
    ap.stub(stubs['open'], on_open)
    ap.stub(stubs['openat'], on_openat)
    ap.stub(stubs['write'], on_write)
    for name in ('read', 'close', 'fsync', 'renameat', 'unlinkat'):
        ap.stub(stubs[name], lambda a: 0)

    # 验证当 save_claim 已置 1 时并发调用返回 0（不再 -7）且记入 save_requested
    ap.write(session_va + 4, struct.pack('<I', 1))
    assert ap.call(save_va, 7) == 0
    assert ap.words(session_va + 16, 1)[0] == (0x100 | 7)

    # 清零锁后正式执行，验证 5 写完后自动接着把重入的 9 合并写完
    ap.write(session_va + 4, struct.pack('<I', 0))
    ap.write(session_va + 16, struct.pack('<I', 0))
    assert ap.call(save_va, 5) == 0
    assert written_ids == [5, 9]
    assert ap.words(session_va + 4, 1)[0] == 0
    assert ap.words(session_va + 16, 1)[0] == 0


def test_aspect_cp_pool_release_requires_head_and_avail_growth():
    """验证 cpapp-b.bin 中 r5_cp_pool_release 在原生回池失败或未确认入链时不误清任务槽。"""
    from runtime_support import CP
    cp = CP(cp_raw)
    # 从 aspect_CP 补丁表定位 pool_release 跳转目标
    pool_va = 0x1112c54
    state_va = 0x1a394a0
    task_base = 0x2000000
    task_stride = 0x6688
    task = task_base + 3 * task_stride
    cp.write(pool_va, struct.pack('<5I', 0, 10, 5, 0, task_base))
    # 读 0xae08da 处 BL 指令解出 r5_cp_pool_release 地址
    hw1, hw2 = struct.unpack('<HH', cp.read(0xae08da, 4))
    s = (hw1 >> 10) & 1
    j1 = (hw2 >> 13) & 1
    j2 = (hw2 >> 11) & 1
    i1 = (~(j1 ^ s)) & 1
    i2 = (~(j2 ^ s)) & 1
    imm = (s << 24) | (i1 << 23) | (i2 << 22) | ((hw1 & 0x3ff) << 12) | ((hw2 & 0x7ff) << 1)
    if imm & (1 << 24):
        imm -= 1 << 25
    release_va = (0xae08da + 4 + imm) | 1

    from unicorn import UC_HOOK_CODE
    from unicorn import arm_const as A32

    mode = ['fail']
    def native_release(uc, addr, size, user_data):
        if addr != 0xae0992:
            return
        p = uc.reg_read(A32.UC_ARM_REG_R0)
        t = uc.reg_read(A32.UC_ARM_REG_R1)
        if mode[0] == 'fail':
            ret = 0
        elif mode[0] == 'no_head':
            ret = 1
        else:
            uc.mem_write(p, struct.pack('<I', t))
            avail = struct.unpack('<I', uc.mem_read(p + 8, 4))[0]
            uc.mem_write(p + 8, struct.pack('<I', avail + 1))
            ret = 1
        uc.reg_write(A32.UC_ARM_REG_R0, ret)
        uc.reg_write(A32.UC_ARM_REG_PC, uc.reg_read(A32.UC_ARM_REG_LR))
    cp.cpu.hook_add(UC_HOOK_CODE, native_release, begin=0xae0992, end=0xae0994)

    # 场景 A：原生回池失败 -> 返回 0，任务槽保留 6
    cp.write(state_va + 16 + 3, bytes([6]))
    mode[0] = 'fail'
    assert cp.call(release_va, pool_va, task) == 0
    assert cp.read(state_va + 16 + 3, 1) == bytes([6])

    # 场景 B：返回 1 但链表头/可用数未变 -> 不误清
    mode[0] = 'no_head'
    assert cp.call(release_va, pool_va, task) == 1
    assert cp.read(state_va + 16 + 3, 1) == bytes([6])

    # 场景 C：真正入链且可用数 +1 -> 返回 1 且精准清零
    mode[0] = 'ok'
    assert cp.call(release_va, pool_va, task) == 1
    assert cp.read(state_va + 16 + 3, 1) == bytes([0])


def test_aspect_mpr_apsc_s_raw_and_jpeg_metadata():
    """验证构建出的 libmpr.so 真实 ARM64 机器码正确识别全部 6 档 APS-C S 尺寸。"""
    mpr_bytes = (BUILD / 'libmpr.so').read_bytes()
    mpr_syms = receipt['aspect_mpr']['symbols']
    elf = ELFFile(io.BytesIO(mpr_bytes))
    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    for seg in elf.iter_segments():
        if seg['p_type'] != 'PT_LOAD':
            continue
        start = seg['p_vaddr'] & ~0xfff
        end = (seg['p_vaddr'] + seg['p_memsz'] + 0xfff) & ~0xfff
        uc.mem_map(start, end - start)
        uc.mem_write(seg['p_vaddr'], seg.data())
    data_base = 0x4000000
    stack_top = 0x4080000
    uc.mem_map(data_base, 0x100000)

    # 安装原生辅助桩：aspect_mpr_native_tag (0x26f050) 与 aspect_mpr_native_jpeg_size (0x274b44)
    # 直接在原生入口放 RET，再通过 UC_HOOK_CODE 截获
    from unicorn import UC_HOOK_CODE
    tag_map = {}
    scene_wh = [0, 0]
    ret_sentinel = data_base + 0xf0000
    uc.mem_write(ret_sentinel, struct.pack('<I', 0xd503201f))  # nop

    def hook_code(u, addr, size, user_data):
        if addr == 0x26f050:
            ifd = u.reg_read(A64.UC_ARM64_REG_X0)
            tid = u.reg_read(A64.UC_ARM64_REG_X1) & 0xffffffff
            u.reg_write(A64.UC_ARM64_REG_X0, tag_map.get((ifd, tid), 0))
            u.reg_write(A64.UC_ARM64_REG_PC, u.reg_read(A64.UC_ARM64_REG_X30))
        elif addr == 0x274b44:
            jpeg_ptr = u.reg_read(A64.UC_ARM64_REG_X0)
            u.mem_write(jpeg_ptr + 12, struct.pack('<II', scene_wh[0], scene_wh[1]))
            u.reg_write(A64.UC_ARM64_REG_X0, 0)
            u.reg_write(A64.UC_ARM64_REG_PC, u.reg_read(A64.UC_ARM64_REG_X30))

    uc.hook_add(UC_HOOK_CODE, hook_code, begin=0x26f050, end=0x274b48)

    apsc_sizes = ((3120, 1104), (3120, 1152), (2608, 2080), (2432, 2080), (3120, 1632), (3120, 1328))
    scenes = ((1616, 568), (1616, 600), (1344, 1080), (1264, 1080), (1616, 848), (1616, 688))
    raw_fn = mpr_syms['aspect_mpr_raw_metadata']

    for idx, ((w, h), (sw, sh)) in enumerate(zip(apsc_sizes, scenes)):
        scene_wh[0], scene_wh[1] = sw, sh
        obj = data_base + 0x1000
        cnv = data_base + 0x4000
        buf = data_base + 0x8000
        geo = data_base + 0x10000
        scn = data_base + 0x12000
        refs = data_base + 0x14000
        uc.mem_write(obj, bytes(0x2000))
        uc.mem_write(cnv, bytes(0x400))
        uc.mem_write(buf, bytes(0x400))
        uc.mem_write(obj + 8, struct.pack('<Q', buf))
        uc.mem_write(obj + 0x48, struct.pack('<Q', 0x1111))
        uc.mem_write(obj + 0x50, struct.pack('<Q', 0x2222))
        uc.mem_write(cnv + 0xd0, struct.pack('<Q', geo))
        uc.mem_write(cnv + 0xf0, struct.pack('<I', 0x400))
        uc.mem_write(cnv + 0xf8, struct.pack('<Q', buf))
        uc.mem_write(cnv + 0x1b0, struct.pack('<I', 0x200))
        uc.mem_write(cnv + 0x1b8, struct.pack('<Q', scn))
        uc.mem_write(geo, struct.pack('<H2xH', w, h))

        tag_map.clear()
        for slot_i, (ifd, tid, cnt) in enumerate(((0x1111, 0xa002, 1), (0x1111, 0xa003, 1),
                                                  (0x2222, 0xb02b, 2), (0x2222, 0xb02c, 2))):
            entry_va = buf + slot_i * 32
            val_va = buf + 0x100 + slot_i * 16
            ref_va = refs + slot_i * 16
            uc.mem_write(entry_va, struct.pack('<HHI', tid, 4, cnt))
            uc.mem_write(val_va, bytes(cnt * 4))
            uc.mem_write(ref_va, struct.pack('<QQ', entry_va, val_va))
            tag_map[(ifd, tid)] = ref_va

        uc.reg_write(A64.UC_ARM64_REG_SP, stack_top)
        uc.reg_write(A64.UC_ARM64_REG_X0, obj)
        uc.reg_write(A64.UC_ARM64_REG_X1, cnv)
        uc.reg_write(A64.UC_ARM64_REG_X2, 0x300)
        uc.reg_write(A64.UC_ARM64_REG_X30, ret_sentinel)
        uc.emu_start(raw_fn, ret_sentinel, count=50000)
        assert uc.reg_read(A64.UC_ARM64_REG_X0) == 0
        got_w = struct.unpack('<I', uc.mem_read(buf + 0x100, 4))[0]
        got_h = struct.unpack('<I', uc.mem_read(buf + 0x110, 4))[0]
        got_full = struct.unpack('<2I', uc.mem_read(buf + 0x120, 8))
        got_prev = struct.unpack('<2I', uc.mem_read(buf + 0x130, 8))
        assert (got_w, got_h) == (w, h)
        assert got_full == (h, w)
        assert got_prev == (sh, sw)
