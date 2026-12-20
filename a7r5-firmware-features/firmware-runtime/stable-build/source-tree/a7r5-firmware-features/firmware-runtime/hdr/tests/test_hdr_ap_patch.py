"""自动 HDR 合成 AP 补丁（hdr/patch.py）静态审计与 Unicorn AArch64 机器码仿真验证套件。"""
import importlib.util
import io
import os
import struct
from pathlib import Path

from elftools.elf.elffile import ELFFile
import pytest
from unicorn import Uc, UC_ARCH_ARM64, UC_HOOK_CODE, UC_MODE_ARM
from unicorn.arm64_const import (
    UC_ARM64_REG_S0,
    UC_ARM64_REG_S1,
    UC_ARM64_REG_SP,
    UC_ARM64_REG_X0,
    UC_ARM64_REG_X1,
    UC_ARM64_REG_X2,
    UC_ARM64_REG_X3,
    UC_ARM64_REG_X4,
    UC_ARM64_REG_X5,
    UC_ARM64_REG_X6,
    UC_ARM64_REG_X7,
    UC_ARM64_REG_X19,
    UC_ARM64_REG_X29,
    UC_ARM64_REG_X30,
)

HDR_DIR = Path(__file__).resolve().parents[1]
RUNTIME_DIR = HDR_DIR.parent
WFM_DIR = RUNTIME_DIR / 'waveform'
REPO_ROOT = next(p for p in HDR_DIR.parents if (p / 'a7r5-dat-tool').is_dir())


def _load_mod(path: Path, name: str):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _find_stock_ap() -> bytes:
    """从环境变量或工作区原厂 4.00 cnflasha15.img 加载 appFw.so。"""
    env_ap = os.environ.get('A7R5_STOCK_AP_SO')
    if env_ap:
        p = Path(env_ap).expanduser()
        if p.is_file():
            return p.read_bytes()
    img = REPO_ROOT / 'a7r5-firmware-images/标准固件_19项/明文分区_17项/cnflasha15.img'
    if img.is_file():
        import sys
        if str(REPO_ROOT / 'a7r5-dat-tool') not in sys.path:
            sys.path.insert(0, str(REPO_ROOT / 'a7r5-dat-tool'))
        from a7r5dat.ext2_patch import reader
        fs = reader(img.read_bytes())
        return fs.read_inode(fs.walk('/lib/appFw.so'))
    pytest.skip('缺少原厂 4.00 appFw.so 或 cnflasha15.img，跳过二进制装配仿真测试')


@pytest.fixture(scope='module')
def patched_bundle(tmp_path_factory):
    stock_ap = _find_stock_ap()
    wfm_mod = _load_mod(WFM_DIR / 'patch.py', 'test_wfm_patch_for_hdr')
    hdr_mod = _load_mod(HDR_DIR / 'patch.py', 'test_hdr_patch_mod')

    work = tmp_path_factory.mktemp('hdr_ap_sim')
    ap_wfm, wfm_rec = wfm_mod.patch_ap(stock_ap, stock_ap, work / 'wfm')
    ap_hdr, hdr_rec = hdr_mod.patch_ap(ap_wfm, stock_ap, work / 'hdr')
    return {
        'stock': stock_ap,
        'ap_wfm': ap_wfm,
        'ap_hdr': ap_hdr,
        'wfm_rec': wfm_rec,
        'hdr_rec': hdr_rec,
        'hdr_mod': hdr_mod,
    }


def _make_uc(ap_bytes: bytes):
    """构建 Unicorn AArch64 仿真机：映射全部新追加的 RX/RW 段 + 原厂参数页 + 桩页。"""
    mu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    elf = ELFFile(io.BytesIO(ap_bytes))

    # 映射新增的 0x08f20000..0x08f90000 (waveform + hdr RX/RW)
    mu.mem_map(0x08f20000, 0x80000)
    for seg in elf.iter_segments():
        if seg['p_type'] == 'PT_LOAD' and seg['p_vaddr'] >= 0x08f20000:
            if seg['p_filesz'] > 0:
                mu.mem_write(seg['p_vaddr'], ap_bytes[seg['p_offset']:seg['p_offset'] + seg['p_filesz']])

    # 映射原厂全局参数页（0x07f10000..0x07f30000：包含 apid=0x05ee @ 0x07f1f068, lang @ 0x07f22318；
    # 0x08010000..0x08020000：包含屏幕方向 direction @ 0x08014ed8）
    mu.mem_map(0x07f10000, 0x20000)
    mu.mem_map(0x08010000, 0x10000)

    # 映射 PLT / 跳回目标占位页（放入 RET 指令供拦截记录调用）
    mu.mem_map(0x016d0000, 0x20000)
    mu.mem_map(0x01800000, 0x10000)
    mu.mem_map(0x02490000, 0x10000)
    mu.mem_map(0x03540000, 0x20000)
    ret_insn = struct.pack('<I', 0xd65f03c0)  # RET
    for stub in (
        0x016d9370,  # ap_plt_text_set_cstr
        0x016db4f0,  # native TextSprite::setString(uint32_t)
        0x016da6b0,  # mpr::RecordStill
        0x016db660,  # WidgetSystem::notifyDrawEv
        0x016db610,  # ap_plt_widget_set_size
        0x016dac20,  # ap_plt_widget_set_mode
        0x016da8d0,  # ap_plt_vec2_init
        0x016da960,  # ap_plt_set_rect_pos
        0x016dbce0,  # ap_plt_set_rect_size
        0x016da300,  # ap_plt_ccolor_init
        0x016da040,  # ap_plt_set_rect_color
        0x01800da8,  # ap_native_key_cb_cont
        0x0249c5cc,  # ap_native_excl_map_ctor
        0x0354af04,  # ap_native_set_drive_mode_cont
        0x0354b148,  # ap_native_set_bracket_mode_cont
    ):
        mu.mem_write(stub, ret_insn)

    # 映射栈与哨兵返回地址
    mu.mem_map(0x10000000, 0x10000)
    mu.mem_map(0x20000000, 0x10000)  # 通用 scratch 数据区
    sentinel = 0x10000000
    mu.mem_write(sentinel, ret_insn)
    return mu, sentinel


def _read_cstr(mu: Uc, addr: int) -> str:
    data = bytes(mu.mem_read(addr, 256))
    return data.split(b'\x00', 1)[0].decode('utf-8')


def test_menu_layout_and_reversible_audit(patched_bundle):
    ap_hdr = patched_bundle['ap_hdr']
    hdr_rec = patched_bundle['hdr_rec']
    wfm_rec = patched_bundle['wfm_rec']

    assert hdr_rec['reverse_exact'] is True
    assert hdr_rec['rx_bytes'] <= 0x40000
    assert hdr_rec['bss_bytes'] <= 0x10000
    assert hdr_rec['prev_set_string_va'] == wfm_rec['symbols']['wfm2_text_hook']

    # 验证 Group 0x05「阶段曝光设置」排序：第 1..4 项 = [0x012b, 0x012c, 0x012d, 0x012a]
    expected = [
        (0x012b, 0x05898ed0),
        (0x012c, 0x05885b88),
        (0x012d, 0x0585fa38),
        (0x012a, 0x0588a050),
    ]
    for i, (exp_mkey, exp_ptr) in enumerate(expected):
        mkey, dptr = struct.unpack_from('<QQ', ap_hdr, 0x058636b8 + i * 0x10)
        assert (mkey, dptr) == (exp_mkey, exp_ptr)

    # 验证 desc_012a 关键字段（scr=0x2ed, 完整对齐 desc_012c 模式转盘表, row_count=4, direct_set=1, +0x78=hdr_get_05ee, +0xa8=hdr_menu_012a_avail）
    assert struct.unpack_from('<I', ap_hdr, 0x0587a070)[0] == 0x02ed
    assert ap_hdr[0x0587a078:0x0587a0a4] == ap_hdr[0x05875bb0:0x05875bdc]
    assert struct.unpack_from('<I', ap_hdr, 0x0587a0a4)[0] == 4
    assert struct.unpack_from('<Q', ap_hdr, 0x0587a0c8)[0] == hdr_rec['symbols']['hdr_get_05ee']
    assert ap_hdr[0x0587a0e0] == 1
    assert struct.unpack_from('<Q', ap_hdr, 0x0587a0f8)[0] == hdr_rec['symbols']['hdr_menu_012a_avail']
    # 验证已移除错误的 Widget::setParent 绑定，且 hdr_native_05ee_val / direction 绑定准确
    assert 'ap_plt_widget_set_parent' not in hdr_rec['bindings']
    assert hdr_rec['bindings']['hdr_native_05ee_val'] == 0x07f1f068
    assert hdr_rec['bindings']['hdr_native_direction_val'] == 0x08014ed8

    # 验证原厂 .rodata 0x0430eb40 保持原样未篡改，且 0x0170eb68 已挂接至 hdr_excl_05ee_init_hook
    stock = patched_bundle['stock']
    assert ap_hdr[0x0430eb40:0x0430eb40 + 40] == stock[0x0430eb40:0x0430eb40 + 40]
    hdr_mod = patched_bundle['hdr_mod']
    assert hdr_mod.decode_aarch64_bl(0x0170eb68, ap_hdr[0x0170eb68:0x0170eb6c]) == hdr_rec['symbols']['hdr_excl_05ee_init_hook']

    # 验证 row[0..3] 的 val、strid、干净子菜单/图标字段、无行级禁用哨兵 0x1086 与完整对齐 row0_012c 的模式转盘允许表
    for i in range(4):
        base = 0x03fa5c00 + i * 0x80
        assert struct.unpack_from('<I', ap_hdr, base + 0x08)[0] == 0x02fe7700 + i
        assert struct.unpack_from('<I', ap_hdr, base + 0x14)[0] == 0x02fe7704 + i
        assert ap_hdr[base + 0x1c:base + 0x28] == ap_hdr[0x03fa9f1c:0x03fa9f28]
        assert struct.unpack_from('<I', ap_hdr, base + 0x34)[0] == i
        assert struct.unpack_from('<I', ap_hdr, base + 0x3c)[0] == 0x00004c85
        assert ap_hdr[base + 0x44:base + 0x6c] == ap_hdr[0x03fa9f44:0x03fa9f6c]
        assert ap_hdr[base + 0x6c:base + 0x74] == ap_hdr[0x03fa9f6c:0x03fa9f74]
        assert struct.unpack_from('<H', ap_hdr, base + 0x74)[0] == 0x1086
        assert ap_hdr[base + 0x78:base + 0x80] == ap_hdr[0x03fa9f78:0x03fa9f80]


def test_unicorn_validator_05ee(patched_bundle):
    mu, sentinel = _make_uc(patched_bundle['ap_hdr'])
    fn = patched_bundle['hdr_rec']['symbols']['hdr_val_05ee']

    for v in (0, 1, 2, 3):
        mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
        mu.reg_write(UC_ARM64_REG_X30, sentinel)
        mu.reg_write(UC_ARM64_REG_X0, v)
        mu.emu_start(fn, sentinel)
        assert mu.reg_read(UC_ARM64_REG_X0) == 1

    for v in (4, 5, 100, 0xffffffff):
        mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
        mu.reg_write(UC_ARM64_REG_X30, sentinel)
        mu.reg_write(UC_ARM64_REG_X0, v)
        mu.emu_start(fn, sentinel)
        assert mu.reg_read(UC_ARM64_REG_X0) == 0


def test_unicorn_excl_05ee_init_hook(patched_bundle):
    """验证 0x0170eb68 跳板保留全部 5 个原厂排他键（含默认 7）并追加 1/2 共 7 项且透传 x0/x3..x6。"""
    mu, sentinel = _make_uc(patched_bundle['ap_hdr'])
    hook = patched_bundle['hdr_rec']['symbols']['hdr_excl_05ee_init_hook']

    mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
    mu.reg_write(UC_ARM64_REG_X30, sentinel)
    mu.reg_write(UC_ARM64_REG_X0, 0x20003000)
    mu.reg_write(UC_ARM64_REG_X1, 0x0430eb40)
    mu.reg_write(UC_ARM64_REG_X2, 5)
    mu.reg_write(UC_ARM64_REG_X3, 0)
    mu.reg_write(UC_ARM64_REG_X4, 0x20004000)
    mu.reg_write(UC_ARM64_REG_X5, 0x20005000)
    mu.reg_write(UC_ARM64_REG_X6, 0x20006000)
    mu.emu_start(hook, 0x0249c5cc)

    assert mu.reg_read(UC_ARM64_REG_X0) == 0x20003000
    assert mu.reg_read(UC_ARM64_REG_X2) == 7
    assert mu.reg_read(UC_ARM64_REG_X3) == 0
    assert mu.reg_read(UC_ARM64_REG_X4) == 0x20004000
    assert mu.reg_read(UC_ARM64_REG_X5) == 0x20005000
    assert mu.reg_read(UC_ARM64_REG_X6) == 0x20006000

    tbl_ptr = mu.reg_read(UC_ARM64_REG_X1)
    assert (tbl_ptr & 7) == 0
    raw = struct.unpack('<14I', mu.mem_read(tbl_ptr, 56))
    pairs = [(raw[i], raw[i + 1]) for i in range(0, 14, 2)]
    assert pairs == [
        (0, 0x3032),
        (1, 0x3036),
        (2, 0x3036),
        (3, 0x3036),
        (6, 0x3035),
        (7, 0x3036),
        (8, 0x3034),
    ]


def test_unicorn_get_05ee(patched_bundle):
    """验证 desc_012a+0x78 读取回调读取用户/NVRAM 槽 0x07f1f068（不受排他槽 0x07f1f060=7 干扰），将越界值规范化为 0。"""
    mu, sentinel = _make_uc(patched_bundle['ap_hdr'])
    fn = patched_bundle['hdr_rec']['symbols']['hdr_get_05ee']
    # 模拟原厂排他槽 0x07f1f060 恒被强制写 7
    mu.mem_write(0x07f1f060, struct.pack('<I', 7))

    for raw_val, expected in ((0, 0), (1, 1), (2, 2), (3, 3), (6, 0), (7, 0), (8, 0), (0xffffffff, 0)):
        mu.mem_write(0x07f1f068, struct.pack('<I', raw_val))
        mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
        mu.reg_write(UC_ARM64_REG_X30, sentinel)
        mu.emu_start(fn, sentinel)
        assert mu.reg_read(UC_ARM64_REG_X0) == expected


def test_unicorn_chained_multilingual_text_hook(patched_bundle):
    """验证 hdr_text_hook 四语拦截 + 无缝穿透到 wfm2_text_hook（波形图/水平仪不受影响）。"""
    mu, sentinel = _make_uc(patched_bundle['ap_hdr'])
    hook = patched_bundle['hdr_rec']['symbols']['hdr_text_hook']
    plt_set_cstr = 0x016d9370
    plt_native_id = 0x016db4f0

    def call_text(lang_val: int, strid: int):
        mu.mem_write(0x07f22318, struct.pack('<I', lang_val))
        mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
        mu.reg_write(UC_ARM64_REG_X30, sentinel)
        mu.reg_write(UC_ARM64_REG_X0, 0x20001000)  # fake TextSprite*
        mu.reg_write(UC_ARM64_REG_X1, strid)
        mu.emu_start(hook, sentinel)
        assert mu.reg_read(UC_ARM64_REG_X0) == 0x20001000
        return mu.reg_read(UC_ARM64_REG_X1)

    # 1. 自动 HDR 菜单 4 语验证（ZHCN=25, ZHTW=24, JA=1, EN=0）
    assert _read_cstr(mu, call_text(25, 0x021c6291)) == '自动HDR合成'
    assert _read_cstr(mu, call_text(25, 0x02fe7700)) == '关'
    assert _read_cstr(mu, call_text(25, 0x02fe7701)) == '开（自然）'
    assert _read_cstr(mu, call_text(25, 0x02fe7702)) == '开（增强）'
    assert _read_cstr(mu, call_text(25, 0x02fe7703)) == '开（防重影）'
    assert _read_cstr(mu, call_text(24, 0x021c6291)) == '自動HDR合成'
    assert _read_cstr(mu, call_text(1, 0x021c6291)) == 'オートHDR合成'
    assert _read_cstr(mu, call_text(0, 0x021c6291)) == 'Auto HDR Merge'

    # 2. 穿透至 wfm2_text_hook（波形图标题 0x0204e599 必须被下游正确翻译！）
    wfm_title_ptr = call_text(25, 0x0204e599)
    assert '波形' in _read_cstr(mu, wfm_title_ptr)

    # 3. 无关原厂 strid 必须原样穿透两层钩子，落到原厂 0x016db4f0 且保持 w1 不变
    ret_id = call_text(25, 0x02001234)
    assert (ret_id & 0xffffffff) == 0x02001234
    _ = plt_set_cstr, plt_native_id


def test_unicorn_drive_bracket_and_key_hooks(patched_bundle):
    """验证 drive/bracket 状态捕获 + 全屏模态页 MENU 切后台 / DELETE 取消 / S1 秒退透传。"""
    mu, sentinel = _make_uc(patched_bundle['ap_hdr'])
    syms = patched_bundle['hdr_rec']['symbols']
    state_va = syms['g_r5_hdr_state']

    # 开启菜单第 4 项为「开（自然）」(apid=0x05ee 用户/NVRAM 槽 0x07f1f068 = 1，排他槽 0x07f1f060 = 7)
    mu.mem_write(0x07f1f060, struct.pack('<I', 7))
    mu.mem_write(0x07f1f068, struct.pack('<I', 1))

    # 1. 验证 hdr_menu_012a_avail（is_disabled 语义：0=亮起可点开，1=置灰禁用）：
    #    单拍(0)/连拍(1)/单张阶段曝光(7) 均返回 1（置灰），仅连续阶段曝光(8) 返回 0（可点开）
    avail_fn = syms['hdr_menu_012a_avail']
    for dm, exp_disabled in ((0, 1), (1, 1), (7, 1), (8, 0), (0, 1)):
        mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
        mu.reg_write(UC_ARM64_REG_X30, sentinel)
        mu.reg_write(UC_ARM64_REG_X0, dm)
        mu.reg_write(UC_ARM64_REG_X1, 0x1111)
        mu.reg_write(UC_ARM64_REG_X2, 0x2222)
        mu.emu_start(syms['hdr_drive_mode_hook'], 0x0354af04)
        assert mu.reg_read(UC_ARM64_REG_X0) == dm
        assert mu.reg_read(UC_ARM64_REG_X1) == 0x1111
        assert mu.reg_read(UC_ARM64_REG_X2) == 0x2222
        assert struct.unpack('<I', mu.mem_read(state_va + 0, 4))[0] == dm

        mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
        mu.reg_write(UC_ARM64_REG_X30, sentinel)
        mu.emu_start(avail_fn, sentinel)
        assert mu.reg_read(UC_ARM64_REG_X0) == exp_disabled

    # 切回连续阶段曝光(8) 继续后续测试
    mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
    mu.reg_write(UC_ARM64_REG_X30, sentinel)
    mu.reg_write(UC_ARM64_REG_X0, 8)
    mu.emu_start(syms['hdr_drive_mode_hook'], 0x0354af04)

    # 2. 执行 hdr_bracket_mode_hook(w0=8, w2=23 [1.0EV 3张], w5=0 [0->- ->+])
    mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
    mu.reg_write(UC_ARM64_REG_X30, sentinel)
    mu.reg_write(UC_ARM64_REG_X0, 8)
    mu.reg_write(UC_ARM64_REG_X2, 23)
    mu.reg_write(UC_ARM64_REG_X5, 0)
    mu.reg_write(UC_ARM64_REG_X7, 0x7777)
    mu.emu_start(syms['hdr_bracket_mode_hook'], 0x0354b148)
    assert mu.reg_read(UC_ARM64_REG_X7) == 0x7777
    cur_drive, cur_brk, cur_ev, cur_shots, cur_ord = struct.unpack('<5I', mu.mem_read(state_va, 20))
    assert (cur_drive, cur_brk, cur_ev, cur_shots, cur_ord) == (8, 0, 3, 3, 0)

    # 3. 模拟进入全屏模态页 (ui_state @ offset 36 = 1, is_foreground @ offset 68 = 1)
    # 偏移：9 个 uint32 前置字段 (cur_* 5个 + collected_* 3个 + write_busy 1个) = 36 字节
    ui_state_va = state_va + 36
    req_cancel_va = state_va + 64
    is_fg_va = state_va + 68
    swallowed_va = state_va + 72
    ev_va = 0x20002000

    # 3a. 模态页按 MENU 面板键 (0x04000002, state=1) -> 切后台 (ui_state=2, is_fg=0) 且吞掉（返回到 sentinel 而非 0x01800da8）
    mu.mem_write(ui_state_va, struct.pack('<I', 1))
    mu.mem_write(is_fg_va, struct.pack('<I', 1))
    mu.mem_write(ev_va, struct.pack('<III', 0x04000002, 0, 1))
    mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
    mu.reg_write(UC_ARM64_REG_X30, sentinel)
    mu.reg_write(UC_ARM64_REG_X0, 1)
    mu.reg_write(UC_ARM64_REG_X1, ev_va)
    mu.emu_start(syms['hdr_key_event_hook'], sentinel)
    assert struct.unpack('<I', mu.mem_read(ui_state_va, 4))[0] == 2  # R5_HDR_UI_BACKGROUND
    assert struct.unpack('<I', mu.mem_read(is_fg_va, 4))[0] == 0
    assert struct.unpack('<I', mu.mem_read(swallowed_va, 4))[0] == 0x04000002

    # 3b. 配对松开 MENU 键 (state=0) -> 同样吞掉并清空 swallowed_key
    mu.mem_write(ev_va, struct.pack('<III', 0x04000002, 0, 0))
    mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
    mu.reg_write(UC_ARM64_REG_X30, sentinel)
    mu.reg_write(UC_ARM64_REG_X1, ev_va)
    mu.emu_start(syms['hdr_key_event_hook'], sentinel)
    assert struct.unpack('<I', mu.mem_read(swallowed_va, 4))[0] == 0

    # 3c. 模态页按 DELETE (0x04000014, state=1) -> 置 req_cancel=1 并吞掉
    mu.mem_write(ui_state_va, struct.pack('<I', 1))
    mu.mem_write(req_cancel_va, struct.pack('<I', 0))
    mu.mem_write(ev_va, struct.pack('<III', 0x04000014, 0, 1))
    mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
    mu.reg_write(UC_ARM64_REG_X30, sentinel)
    mu.reg_write(UC_ARM64_REG_X1, ev_va)
    mu.emu_start(syms['hdr_key_event_hook'], sentinel)
    assert struct.unpack('<I', mu.mem_read(req_cancel_va, 4))[0] == 1

    # 3d. 模态页半按快门 S1 (0x07000001, state=1) -> 立刻切后台 AND 透传至 ap_native_key_cb_cont (0x01800da8)！
    mu.mem_write(ui_state_va, struct.pack('<I', 1))
    mu.mem_write(is_fg_va, struct.pack('<I', 1))
    mu.mem_write(ev_va, struct.pack('<III', 0x07000001, 0, 1))
    mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
    mu.reg_write(UC_ARM64_REG_X30, sentinel)
    mu.reg_write(UC_ARM64_REG_X0, 1)
    mu.reg_write(UC_ARM64_REG_X1, ev_va)
    mu.emu_start(syms['hdr_key_event_hook'], 0x01800da8)
    assert struct.unpack('<I', mu.mem_read(ui_state_va, 4))[0] == 2  # 切入后台
    assert struct.unpack('<I', mu.mem_read(is_fg_va, 4))[0] == 0
    assert mu.reg_read(UC_ARM64_REG_X1) == ev_va  # 透传参数原封不动


def test_unicorn_hdr_ui_portrait_and_landscape_layout(patched_bundle):
    """验证横屏(640x480)与竖屏(dir=1/2, 480x640)下全屏模态卡片、后台胶囊、待命角标及提示框全部精准居中且永不越界。"""
    mu, sentinel = _make_uc(patched_bundle['ap_hdr'])
    syms = patched_bundle['hdr_rec']['symbols']
    state_va = syms['g_r5_hdr_state']
    hook_va = syms['hdr_ui_frame_hook']

    # 配置连续阶段曝光(8) + 自动 HDR 合成=开自然(1) + OSD 图层已初始化
    mu.mem_write(0x07f1f068, struct.pack('<I', 1))
    mu.mem_write(state_va + 0, struct.pack('<I', 8))      # cur_drive_mode = 8
    mu.mem_write(state_va + 4, struct.pack('<I', 0))      # cur_bracket_mode = 0
    mu.mem_write(state_va + 44, struct.pack('<I', 45))    # ui_percent = 45
    mu.mem_write(state_va + 52, struct.pack('<I', 1))     # ui_active_mode = NATURAL
    mu.mem_write(state_va + 56, struct.pack('<I', 30))    # ui_toast_ticks = 30
    mu.mem_write(state_va + 76, struct.pack('<I', 1))     # osd_init_state = 1
    mu.mem_write(state_va + 96, struct.pack('<I', 0xffffffff))  # osd_last_sig

    def _f32(reg_val: int) -> float:
        return struct.unpack('<f', struct.pack('<I', reg_val & 0xffffffff))[0]

    rec = {'wgt_sizes': [], 'rects': {}, 'modes': []}

    def _on_plt(uc, addr, _size, _user_data):
        if addr == 0x016db610:  # ap_plt_widget_set_size(wgt, w, h)
            rec['wgt_sizes'].append((_f32(uc.reg_read(UC_ARM64_REG_S0)), _f32(uc.reg_read(UC_ARM64_REG_S1))))
        elif addr == 0x016da8d0:  # ap_plt_vec2_init(vec2*, x, y)
            ptr = uc.reg_read(UC_ARM64_REG_X0)
            uc.mem_write(ptr, struct.pack('<ff', _f32(uc.reg_read(UC_ARM64_REG_S0)), _f32(uc.reg_read(UC_ARM64_REG_S1))))
        elif addr == 0x016da960:  # ap_plt_set_rect_pos(spr, idx, const vec2*)
            idx = uc.reg_read(UC_ARM64_REG_X1) & 0xffff
            ptr = uc.reg_read(UC_ARM64_REG_X2)
            x, y = struct.unpack('<ff', uc.mem_read(ptr, 8))
            rec['rects'].setdefault(idx, {})['pos'] = (x, y)
        elif addr == 0x016dbce0:  # ap_plt_set_rect_size(spr, idx, w, h)
            idx = uc.reg_read(UC_ARM64_REG_X1) & 0xffff
            w, h = _f32(uc.reg_read(UC_ARM64_REG_S0)), _f32(uc.reg_read(UC_ARM64_REG_S1))
            rec['rects'].setdefault(idx, {})['size'] = (w, h)
        elif addr == 0x016dac20:  # ap_plt_widget_set_mode(wgt, mode)
            rec['modes'].append(uc.reg_read(UC_ARM64_REG_X1) & 0xffffffff)

    mu.hook_add(UC_HOOK_CODE, _on_plt, begin=0x016da000, end=0x016dc000)

    def render(ui_state: int, direction: int):
        rec['wgt_sizes'].clear()
        rec['rects'].clear()
        rec['modes'].clear()
        mu.mem_write(state_va + 36, struct.pack('<I', ui_state))
        mu.mem_write(state_va + 56, struct.pack('<I', 30))
        mu.mem_write(0x08014ed8, struct.pack('<I', direction))
        mu.reg_write(UC_ARM64_REG_SP, 0x1000f000)
        mu.reg_write(UC_ARM64_REG_X30, sentinel)
        mu.reg_write(UC_ARM64_REG_X0, 0x20007000)
        mu.emu_start(hook_va, sentinel)
        return [
            (r['pos'][0], r['pos'][1], r['size'][0], r['size'][1])
            for idx, r in sorted(rec['rects'].items())
            if 'pos' in r and 'size' in r and r['size'][0] > 0.0 and r['size'][1] > 0.0
        ]

    for direction, (exp_w, exp_h) in ((0, (640.0, 480.0)), (1, (480.0, 640.0)), (2, (480.0, 640.0))):
        # 逐一校验 5 种 UI 态：MODAL(1), BACKGROUND(2), DONE_TOAST(3), ERR_TOAST(4), ARMED_IDLE(0)
        for ui_state in (1, 2, 3, 4, 0):
            rects = render(ui_state, direction)
            assert rec['wgt_sizes'] == [(exp_w, exp_h)]
            assert rec['modes'] == [2]  # 必须保持触控穿透模式 2
            assert len(rects) > 0
            for x, y, w, h in rects:
                assert x >= 0.0 and y >= 0.0, f'dir={direction} st={ui_state} 越出左上边界: {(x, y, w, h)}'
                assert x + w <= exp_w + 1e-3, f'dir={direction} st={ui_state} 越出右边界 {exp_w}: {(x, y, w, h)}'
                assert y + h <= exp_h + 1e-3, f'dir={direction} st={ui_state} 越出下边界 {exp_h}: {(x, y, w, h)}'
            if ui_state == 1:
                # 第 0 个矩形必须是完整覆盖当前方向画布的全屏遮罩
                assert rects[0] == (0.0, 0.0, exp_w, exp_h)
                # 第 2 个矩形（卡片主体）必须严格水平、垂直居中
                cx, cy, cw, ch = rects[2]
                assert abs((cx + cw * 0.5) - exp_w * 0.5) < 1e-3
                assert abs((cy + ch * 0.5) - exp_h * 0.5) < 1e-3

    # 验证同一 UI 态下仅旋转屏幕方向 (dir=0 -> dir=1) 立即触发重绘（sig 包含 portrait 位）
    render(1, 0)
    assert rec['wgt_sizes'] == [(640.0, 480.0)]
    render(1, 0)
    assert rec['wgt_sizes'] == []  # 签名未变，零重绘开销
    render(1, 1)
    assert rec['wgt_sizes'] == [(480.0, 640.0)]  # 方向切竖屏，立即重绘
