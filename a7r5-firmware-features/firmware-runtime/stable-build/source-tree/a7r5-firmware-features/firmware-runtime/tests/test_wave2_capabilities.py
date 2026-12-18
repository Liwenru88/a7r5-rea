"""第二波固件核心能力（3A.1 零堆 Gamma 三点挂载、3A.2 上游实时 3D LUT 接管、3C 实时曝光波形图 V2）真机机器码回归测试。"""
import hashlib
import json
import struct
import zlib
from unicorn import UC_HOOK_CODE
from unicorn import arm_const as A32

from replay import AP, BUILD, Replay, candidate, cp_raw, receipt, recipe
from runtime_support import CP
from test_native_e4_parameters import NativeE4Replay
from test_parameters import display_custom
from test_wave1_capabilities import build_v6_recipe


def _cp_symbol(name):
    return receipt['local_CP']['symbols'][name]


def _setup_cp_wfm2(cp):
    """在 Unicorn CP 地址空间中模拟 boot_map / loader，将 waveform_CP 载荷加载到 0x126000 与 0x127000。"""
    meta = receipt['waveform_CP']
    rx_va = meta['rx_va']
    rw_va = meta['rw_va']
    src_va = meta['payload_source_va']
    payload_len = meta['payload_bytes']
    for page in (rx_va, rw_va, 0x0157a000, 0x0157b000, 0x0192b000, 0x0193e000, 0x01f13000, 0x02165000):
        try:
            cp.cpu.mem_map(page, 0x1000)
        except Exception:
            pass
    payload = cp.read(src_va, payload_len)
    cp.write(rx_va, payload)
    cp.write(rw_va, bytes(0x1000))
    return meta['symbols']


def test_wave2_3a1_gamma_hooks_and_forced_guard():
    """验证 3A.1 零堆 Gamma 合同、三点挂载入口、强制覆盖保护及逐槽 Knee/YGain 输出。"""
    assert receipt['CP_heap_bytes'] == 486352
    assert receipt['CP_code_bytes'] <= 8064
    assert json.loads((BUILD / 'work/cp/build.json').read_text())['Gamma_context_bytes'] == 0
    assert not (BUILD / 'work/gamma/getter_build423').exists()

    v6 = build_v6_recipe({
        4: dict(knee_mode=2, ygain0=580, knee_point=2300, knee_slope=1050),
    })
    r = Replay(cards={'A:/R5NATIVE.BIN': v6})
    r.boot()
    r.choose(4)
    r.service()
    cp = r.cp
    bank = cp.words(0x1a39448, 1)[0]
    expected_curve = bank + 64 + 3 * 2392 + 656

    # 1. 验证 r5_gamma_ordinate (0x4138ec) 汇编门控：
    #    - 正常路径 (r2=0) 且 [r7+8]=custom -> r3 被替换为 custom，保留 APSR
    #    - 强制覆盖 (r2=1, r6=0) -> 保持原厂 r3 不变
    #    - 强制覆盖被描述符放行 (r2=1, r6=1) -> r3 替换为 custom
    #    - 未命中 ([r7+8]=0) -> 保持原厂 r3 不变
    frame_base = cp.STACK + 0x7000
    native_r3 = 0x01070000
    for r7_curve, r2_val, r6_val, want_r3 in (
        (expected_curve, 0, 0, expected_curve),
        (expected_curve, 1, 0, native_r3),
        (expected_curve, 1, 1, expected_curve),
        (0, 0, 0, native_r3),
    ):
        cp.write(frame_base + 8, struct.pack('<I', r7_curve))
        cp.cpu.reg_write(A32.UC_ARM_REG_R7, frame_base)
        cp.cpu.reg_write(A32.UC_ARM_REG_R2, r2_val)
        cp.cpu.reg_write(A32.UC_ARM_REG_R6, r6_val)
        cp.cpu.reg_write(A32.UC_ARM_REG_R3, native_r3)
        cp.cpu.reg_write(A32.UC_ARM_REG_SP, frame_base - 0x40)
        cp.cpu.reg_write(A32.UC_ARM_REG_LR, cp.STOP | 1)
        cp.cpu.reg_write(A32.UC_ARM_REG_CPSR, (cp.cpu.reg_read(A32.UC_ARM_REG_CPSR) & ~0xf8000000) | 0x60000000)
        cp.cpu.emu_start(0x4138ec | 1, 0x4138f0, count=200)
        assert cp.cpu.reg_read(A32.UC_ARM_REG_PC) == 0x4138f0
        assert cp.cpu.reg_read(A32.UC_ARM_REG_R3) == want_r3
        assert cp.words(frame_base - 0x40 + 0x2c, 1)[0] == want_r3
        assert cp.cpu.reg_read(A32.UC_ARM_REG_R0) == frame_base - 0x40 + 0x10
        assert (cp.cpu.reg_read(A32.UC_ARM_REG_CPSR) & 0xf8000000) == 0x60000000

    # 2. 验证 r5_gamma_apply_knee 的强制 Gamma 保护（0x19d131c == 1）
    in_buf = 0x3118000
    out_desc = 0x3119000
    st_row = cp.words(0x107eefc, 1)[0]
    cp.write(in_buf, bytes(0x60))
    cp.write(in_buf + 0x0c, struct.pack('<I', 0))
    cp.write(in_buf + 0x30, struct.pack('<I', st_row))
    cp.write(in_buf + 0x38, bytes([6]))
    cp.write(0x19d131c, bytes([1]))  # 强制覆盖态
    cp.write(out_desc, b'\x55' * 0x50)
    cp.call('r5_gamma_apply_knee', 0, in_buf, out_desc)
    assert cp.words(out_desc + 0x28, 4) == (0x55555555,) * 4  # 未放行，保持原样

    cp.write(in_buf + 0x4d, bytes([1]))  # 描述符允许覆盖
    cp.call('r5_gamma_apply_knee', 0, in_buf, out_desc)
    val_base = bank + 64 + 3 * 2392
    assert cp.words(out_desc + 0x28, 3) == (val_base + 26, val_base + 28, val_base + 30)
    cp.write(0x19d131c, bytes([0]))


def test_wave2_3a2_live_3dlut_takeover_dedup_flicker_fix_and_invalidation():
    """验证 3A.2 上游实时 3D LUT 门控、缓存去重、退出视频无闪烁回写、SRAM 上传失效与清零钩子。"""
    r = Replay(files={'R5NATIVE.BIN': recipe()})
    r.boot()
    r.choose(5)
    r.service()
    cp = r.cp
    bank = cp.words(0x1a39448, 1)[0]
    live_bss = 0x1a396a0
    force_va = 0x16bacb4

    # 准备模拟对象：root / env / work / out / history / aux / table_pool
    root, env, work = 0x3120000, 0x3121000, 0x3122000
    out_obj, history, aux, table_pool = 0x3123000, 0x3124000, 0x3125000, 0x3126000
    cp.write(root, bytes(0x220))
    cp.write(env, bytes(0x100))
    cp.write(work, struct.pack('<II', root, env))
    cp.write(out_obj, struct.pack('<5I', 0, 0, 0, history, aux))
    cp.write(history, bytes(0x700))
    cp.write(history + 0x6b0, struct.pack('<I', table_pool))
    cp.write(table_pool, bytes(3 * 1620))
    cp.write(aux, bytes(0x40))
    cp.write(live_bss, bytes(0x60))
    cp.write(force_va, bytes([0]))

    # ST 基底（wire=0, actual=0），实时模式（root[1]=0），视频通道（env[6]=1），通道 index=1
    cp.write(root + 0x01, bytes([0]))
    cp.write(root + 0x2e, bytes([0]))
    cp.write(root + 0x2f, bytes([0]))
    cp.write(env + 0x06, bytes([1]))
    cp.write(env + 0x25, bytes([0]))
    cp.write(aux + 0x0b, bytes([1]))

    # 桩接原生辅助：0x415161 (grid_camera -> cam=1), 0x231235 (native changed -> 0),
    # 0x231655 (native build -> 记录调用), 0x757069 (sram upload), 0x25df9d (port->cam=1)
    native_build_calls = []
    sram_calls = []

    def stub_hooks(uc, addr, size, user_data):
        if addr == 0x415160:
            uc.reg_write(A32.UC_ARM_REG_R0, 1)
            uc.reg_write(A32.UC_ARM_REG_PC, uc.reg_read(A32.UC_ARM_REG_LR))
        elif addr == 0x231234:
            uc.reg_write(A32.UC_ARM_REG_R0, 0)
            uc.reg_write(A32.UC_ARM_REG_PC, uc.reg_read(A32.UC_ARM_REG_LR))
        elif addr == 0x231654:
            native_build_calls.append((uc.reg_read(A32.UC_ARM_REG_R0), uc.reg_read(A32.UC_ARM_REG_R1)))
            uc.reg_write(A32.UC_ARM_REG_PC, uc.reg_read(A32.UC_ARM_REG_LR))
        elif addr == 0x757068:
            sram_calls.append((uc.reg_read(A32.UC_ARM_REG_R0), uc.reg_read(A32.UC_ARM_REG_R1)))
            uc.reg_write(A32.UC_ARM_REG_PC, uc.reg_read(A32.UC_ARM_REG_LR))
        elif addr == 0x25df9c:
            uc.reg_write(A32.UC_ARM_REG_R0, 1)
            uc.reg_write(A32.UC_ARM_REG_PC, uc.reg_read(A32.UC_ARM_REG_LR))

    for addr in (0x415160, 0x231234, 0x231654, 0x757068, 0x25df9c):
        cp.cpu.hook_add(UC_HOOK_CODE, stub_hooks, begin=addr, end=addr + 2)

    # 1. r5_grid_live_source & 0x230ee0 汇编门控：即使 ST 基底原厂 r2=0，也能进入实时路径 0x230eeb
    assert cp.call('r5_grid_live_source', work, out_obj) == 1
    state_r5 = 0x312a000
    cp.write(state_r5 + 0x184, struct.pack('<I', 0xdeadbeef))
    cp.cpu.reg_write(A32.UC_ARM_REG_R9, work)
    cp.cpu.reg_write(A32.UC_ARM_REG_R8, out_obj)
    cp.cpu.reg_write(A32.UC_ARM_REG_R5, state_r5)
    cp.cpu.reg_write(A32.UC_ARM_REG_R2, 0)
    cp.cpu.reg_write(A32.UC_ARM_REG_SP, cp.STACK + 0x8000)
    cp.cpu.reg_write(A32.UC_ARM_REG_LR, cp.STOP | 1)
    cp.cpu.emu_start(0x230ee0 | 1, 0x230eea, count=5000)
    assert cp.cpu.reg_read(A32.UC_ARM_REG_PC) == 0x230eea
    assert (cp.cpu.reg_read(A32.UC_ARM_REG_R0), cp.cpu.reg_read(A32.UC_ARM_REG_R1), cp.cpu.reg_read(A32.UC_ARM_REG_R2)) == (2, 1, 0)
    assert cp.words(state_r5 + 0x184, 1)[0] == 0

    # 静态拍照（root[1]=1）走原厂回退 0x230ee6
    cp.write(root + 0x01, bytes([1]))
    assert cp.call('r5_grid_live_source', work, out_obj) == 0
    cp.cpu.reg_write(A32.UC_ARM_REG_R9, work)
    cp.cpu.reg_write(A32.UC_ARM_REG_R8, out_obj)
    cp.cpu.reg_write(A32.UC_ARM_REG_R5, state_r5)
    cp.cpu.reg_write(A32.UC_ARM_REG_R2, 0x12345678)
    cp.cpu.reg_write(A32.UC_ARM_REG_SP, cp.STACK + 0x8000)
    cp.cpu.emu_start(0x230ee0 | 1, 0x230ee6, count=5000)
    assert cp.cpu.reg_read(A32.UC_ARM_REG_PC) == 0x230ee6
    assert cp.words(state_r5 + 0x184, 1)[0] == 0x12345678
    cp.write(root + 0x01, bytes([0]))

    # 2. 首帧 changed==1 -> build 写入精确 1620B 打包表 -> 次帧 changed==0（去重）
    assert cp.call('r5_grid_live_changed', work, out_obj) == 1
    cp.write(force_va, bytes([1]))
    cp.write(history + 0x27, bytes([2]))  # 非 state 4 不消耗 force 标志
    cp.call('r5_grid_live_build', work, out_obj)
    expected_packed = cp.read(bank + 81352 + 4 * 12960 + 7 * 1620, 1620)
    assert cp.read(table_pool + 1620, 1620) == expected_packed
    assert cp.read(force_va, 1) == bytes([1])
    assert cp.call('r5_grid_live_changed', work, out_obj) == 1  # force==1 触发重建

    # history[0x27]==4 时消费 LIVE_FORCE_REBUILD -> 归零，随后去重生效
    cp.write(history + 0x27, bytes([4]))
    cp.call('r5_grid_live_build', work, out_obj)
    assert cp.read(force_va, 1) == bytes([0])
    assert cp.call('r5_grid_live_changed', work, out_obj) == 0
    built_key_slot5 = cp.words(live_bss + (1 * 3 + 1) * 4, 1)[0]
    assert built_key_slot5 != 0

    # 3. SRAM 上传失效检测（r5_grid420_uploaded_sram）
    #    给 cam=1, ch=0 写入一个槽 12 level=0 的缓存键，再上传槽 12 静态表 -> 保留 ch=0、失效 ch=1
    view = cp.words(0x1a39458, 1)[0]
    gen_id = cp.words(view + 12, 1)[0]
    key_slot12 = ((gen_id & 0xffffff) << 8) | (12 << 3) | 0
    cp.write(live_bss + (1 * 3 + 0) * 4, struct.pack('<I', key_slot12))
    arg1 = 0x312b000
    slot12_level0_va = bank + 81352 + 11 * 12960 + 7 * 1620
    cp.write(arg1, struct.pack('<II', 0, slot12_level0_va))
    cp.call('r5_grid420_uploaded_sram', 0x312c000, arg1)
    assert len(sram_calls) == 1
    assert cp.words(live_bss + (1 * 3 + 0) * 4, 1)[0] == key_slot12
    assert cp.words(live_bss + (1 * 3 + 1) * 4, 1)[0] == 0

    # 4. 恢复原厂态退出自定义滤镜：env[6]==1 时回写 history+0x5c 至 table，杜绝视频首帧闪烁
    cp.write(live_bss + (1 * 3 + 1) * 4, struct.pack('<I', built_key_slot5))
    r.native_target(0x84c)
    r.service()
    assert r.selected() == (0, 0, 0)
    assert cp.call('r5_grid_live_changed', work, out_obj) == 1
    native_hist_lut = bytes((i * 7 + 3) & 0xff for i in range(1620))
    cp.write(history + 0x5c, native_hist_lut)
    cp.call('r5_grid_live_build', work, out_obj)
    assert len(native_build_calls) == 1
    assert cp.read(table_pool + 1620, 1620) == native_hist_lut
    assert cp.words(live_bss + (1 * 3 + 1) * 4, 1)[0] == 0

    # 5. 清零钩子验证：r5_grid_live_reset 与 0xaacfa0 (r5_grid_fixed_reset_gate)
    cp.write(live_bss, struct.pack('<12I', *range(1, 13)))
    dst_zero = 0x312d000
    cp.write(dst_zero, b'\xff' * 32)
    cp.call('r5_grid_live_reset', dst_zero, 32)
    assert cp.words(live_bss, 12) == (0,) * 12
    assert cp.read(dst_zero, 32) == bytes(32)

    cp.write(live_bss, struct.pack('<12I', *range(101, 113)))
    cp.cpu.reg_write(A32.UC_ARM_REG_R1, 0x11223344)
    cp.cpu.reg_write(A32.UC_ARM_REG_R2, 0x55667788)
    cp.cpu.reg_write(A32.UC_ARM_REG_SP, cp.STACK + 0x8000)
    cp.cpu.reg_write(A32.UC_ARM_REG_LR, cp.STOP | 1)
    cp.cpu.reg_write(A32.UC_ARM_REG_CPSR, (cp.cpu.reg_read(A32.UC_ARM_REG_CPSR) & ~0xf8000000) | 0xa0000000)
    cp.cpu.emu_start(0xaacfa0 | 1, 0xaacfa4, count=5000)
    assert cp.cpu.reg_read(A32.UC_ARM_REG_PC) == 0xaacfa4
    assert cp.cpu.reg_read(A32.UC_ARM_REG_R0) == 0x7f98
    assert cp.cpu.reg_read(A32.UC_ARM_REG_R1) == 0x11223344
    assert cp.cpu.reg_read(A32.UC_ARM_REG_R2) == 0x55667788
    assert (cp.cpu.reg_read(A32.UC_ARM_REG_CPSR) & 0xf8000000) == 0xa0000000
    assert cp.words(live_bss, 12) == (0,) * 12


def test_wave2_3c_waveform_v2_cp_to_ap_all6_custom_aspects_and_orient():
    """端到端验证 3C 波形图 V2：ASP2 桥接、6 自定义画幅 CP 采样编码、朝向同步及 AP 接收校验。"""
    assert receipt['waveform_CP']['reverse_exact'] is True
    assert receipt['waveform_AP']['reverse_exact'] is True
    assert receipt['waveform_CP']['aspect_desc_va'] == 0x00bef218
    assert receipt['waveform_CP']['aspect_desc_magic'] == 0x32505341
    assert receipt['waveform_CP']['aspect_desc_base'] == 0x01a39490

    # 验证 0x5e3ee8 启动清零上限已覆盖至 0x1a39700
    cp = CP(cp_raw)
    assert cp.read(0x5e3ee8, 4) == bytes.fromhex('003709e3')
    assert cp.words(0x00bef218, 2) == (0x32505341, 0x01a39490)

    wfm_cp_syms = _setup_cp_wfm2(cp)
    aspect_select = receipt['aspect_CP']['symbols']['r5_cp_select']

    # 1. 验证 cp_aspect_compact.c 的 r5_cp_select 发布 ASP2 seqlock (0x1a39490) 与纯 ID (0x1a39498)
    gfw_va = 0x0157aa10
    cp.write(0x01a39490, bytes(0x20))
    for wire, expected_id in ((0xe0, 4), (0xe1, 5), (0xe2, 6), (0xe3, 7), (0xe4, 8), (0xe5, 9), (2, 0)):
        cp.call(aspect_select, gfw_va, wire)
        seq, _, pub_id = cp.words(0x01a39490, 3)
        assert (seq & 1) == 0 and seq > 0
        assert pub_id == expected_id
        assert cp.words(gfw_va + 0xcc, 1)[0] == 2

    # 2. 验证 wfm2_cp_on_orient_msg 朝向同步（0xe8 WFMO）
    def msg_size_stub(uc, addr, size, user_data):
        if addr == 0x00baad0c:
            uc.reg_write(A32.UC_ARM_REG_R0, 12)
            uc.reg_write(A32.UC_ARM_REG_PC, uc.reg_read(A32.UC_ARM_REG_LR))
    cp.cpu.hook_add(UC_HOOK_CODE, msg_size_stub, begin=0x00baad0c, end=0x00baad0e)

    msg_buf = 0x3130000
    for orient in (1, 2, 0):
        pkt = struct.pack('<4B2I', 0xe8, 1, orient, orient ^ 0x5a, 0x4f4d4657, 0x4f4d4657 ^ orient)
        cp.write(msg_buf, pkt)
        assert cp.call(wfm_cp_syms['wfm2_cp_on_orient_msg'], msg_buf, 0x80020002) == 1
        assert cp.read(wfm_cp_syms['g_wfm2_cp_state'] + 25, 1) == bytes([orient])

    # 3. 构造 48x30 合成测光网格，遍历原生 3:2 (0) + 本地 6 自定义画幅 (4..9) 跑真实 CP 采样与封装
    cp.write(0x0192b6b4, struct.pack('<I', 2))     # OPD_RUN_STATE = 2
    cp.write(0x02165474, struct.pack('<I', 1))     # VFX_HIST_CONT = 1
    cp.write(0x01f13a1e, struct.pack('<H', 113))   # scale_b2c = 113
    cp.write(0x0157b7bc, struct.pack('<I', 1))     # GFW_EXEC_MODE = Still EE
    cp.write(0x0157aadc, struct.pack('<I', 2))     # GFW_ASPECT = 3:2/custom

    smap_va = 0x3140000
    item_va = 0x3142000
    ctrl_va = 0x3143000
    y_src_va = 0x3144000
    notify_pkt_va = 0x3145000
    # 梯度测光数据：含暗部(4)、中灰(800)、高光过曝(4095)
    smap_vals = [4 if c == 0 else (4095 if c == 47 else 200 + (c * 40 + r * 30)) for r in range(30) for c in range(48)]
    cp.write(smap_va, struct.pack('<' + 'H' * len(smap_vals), *smap_vals))
    cp.write(item_va, struct.pack('<II4xHH', smap_va, 8, 48, 30))
    cp.write(ctrl_va + 0x1c8, struct.pack('<I', item_va))
    cp.write(y_src_va, bytes(256))

    # 切为竖屏 CW90 (orient=1) 验证帧头 orient 字段穿透
    pkt_cw = struct.pack('<4B2I', 0xe8, 1, 1, 1 ^ 0x5a, 0x4f4d4657, 0x4f4d4657 ^ 1)
    cp.write(msg_buf, pkt_cw)
    assert cp.call(wfm_cp_syms['wfm2_cp_on_orient_msg'], msg_buf, 0x80020002) == 1

    captured_packets = {}
    for wire, expected_id in ((2, 0), (0xe0, 4), (0xe1, 5), (0xe2, 6), (0xe3, 7), (0xe4, 8), (0xe5, 9)):
        cp.call(aspect_select, gfw_va, wire)
        cp.call(wfm_cp_syms['wfm2_cp_on_opd_publish'], ctrl_va, count=500000)
        cp.write(notify_pkt_va, bytes(0x40a))
        cp.write(notify_pkt_va + 4, struct.pack('<HH2xH', 0x040a, 0, 0))
        cp.call(wfm_cp_syms['wfm2_cp_pack_notify'], y_src_va, notify_pkt_va, count=200000)
        raw_pkt = cp.read(notify_pkt_va, 0x40a)
        wf = raw_pkt[0x10a:0x10a + 748]
        magic, seq, cols, bins, flags, active_rows, c0, c1, peak, floor, aspect_id, orient = struct.unpack_from('<IH10B', wf, 0)
        assert magic == 0x334d4657
        assert (cols, bins, c0, c1) == (48, 89, 0, 48)
        assert (flags & 0x01) != 0
        assert bool(flags & 0x10) == (expected_id != 0)
        assert aspect_id == expected_id
        assert orient == 1
        assert 1 <= active_rows <= 30
        captured_packets[expected_id] = raw_pkt

    # 4. 将 CP 产出的全部 7 档画幅 WFM3 报文直接送入真实 ARM64 waveform_AP (appFw.so)
    ap = AP(candidate[0])
    wfm_ap_syms = receipt['waveform_AP']['symbols']
    wfm_ap_bind = receipt['waveform_AP']['bindings']

    # 桩接 ap_plt_memcpy
    def ap_memcpy(a):
        dst, src, n = a.arg(0), a.arg(1), a.arg(2)
        a.write(dst, a.read(src, n))
        return dst
    ap.stub(wfm_ap_bind['ap_plt_memcpy'], ap_memcpy)

    # 4a. 菜单选项校验器 wfm2_val_081b 仅接受 0/1，拒绝 2
    assert ap.call(wfm_ap_syms['wfm2_val_081b'], 0) == 1
    assert ap.call(wfm_ap_syms['wfm2_val_081b'], 1) == 1
    assert ap.call(wfm_ap_syms['wfm2_val_081b'], 2) == 0

    # 4b. 多语言菜单文案 wfm2_lookup_menu_text（简中 / 英文）
    ap.write(wfm_ap_bind['wfm2_native_lang_val'], struct.pack('<I', 25))
    assert ap.string(ap.call(wfm_ap_syms['wfm2_lookup_menu_text'], 0)) == '波形图显示'
    ap.write(wfm_ap_bind['wfm2_native_lang_val'], struct.pack('<I', 0))
    assert ap.string(ap.call(wfm_ap_syms['wfm2_lookup_menu_text'], 0)) == 'Waveform Display'

    # 4c. 启用态（081b == 0）：全部 0 + 4..9 画幅帧成功写入三缓冲并更新 active=(READY | aspect<<4 | slot)
    ap.write(wfm_ap_bind['wfm2_native_081b_val'], struct.pack('<I', 0))
    state_va = wfm_ap_syms['g_wfm2_ap_state']
    ap.write(state_va, struct.pack('<II', 0, 3))  # active=0, reader=3 (idle)
    pkt_va = ap.DATA + 0x70000
    dst_hist = ap.DATA + 0x72000

    for expected_id in (0, 4, 5, 6, 7, 8, 9):
        raw_pkt = captured_packets[expected_id]
        ap.write(pkt_va, raw_pkt)
        ap.call(wfm_ap_syms['wfm2_ap_on_notify'], dst_hist, pkt_va + 0x0a, 256)
        active = ap.words(state_va, 1)[0]
        assert (active & 0x80000000) != 0
        assert ((active >> 4) & 0x0f) == expected_id
        slot = active & 3
        assert slot < 3
        stored_wf = ap.read(state_va + 8 + slot * 748, 748)
        assert stored_wf == raw_pkt[0x10a:0x10a + 748]

    # 4d. 关闭态（081b == 1）：立即清除 active 并保留原厂直方图 memcpy
    ap.write(wfm_ap_bind['wfm2_native_081b_val'], struct.pack('<I', 1))
    ap.call(wfm_ap_syms['wfm2_ap_on_notify'], dst_hist, pkt_va + 0x0a, 256)
    assert ap.words(state_va, 1)[0] == 0


def _recipe_slot_key(raw_recipe, slot):
    rec = raw_recipe[128 + (slot - 1) * 2452:128 + slot * 2452]
    return hashlib.sha256(b'R5COLOR1' + rec[92:2447]).digest()


def _pack_r5tune2(entries, generation=10):
    buf = bytearray(64 + len(entries) * 48)
    buf[:8] = b'R5TUNE2\0'
    struct.pack_into('<IIQ', buf, 8, 2, len(entries), generation)
    for idx, (key, initial, saved) in enumerate(entries):
        at = 64 + idx * 48
        buf[at:at + 32] = key
        struct.pack_into('<8b', buf, at + 32, *initial)
        struct.pack_into('<8b', buf, at + 40, *saved)
    struct.pack_into('<I', buf, 24, zlib.crc32(buf))
    return bytes(buf)


def _read_offsets(r, slot):
    at = r.ap.DATA + 0x90000
    out = []
    for p in range(8):
        assert r.ap.call('r5_tune_offset', slot, p, at) == 0
        out.append(struct.unpack('<i', r.ap.read(at, 4))[0])
    return tuple(out)


def test_wave2_r5tune_auto_evict_unused_entries_when_full():
    """验证 R5TUNE.BIN 满 128 条时自动淘汰非在用旧条目（优先未改动项），不触发 [微调已满] 且保留在用与已改动项。"""
    base_init = (0, 0, 0, 0, 0, 0, 3, 0)
    slot1_key = _recipe_slot_key(recipe(), 1)
    slot1_saved = (2, -1, 1, 0, 0, 1, 1, 2)

    # 场景 A：10 条非在用且已改动偏移 + 117 条非在用未改动偏移 + 1 条命中当前槽 1 = 128 条满额
    modified_unused_keys = [hashlib.sha256(f'old-mod-{i}'.encode()).digest() for i in range(10)]
    untouched_unused_keys = [hashlib.sha256(f'old-zero-{i}'.encode()).digest() for i in range(117)]
    entries_a = (
        [(k, base_init, (1, 0, 0, 0, 0, 0, 0, 0)) for k in modified_unused_keys]
        + [(k, base_init, (0,) * 8) for k in untouched_unused_keys]
        + [(slot1_key, base_init, slot1_saved)]
    )
    assert len(entries_a) == 128
    tune_full_a = _pack_r5tune2(entries_a)

    r = NativeE4Replay(files={'R5NATIVE.BIN': recipe(), 'R5TUNE.BIN': tune_full_a})
    r.boot()
    assert r.ap.call('r5_tune_status') == 0

    # 1. 全部 24 槽均不得再显示 [微调已满]
    for slot in range(1, 25):
        assert r.ap.call('r5_tune_slot_full', slot) == 0
        title_id = r.ap.call('n12_title_name', 0x160f + slot)
        assert not r.ap.string(r.ap.call('r5_filter_menu_text', title_id)).startswith('[微调已满]')

    # 2. 槽 1 既有的已保存微调完好保留
    assert _read_offsets(r, 1) == slot1_saved

    # 3. 新身份槽 2 成功淘汰未改动旧条目并完成微调、落盘与重启恢复
    slot2_delta = (-2, 1, 0, 1, 0, 2, 1, 3)
    display_custom(r, 2)
    for p, v in enumerate(slot2_delta):
        assert r.ap.call('r5_tune_offset_edit', 2, p, v) == 0
    r.choose(2)
    r.service()
    assert r.selected() == (2, 2, 2)
    assert _read_offsets(r, 2) == slot2_delta

    # 校验落盘 R5TUNE.BIN：保留全部 10 条非在用已改动记录 + 槽 1 + 新增槽 2，且总记录数 <= 128
    saved_bin = r.files['R5TUNE.BIN']
    saved_count = struct.unpack_from('<I', saved_bin, 12)[0]
    assert saved_count <= 128
    disk_keys = {saved_bin[64 + i * 48:64 + i * 48 + 32] for i in range(saved_count)}
    assert slot1_key in disk_keys
    assert _recipe_slot_key(recipe(), 2) in disk_keys
    for k in modified_unused_keys:
        assert k in disk_keys

    restarted = NativeE4Replay(files=r.files)
    restarted.boot()
    assert restarted.ap.call('r5_tune_status') == 0
    assert _read_offsets(restarted, 1) == slot1_saved
    assert _read_offsets(restarted, 2) == slot2_delta

    # 场景 B：127 条非在用全部已改动 + 1 条命中槽 1 = 128 条满额 -> 仍回退淘汰最老非在用条目，不卡死
    entries_b = (
        [(hashlib.sha256(f'all-mod-{i}'.encode()).digest(), base_init, (1, 0, 0, 0, 0, 0, 0, 0)) for i in range(127)]
        + [(slot1_key, base_init, slot1_saved)]
    )
    r2 = NativeE4Replay(files={'R5NATIVE.BIN': recipe(), 'R5TUNE.BIN': _pack_r5tune2(entries_b)})
    r2.boot()
    assert r2.ap.call('r5_tune_status') == 0
    for slot in range(1, 25):
        assert r2.ap.call('r5_tune_slot_full', slot) == 0
    assert _read_offsets(r2, 1) == slot1_saved
    display_custom(r2, 2)
    assert r2.ap.call('r5_tune_offset_edit', 2, 0, 3) == 0
    r2.choose(2)
    r2.service()
    assert _read_offsets(r2, 2)[0] == 3


def test_wave2_movie_mode_allows_custom_filters_and_factory_release():
    """验证视频 / S&Q 模式（0x17ffd84()==1 且 *0x28bfdcc()==1）下自定义滤镜正常可见可用，且静切视后可无阻退回原厂外观。"""
    r = Replay(files={'R5NATIVE.BIN': recipe()})
    movie_mode = [0]
    mode_ptr = r.ap.DATA + 0x7e800
    r.ap.write(mode_ptr, struct.pack('<I', 0))
    r.ap.stub(0x17ffd84, lambda a: movie_mode[0])
    r.ap.stub(0x28bfdcc, lambda a: mode_ptr)
    r.boot()

    # 1. 静态模式先选中自定义滤镜槽 5
    r.choose(5)
    r.service()
    assert r.selected() == (5, 5, 5)

    # 2. 切换至视频模式（0x17ffd84() == 1 且 *0x28bfdcc() == 1）
    movie_mode[0] = 1
    r.ap.write(mode_ptr, struct.pack('<I', 1))

    # 2a. 视频模式下全部 24 槽必须可见且可用（不再误判为未导入自定义滤镜）
    r.ap.stub('n12_stock_visible', lambda a: 1)
    r.ap.stub('n12_stock_available', lambda a: 1)
    for slot in range(1, 25):
        mid = 0x160f + slot
        assert r.ap.call('n12_visible', 0, mid) == 1
        assert r.ap.call('n12_available', 0, mid) == 1

    # 2b. 视频模式下从原自定义滤镜槽 5 切换并确认原厂 ST (0x84c) -> 必须成功释放回 slot 0 且触发原厂 select
    stock_selected = []
    r.ap.stub('n12_stock_select', lambda a: stock_selected.append(a.arg(0)) or 0)
    r.mid = 0x84c
    r.ap.call('n12_select', 0)
    r.service()
    assert r.selected() == (0, 0, 0)
    r.ap.call('n12_select', 0)
    assert stock_selected == [0]

    # 2c. 视频模式下直接切换到另一款自定义滤镜槽 12 必须成功应用
    r.mid = 0x160f + 12
    r.ap.call('n12_select', 18 + 12)
    r.service()
    assert r.selected() == (12, 12, 12)


def test_p0_la_ea5_video_af_and_level_on_histogram():
    """验证 P0.1 LA-EA5 视频 AF 1B 解锁与 P0.2 直方图水平线菜单及 LCD/EVF Hook 机器码行为。"""
    ap_bytes = candidate[0]
    # 1. LA-EA5 AP 0x515C7A8: 0x02 -> 0x00
    assert receipt['lens_AF_AP']['reverse_exact'] is True
    assert ap_bytes[0x515C7A8] == 0x00

    # 2. 直方图水平线菜单元信息（mkey=0x446 迁入显示选项 0x3a[12]，2 项开关，静态/视频全可见）
    assert struct.unpack_from('<I', ap_bytes, 0x0586da4c)[0] == 2
    assert struct.unpack_from('<II', ap_bytes, 0x0586da24) == (0, 0)
    assert struct.unpack_from('<I', ap_bytes, 0x0504f838)[0] == 0x0446

    # 3. Unicorn 验证 LCD / EVF 直方图电子水平线开关 Hook 与多语言文本
    ap = AP(candidate[0])
    wfm_ap_syms = receipt['waveform_AP']['symbols']
    wfm_ap_bind = receipt['waveform_AP']['bindings']

    ap.write(wfm_ap_bind['wfm2_native_lang_val'], struct.pack('<I', 25))
    assert ap.string(ap.call(wfm_ap_syms['wfm2_lookup_menu_text'], 4)) == '直方图水平线'
    ap.write(wfm_ap_bind['wfm2_native_lang_val'], struct.pack('<I', 0))
    assert ap.string(ap.call(wfm_ap_syms['wfm2_lookup_menu_text'], 4)) == 'Level on Histogram'

    # 构造临时 LCD / EVF 可见性表（默认第 3 字节为 0，表示原厂直方图页隐藏水平仪）
    tbl = ap.DATA + 0x7e000
    ap.write(tbl, bytes(128))
    # 关闭 0x081d (=0)：返回原厂表值 0
    ap.write(wfm_ap_bind['wfm2_native_081d_val'], struct.pack('<I', 0))
    assert ap.call(wfm_ap_syms['wfm2_lcd_hist_disp_hook'], tbl, 30) == 0
    assert ap.call(wfm_ap_syms['wfm2_evf_hist_disp_hook'], tbl, 5) == 0
    # 开启 0x081d (=1)：水平仪控件 (LCD x1=30, EVF w1=5) 返回 1，其余控件仍返回原厂值 0
    ap.write(wfm_ap_bind['wfm2_native_081d_val'], struct.pack('<I', 1))
    assert ap.call(wfm_ap_syms['wfm2_lcd_hist_disp_hook'], tbl, 30) == 1
    assert ap.call(wfm_ap_syms['wfm2_lcd_hist_disp_hook'], tbl, 25) == 0
    assert ap.call(wfm_ap_syms['wfm2_evf_hist_disp_hook'], tbl, 5) == 1
    assert ap.call(wfm_ap_syms['wfm2_evf_hist_disp_hook'], tbl, 4) == 0


def test_p0_grid_crop_follows_all_6_custom_aspects_landscape_and_portrait():
    """验证 P0.3 四种构图网格矩形跟随全部 6 档自定义照片画幅（横/竖屏），且不误伤视频模式。"""
    ap = AP(candidate[0])
    aspect_syms = receipt['aspect_AP']['symbols']
    grid_crop_fn = aspect_syms['r5_aspect_grid_crop']
    sel_va = receipt['aspect_AP']['selection']
    slots_va = 0x8f13068

    widget = ap.DATA + 0x7d000
    rect_va = widget + 0x218

    # 1. 遍历 6 档自定义画幅 × 横屏(0) / 竖屏(1)
    ratios = ((17, 6), (65, 24), (5, 4), (7, 6), (191, 100), (47, 20))
    for idx, (num, den) in enumerate(ratios):
        aspect_id = 4 + idx
        token = 0x100 | aspect_id
        ap.write(sel_va, struct.pack('<I', token))
        # 写入一个有效的静态自定义 guide 槽 (widget!=0, completed==token, custom==1)
        ap.write(slots_va, struct.pack('<QQIBB2x', widget, 1, token, 0, 1))
        for portrait in (0, 1):
            ap.write(widget, bytes(0x240))
            ap.write(widget + 0x20c, struct.pack('<I', 1))  # 3:2 静态基底
            ap.write(widget + 0x22c, struct.pack('<I', 1 if portrait else 0))
            src_w, src_h = (360, 540) if portrait else (600, 400)
            ap.write(rect_va, struct.pack('<4i', 20, 40, src_w, src_h))
            ap.call(grid_crop_fn, widget, rect_va)
            rx, ry, rw, rh = struct.unpack('<4i', ap.read(rect_va, 16))
            assert rw > 0 and rh > 0
            # 验证居中对称且宽高比误差 < 2%
            assert (rx - 20) * 2 + rw == src_w
            assert (ry - 40) * 2 + rh == src_h
            target_r = (den / num) if portrait else (num / den)
            assert abs((rw / rh) - target_r) / target_r < 0.02

        # 2. 视频模式（field +0x20c == 3 表示 16:9）下绝不篡改网格矩形
        ap.write(widget + 0x20c, struct.pack('<I', 3))
        ap.write(widget + 0x22c, struct.pack('<I', 0))
        ap.write(rect_va, struct.pack('<4i', 0, 60, 640, 360))
        ap.call(grid_crop_fn, widget, rect_va)
        assert struct.unpack('<4i', ap.read(rect_va, 16)) == (0, 60, 640, 360)


def test_p0_p1_cp_layout_early_stack_zero_and_ai_auto_audit():
    """验证波形图 V2 迁至 0x01af9000、Core 0 早启栈零污染及 AI Auto 叠加层审计（若启用）。"""
    assert receipt['waveform_CP']['rx_va'] == 0x01af9000
    assert receipt['waveform_CP']['rw_va'] == 0x01afa000
    assert receipt['waveform_CP']['loader_va'] == 0x00bef168
    assert receipt['waveform_CP']['veneers'][0] == '0xbefe74'

    # Core 0 早启栈保护区 [0x00109d5c, 0x00109f28) 必须 100% 全零
    cp_bytes = cp_raw
    CP_BASE = 0x00108000
    assert cp_bytes[0x00109d5c - CP_BASE:0x00109f28 - CP_BASE] == bytes(0x00109f28 - 0x00109d5c)

    if receipt.get('ai_auto_enabled'):
        assert receipt['af_port_CP']['reverse_exact'] is True
        assert receipt['af_port_CP']['early_stack_zero_verified'] is True
        assert receipt['af_port_AP']['reverse_exact'] is True
        assert struct.unpack_from('<I', cp_bytes, 0x20120)[0] == 0x01af8000
        assert struct.unpack_from('<I', cp_bytes, 0x2014c)[0] == 0x0090d000
        assert struct.unpack_from('<I', cp_bytes, 0xae7fe4)[0] == 0x005e3f4c



