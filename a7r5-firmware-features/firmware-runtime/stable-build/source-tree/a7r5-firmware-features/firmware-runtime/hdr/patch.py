"""Sony ILCE-7RM5 (4.00) 连续阶段曝光「自动 HDR 合成」AP 自包含装配与逐字节可逆审计。

设计原则：
1. 零 CP 修改：保持 CP 100% 原样，零快门/对焦/取景风险；
2. 零 ext2 新增文件：整套滚动行金字塔 HDR 核心 + 纯 C 流式 JPEG 编解码器 + 相机桥接层 +
   全屏/角落 OSD 交互状态机全部静态编译进 appFw.so 独立 PT_LOAD 段（AP_RX=0x08f40000, AP_RW=0x08f80000）；
3. 仅新增「阶段曝光设置」菜单第 4 项（激活休眠槽 mkey=0x012a, apid=0x05ee，置于第 4 位）；
4. 链式挂接 AP_TEXT_HOOK_VA (0x01885b38)，与波形图 V2 (wfm2_text_hook) 无缝共存。
"""
import hashlib
import io
from pathlib import Path
import shutil
import struct
import subprocess
import sys

from elftools.elf.elffile import ELFFile

HERE = Path(__file__).resolve().parent
AP_DIR = HERE / 'ap'
SRC_DIR = HERE / 'src'
INC_DIR = HERE / 'include'
WFM_DIR = HERE.parent / 'waveform'

if str(WFM_DIR) not in sys.path:
    sys.path.insert(0, str(WFM_DIR))
import wfm2_ap_link as strict_ap_link

STOCK_AP = '41bd8f4cda1f44c7038912837737e1ce6a650065f2108061ada30e5c7f9ce7c7'

# 独立虚拟地址区间（与 unified-look / aspect 4.31 / waveform 0x08f20000..0x08f40000 零冲突）
AP_RX = 0x08f40000
AP_RX_CAPACITY = 0x00040000  # 256 KiB（容纳全部 AP Hook + HDR 引擎 + 流式 JPEG）
AP_RW = 0x08f80000
AP_RW_CAPACITY = 0x00010000  # 64 KiB BSS
AP_PAGE_ALIGN = 0x10000

# 链式文本钩子位点（与 waveform/patch.py 共享链式协议）
AP_TEXT_HOOK_VA = 0x01885b38
AP_TEXT_HOOK_STOCK_PREIMAGE = '6e56f997'
AP_TEXT_NATIVE_SET_STRING = 0x016db4f0

# 阶段曝光设置第 4 项（mkey=0x012a, apid=0x05ee）参数校验器与动态可用性回调槽位
AP_VAL_05EE_FILE_OFF = 0x0554fed8
AP_VAL_05EE_VA = 0x0555fed8
AP_VAL_05EE_STOCK_TARGET = 0x02905250

AP_AVAIL_012A_FILE_OFF = 0x0587a0f8
AP_AVAIL_012A_VA = 0x0588a0f8
AP_AVAIL_012A_STOCK_TARGET = 0x01c3563c

AP_GET_05EE_FILE_OFF = 0x0587a0c8
AP_GET_05EE_VA = 0x0588a0c8
AP_GET_05EE_STOCK_TARGET = 0x01c3578c

# 自定义字符串 ID 区间（必须在原厂 appFw.so 中 0 次出现）
CUSTOM_STRIDS = tuple(range(0x02fe7700, 0x02fe7708))

AP_SOURCES = (
    AP_DIR / 'r5_hdr_ap_hooks.S',
    AP_DIR / 'r5_hdr_ap.c',
    AP_DIR / 'r5_hdr_ap_worker.c',
    SRC_DIR / 'r5_hdr_align.c',
    SRC_DIR / 'r5_hdr_pyramid.c',
    SRC_DIR / 'r5_hdr_sjpeg.c',
)

AP_HEADERS = (
    AP_DIR / 'r5_hdr_ap_protocol.h',
    AP_DIR / 'r5_hdr_ap_libc_shim.h',
    INC_DIR / 'r5_hdr.h',
    INC_DIR / 'r5_hdr_sjpeg.h',
)

# 全部经原厂 4.00 appFw.so .plt / .text / .bss 实证绑定的符号地址
NATIVE_AP = {
    # 基础 libc / pthread / dl PLT
    'ap_plt_malloc': 0x016d9890,
    'ap_plt_calloc': 0x016db790,
    'ap_plt_free': 0x016dbe20,
    'ap_plt_memcpy': 0x016d9770,
    'ap_plt_memmove': 0x016d9380,
    'ap_plt_memset': 0x016d95f0,
    # 供 clang 对大结构体赋值/清零自动生成的隐式调用直接落到原厂 PLT
    'memcpy': 0x016d9770,
    'memmove': 0x016d9380,
    'memset': 0x016d95f0,
    'ap_plt_strlen': 0x016dad60,
    'ap_plt_snprintf': 0x016da2d0,
    'ap_plt_usleep': 0x016daf60,
    'ap_plt_dlsym': 0x016dac90,
    'ap_plt_pthread_mutex_init': 0x016d9cb0,
    'ap_plt_pthread_mutex_lock': 0x016dc820,
    'ap_plt_pthread_mutex_unlock': 0x016dc620,
    # libInfraFsys.so PLT
    'ap_plt_fsys_open': 0x016da830,
    'ap_plt_fsys_read': 0x016da0b0,
    'ap_plt_fsys_write': 0x016d9f00,
    'ap_plt_fsys_close': 0x016dc070,
    'ap_plt_fsys_remove': 0x016d9de0,
    'ap_plt_fsys_rename': 0x016dbec0,
    'ap_plt_fsys_find_first': 0x016d99d0,
    'ap_plt_fsys_find_next': 0x016dbb40,
    # libmpr.so PLT
    'ap_plt_mpr_record_still': 0x016da6b0,
    'ap_plt_mpr_get_rec_dir': 0x016d9530,
    'ap_plt_mpr_get_rec_status': 0x016d9fd0,
    'ap_plt_mpr_flush_db': 0x016d99e0,
    # UXEngine / Widget / Sprite / TextSprite PLT
    'ap_plt_text_set_cstr': 0x016d9370,
    'ap_plt_ux_wgtsys': 0x016db890,
    'ap_plt_core_id_gen': 0x016daa40,
    'ap_plt_wgtsys_create_layer': 0x016d9e50,
    'ap_plt_wgtsys_notify_draw': 0x016db660,
    'ap_plt_widget_ctor': 0x016dbca0,
    'ap_plt_widget_set_size': 0x016db610,
    'ap_plt_widget_set_pos': 0x016db870,
    'ap_plt_widget_set_mode': 0x016dac20,
    'ap_plt_sprite_ctor': 0x016d9820,
    'ap_plt_init_sprite': 0x016da6e0,
    'ap_plt_vec2_init': 0x016da8d0,
    'ap_plt_set_rect_pos': 0x016da960,
    'ap_plt_set_rect_size': 0x016dbce0,
    'ap_plt_ccolor_init': 0x016da300,
    'ap_plt_set_rect_color': 0x016da040,
    # 原厂硬件 HEIF RPC 入口（appFw.so 实证）
    'ap_native_mc_decode_heif_open': 0x035267a0,
    'ap_native_mc_decode_heif_decode_frame': 0x03526864,
    'ap_native_mc_still_enc_open': 0x03526f7c,
    'ap_native_mc_still_enc_encode_frame': 0x03526c80,
    # 原厂函数跳回续行地址
    'ap_native_excl_map_ctor': 0x0249c5cc,
    'ap_native_set_drive_mode_cont': 0x0354af04,
    'ap_native_set_bracket_mode_cont': 0x0354b148,
    'ap_native_key_cb_cont': 0x01800da8,
    # 原厂全局状态（apid=0x05ee 用户/NVRAM 持久化槽 0x07f1f068、系统语言 0x07f22318、屏幕方向 0x08014ed8）
    'hdr_native_05ee_val': 0x07f1f068,
    'hdr_native_lang_val': 0x07f22318,
    'hdr_native_direction_val': 0x08014ed8,
}

AP_REQUIRED_SYMBOLS = (
    'hdr_excl_05ee_init_hook',
    'hdr_val_05ee',
    'hdr_get_05ee',
    'hdr_menu_012a_avail',
    'hdr_text_hook',
    'hdr_drive_mode_hook',
    'hdr_bracket_mode_hook',
    'hdr_record_still_hook',
    'hdr_ui_frame_hook',
    'hdr_key_event_hook',
    'g_r5_hdr_state',
)

# desc_012a (VA 0x0588a050, file 0x0587a050) 激活补丁（完整对齐同组激活项 desc_012c 模式转盘允许表）
_DESC_012A_MODE_BEFORE = '0100010000000000000000000100000000000100000000000000010000000000000000000000000000000000'
_DESC_012C_MODE_AFTER  = '0100010001000100010001000100010001000100010001000100010001000100010000000100010001000100'
_ROW_012C_MODE_AFTER   = '01000100010001000100010001000100010001000100010001000100010000000100010001000100'
_ROW_012A_EVEN_BEFORE  = '00000000000000000000000000000100000000000000000000000000000000000000000000000000'
_ROW_012A_ODD_BEFORE   = '00000000000000000100000000000000000000000000010000000000000000000000000000000000'

AP_MENU_DESC_PATCHES = (
    (0x0587a070, 'd4000000', 'ed020000', 'desc_012a_scr_2ed'),
    (0x0587a078, _DESC_012A_MODE_BEFORE, _DESC_012C_MODE_AFTER, 'desc_012a_mode_table'),
    (0x0587a0a4, '07000000', '04000000', 'desc_012a_row_count_4'),
    (0x0587a0e0, '00', '01', 'desc_012a_direct_set'),
)

# rows[0..3] (VA 0x03fa5c00, stride 0x80): 4 档选项 0=关, 1=开(自然), 2=开(增强), 3=开(防重影)
# 同时清理 row[0]/row[2] 残留子菜单回调 (+0x3c/+0x6c..+0x73/+0x78..+0x7f) 与 row[0..3] 旧标志/旧图标 (+0x1c..+0x27)，
# 完整对齐至同组干净项 rows_012c。
AP_MENU_ROW_PATCHES = (
    # row 0: 关 (val=0)
    (0x03fa5c08, '18a30002', '0077fe02', 'row0_012a_strid'),
    (0x03fa5c14, 'ffffffff', '0477fe02', 'row0_012a_help'),
    (0x03fa5c1c, '01000100ffffffffffffffff', '01000000ffffffffffffffff', 'row0_012a_flags_icons'),
    (0x03fa5c3c, '1b490000', '854c0000', 'row0_012a_action_clear'),
    (0x03fa5c44, _ROW_012A_EVEN_BEFORE, _ROW_012C_MODE_AFTER, 'row0_012a_mode_table'),
    (0x03fa5c6c, '1d001d0013005500', '3600360029005500', 'row0_012a_subcb_clear'),
    (0x03fa5c74, 'b503', '8610', 'row0_012a_dis_clear'),
    (0x03fa5c78, '1e00000041000000', '4f00000000000000', 'row0_012a_subcnt_clear'),
    # row 1: 开（自然）(val=1)
    (0x03fa5c88, '18a30002', '0177fe02', 'row1_012a_strid'),
    (0x03fa5c94, 'ffffffff', '0577fe02', 'row1_012a_help'),
    (0x03fa5c9c, '010001002b4200022c420002', '01000000ffffffffffffffff', 'row1_012a_flags_icons'),
    (0x03fa5cb4, '00000000', '01000000', 'row1_012a_val'),
    (0x03fa5cc4, _ROW_012A_ODD_BEFORE, _ROW_012C_MODE_AFTER, 'row1_012a_mode_table'),
    (0x03fa5cf4, 'b503', '8610', 'row1_012a_dis_clear'),
    # row 2: 开（增强）(val=2)
    (0x03fa5d08, '1fa30002', '0277fe02', 'row2_012a_strid'),
    (0x03fa5d14, 'ffffffff', '0677fe02', 'row2_012a_help'),
    (0x03fa5d1c, '01000100ffffffffffffffff', '01000000ffffffffffffffff', 'row2_012a_flags_icons'),
    (0x03fa5d34, '03000000', '02000000', 'row2_012a_val'),
    (0x03fa5d3c, '1c490000', '854c0000', 'row2_012a_action_clear'),
    (0x03fa5d44, _ROW_012A_EVEN_BEFORE, _ROW_012C_MODE_AFTER, 'row2_012a_mode_table'),
    (0x03fa5d6c, '1e001e0014005500', '3600360029005500', 'row2_012a_subcb_clear'),
    (0x03fa5d74, 'b603', '8610', 'row2_012a_dis_clear'),
    (0x03fa5d78, '1f00000041000000', '4f00000000000000', 'row2_012a_subcnt_clear'),
    # row 3: 开（防重影）(val=3)
    (0x03fa5d88, '1fa30002', '0377fe02', 'row3_012a_strid'),
    (0x03fa5d94, 'ffffffff', '0777fe02', 'row3_012a_help'),
    (0x03fa5d9c, '010001003342000234420002', '01000000ffffffffffffffff', 'row3_012a_flags_icons'),
    (0x03fa5dc4, _ROW_012A_ODD_BEFORE, _ROW_012C_MODE_AFTER, 'row3_012a_mode_table'),
    (0x03fa5df4, 'b603', '8610', 'row3_012a_dis_clear'),
)

# Group 0x05「阶段曝光设置」菜单顺序旋转：
# 原厂 [0..3] = [0x012a(休眠), 0x012b(自拍), 0x012c(顺序), 0x012d(对焦包围)]
# 目标 [0..3] = [0x012b(第1项), 0x012c(第2项), 0x012d(第3项), 0x012a(第4项：自动HDR合成)]
AP_GROUP05_MKEY_PATCHES = (
    (0x058636b8, struct.pack('<Q', 0x012a).hex(), struct.pack('<Q', 0x012b).hex(), 'grp05_slot0_mkey'),
    (0x058636c8, struct.pack('<Q', 0x012b).hex(), struct.pack('<Q', 0x012c).hex(), 'grp05_slot1_mkey'),
    (0x058636d8, struct.pack('<Q', 0x012c).hex(), struct.pack('<Q', 0x012d).hex(), 'grp05_slot2_mkey'),
    (0x058636e8, struct.pack('<Q', 0x012d).hex(), struct.pack('<Q', 0x012a).hex(), 'grp05_slot3_mkey'),
)

AP_GROUP05_PTR_PATCHES = (
    (0x058636c0, 0x058736c0, 0x0588a050, 0x05898ed0, 'grp05_slot0_desc_ptr'),
    (0x058636d0, 0x058736d0, 0x05898ed0, 0x05885b88, 'grp05_slot1_desc_ptr'),
    (0x058636e0, 0x058736e0, 0x05885b88, 0x0585fa38, 'grp05_slot2_desc_ptr'),
    (0x058636f0, 0x058736f0, 0x0585fa38, 0x0588a050, 'grp05_slot3_desc_ptr'),
)

# 6 处代码流钩子（外加链式 AP_TEXT_HOOK_VA=0x01885b38）
AP_HOOKS = (
    (0x0170eb68, 'hdr_excl_05ee_init_hook', True, '99363694', 'excl_05ee_map_ctor'),
    (0x0354af00, 'hdr_drive_mode_hook', False, 'fd7bbea9', 'set_drive_mode_i'),
    (0x0354b144, 'hdr_bracket_mode_hook', False, 'fd7bb9a9', 'set_bracket_mode_i'),
    (0x03591fc4, 'hdr_record_still_hook', True, 'bb218597', 'mpr_RecordStill'),
    (0x01800f84, 'hdr_ui_frame_hook', True, 'b769fb97', 'notifyDrawEv'),
    (0x01800da4, 'hdr_key_event_hook', False, 'fd7bbba9', 'ui_key_callback'),
)


def _align(value, step):
    return (value + step - 1) & ~(step - 1)


def _find_compiler():
    llvm = Path('/opt/homebrew/opt/llvm/bin/clang')
    if llvm.is_file():
        return str(llvm)
    compiler = shutil.which('clang')
    if compiler is None:
        raise ValueError('自动 HDR 构建需要 clang')
    return compiler


def aarch64_branch(address, target, link=False):
    delta = target - address
    if delta & 3 or not -(1 << 27) <= delta < (1 << 27):
        raise ValueError(f'自动 HDR AP 分支超出 AArch64 直接跳转范围：{address:#x} -> {target:#x}')
    opcode = 0x94000000 if link else 0x14000000
    return struct.pack('<I', opcode | ((delta >> 2) & 0x03ffffff))


def decode_aarch64_bl(address, raw_word):
    if len(raw_word) != 4:
        raise ValueError(f'自动 HDR AP BL 指令长度非法：{address:#x}')
    word = struct.unpack('<I', raw_word)[0]
    if (word & 0xfc000000) != 0x94000000:
        raise ValueError(f'自动 HDR AP 目标位点不是合法 AArch64 BL：{address:#x} ({raw_word.hex()})')
    imm26 = word & 0x03ffffff
    if imm26 & (1 << 25):
        imm26 -= 1 << 26
    return address + (imm26 << 2)


def _find_rela_offset(elf, target_va, expected_addend):
    rela = elf.get_section_by_name('.rela.dyn')
    if rela is None or int(rela['sh_entsize']) != 24:
        raise ValueError('自动 HDR AP 缺少有效 .rela.dyn 节')
    raw_rela = rela.data()
    base_off = int(rela['sh_offset'])
    for off in range(0, len(raw_rela), 24):
        r_offset, r_info, r_addend = struct.unpack_from('<QQq', raw_rela, off)
        if r_offset == target_va:
            if r_info != 1027 or r_addend != expected_addend:
                raise ValueError(
                    f'自动 HDR AP .rela.dyn 前像不符：{target_va:#x} info={r_info} addend={r_addend:#x}'
                )
            return base_off + off + 16
    raise ValueError(f'自动 HDR AP .rela.dyn 未找到目标重定位：{target_va:#x}')


def _source_fingerprints():
    files = [Path(__file__), *AP_HEADERS, *AP_SOURCES]
    return {
        path.relative_to(HERE).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
        for path in files
    }


def compile_ap(output, code_address, rw_address=AP_RW, *, prev_set_string=AP_TEXT_NATIVE_SET_STRING):
    compiler = _find_compiler()
    output = Path(output)
    output.mkdir(parents=True, exist_ok=True)
    objects, commands = [], []
    # 严格位置无关 AArch64 重定位白名单（与 wfm2_ap_link 一致）
    allowed_relocs = {275, 277, 278, 280, 282, 283, 284, 285, 286, 299}

    for src in AP_SOURCES:
        obj = output / (src.name + '.o')
        cmd = [
            compiler,
            '--target=aarch64-none-elf',
            '-O3',
            '-mcpu=cortex-a35',
            '-std=c11',
            '-DR5_HDR_CAMERA_AP=1',
            '-fPIC',
            '-ffreestanding',
            '-fno-builtin',
            '-fno-stack-protector',
            '-fno-unwind-tables',
            '-fno-asynchronous-unwind-tables',
            '-fno-jump-tables',
            '-mno-outline-atomics',
            '-ffunction-sections',
            '-fdata-sections',
            '-Wall',
            '-Wextra',
            '-Werror',
            '-I', str(INC_DIR),
            '-I', str(AP_DIR),
            '-c', str(src),
            '-o', str(obj),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode:
            raise ValueError(f'自动 HDR AP 编译失败 ({src.name})：\n' + res.stderr.strip())
        with obj.open('rb') as stream:
            obj_elf = ELFFile(stream)
            for sec in obj_elf.iter_sections():
                if sec['sh_type'] != 'SHT_RELA':
                    continue
                syms = obj_elf.get_section(sec['sh_link'])
                for rel in sec.iter_relocations():
                    kind = int(rel['r_info_type'])
                    if kind not in allowed_relocs:
                        sym_name = syms.get_symbol(rel['r_info_sym']).name
                        raise ValueError(f'自动 HDR AP 含非位置无关重定位：{kind} ({sym_name} in {src.name})')
        commands.append(cmd)
        objects.append(obj)

    bindings = {**NATIVE_AP, 'hdr_prev_set_string': prev_set_string}
    prefix_len = code_address - AP_RX
    rxdata, rwdata, bss_bytes, all_syms, _relocs, _layout = strict_ap_link.link(
        objects, rx=AP_RX, rw=rw_address, rx_prefix=bytes(prefix_len), externals=bindings
    )
    if rwdata:
        raise ValueError(f'自动 HDR AP 不允许包含已初始化可写数据节 ({len(rwdata)} bytes)')
    if bss_bytes == 0 or bss_bytes > AP_RW_CAPACITY:
        raise ValueError(f'自动 HDR AP BSS 大小异常：{bss_bytes}')
    if len(rxdata) > AP_RX_CAPACITY:
        raise ValueError(f'自动 HDR AP 代码超出 {AP_RX_CAPACITY // 1024} KiB RX 段预算：{len(rxdata)}')
    symbols = {k: v for k, v in all_syms.items() if k not in bindings}
    missing = [name for name in AP_REQUIRED_SYMBOLS if name not in symbols]
    if missing:
        raise ValueError('自动 HDR AP 缺少必要导出符号：' + ', '.join(missing))
    return rxdata[prefix_len:], bss_bytes, symbols, commands


def patch_ap(current, stock, assembly):
    if hashlib.sha256(stock).hexdigest() != STOCK_AP:
        raise ValueError('自动 HDR AP 需要精确 Sony 4.00 原厂 appFw.so')
    # 校验自定义 string_id 在原厂镜像中零碰撞
    for sid in CUSTOM_STRIDS:
        if stock.count(struct.pack('<I', sid)) != 0:
            raise ValueError(f'自动 HDR 自定义 string_id 碰撞：{sid:#x}')

    fingerprints = _source_fingerprints()
    original = ELFFile(io.BytesIO(stock))
    elf = ELFFile(io.BytesIO(current))
    segments = [dict(seg.header) for seg in elf.iter_segments()]
    orig_segs = [dict(seg.header) for seg in original.iter_segments()]
    seg0_ok = (
        len(segments) >= 6
        and segments[0]['p_type'] == 'PT_LOAD'
        and segments[0]['p_flags'] == orig_segs[0]['p_flags']
        and segments[0]['p_offset'] == orig_segs[0]['p_offset'] == 0
        and segments[0]['p_vaddr'] == orig_segs[0]['p_vaddr'] == 0
        and segments[0]['p_filesz'] == segments[0]['p_memsz']
        and orig_segs[0]['p_filesz'] <= segments[0]['p_filesz'] <= 0x5010000
    )
    if elf['e_phentsize'] != 56 or elf['e_type'] != 'ET_DYN' or not seg0_ok or segments[1:6] != orig_segs[1:6]:
        raise ValueError('自动 HDR AP 原厂 ELF 段头布局不匹配')
    for seg in segments:
        if (seg['p_type'] == 'PT_LOAD'
                and seg['p_vaddr'] < AP_RW + AP_RW_CAPACITY
                and AP_RX < seg['p_vaddr'] + seg['p_memsz']):
            raise ValueError('自动 HDR AP 段地址 0x8f40000..0x8f90000 已被占用')

    # 1. 核验链式 text_hook 前像（兼容原厂或已叠加波形图 wfm2_text_hook）
    if stock[AP_TEXT_HOOK_VA:AP_TEXT_HOOK_VA + 4] != bytes.fromhex(AP_TEXT_HOOK_STOCK_PREIMAGE):
        raise ValueError(f'自动 HDR AP 原厂 text_hook 前像不符：{AP_TEXT_HOOK_VA:#x}')
    text_before = bytes(current[AP_TEXT_HOOK_VA:AP_TEXT_HOOK_VA + 4])
    prev_target = decode_aarch64_bl(AP_TEXT_HOOK_VA, text_before)
    in_exec_load = any(
        seg['p_type'] == 'PT_LOAD'
        and (seg['p_flags'] & 1)
        and seg['p_vaddr'] <= prev_target < seg['p_vaddr'] + seg['p_filesz']
        for seg in segments
    )
    if prev_target != AP_TEXT_NATIVE_SET_STRING:
        if not in_exec_load or (prev_target & 3) or not -(1 << 27) <= prev_target - AP_RX < (1 << 27):
            raise ValueError(f'自动 HDR AP text_hook 上游目标越界或不在可执行段：{prev_target:#x}')

    # 2. 核验菜单描述符、4 档选项行与 Group 0x05 排序前像
    for file_off, before_hex, _after_hex, label in (*AP_MENU_DESC_PATCHES, *AP_MENU_ROW_PATCHES, *AP_GROUP05_MKEY_PATCHES):
        b = bytes.fromhex(before_hex)
        if current[file_off:file_off + len(b)] != b:
            raise ValueError(f'自动 HDR AP 菜单前像不符：{label} @ {file_off:#x}')

    # 3. 核验 AP_VAL_05EE、AP_AVAIL_012A 与 Group 0x05 指针及其 .rela.dyn
    val_before = struct.pack('<Q', AP_VAL_05EE_STOCK_TARGET)
    if current[AP_VAL_05EE_FILE_OFF:AP_VAL_05EE_FILE_OFF + 8] != val_before:
        raise ValueError(f'自动 HDR AP 0x05ee 校验器指针前像不符：{AP_VAL_05EE_FILE_OFF:#x}')
    val_rela_off = _find_rela_offset(elf, AP_VAL_05EE_VA, AP_VAL_05EE_STOCK_TARGET)
    if current[val_rela_off:val_rela_off + 8] != struct.pack('<q', AP_VAL_05EE_STOCK_TARGET):
        raise ValueError(f'自动 HDR AP 0x05ee .rela.dyn 字节不符：{val_rela_off:#x}')

    avail_before = struct.pack('<Q', AP_AVAIL_012A_STOCK_TARGET)
    if current[AP_AVAIL_012A_FILE_OFF:AP_AVAIL_012A_FILE_OFF + 8] != avail_before:
        raise ValueError(f'自动 HDR AP 0x012a 可用性回调前像不符：{AP_AVAIL_012A_FILE_OFF:#x}')
    avail_rela_off = _find_rela_offset(elf, AP_AVAIL_012A_VA, AP_AVAIL_012A_STOCK_TARGET)
    if current[avail_rela_off:avail_rela_off + 8] != struct.pack('<q', AP_AVAIL_012A_STOCK_TARGET):
        raise ValueError(f'自动 HDR AP 0x012a 可用性 .rela.dyn 字节不符：{avail_rela_off:#x}')

    get_before = struct.pack('<Q', AP_GET_05EE_STOCK_TARGET)
    if current[AP_GET_05EE_FILE_OFF:AP_GET_05EE_FILE_OFF + 8] != get_before:
        raise ValueError(f'自动 HDR AP 0x012a 读取回调前像不符：{AP_GET_05EE_FILE_OFF:#x}')
    get_rela_off = _find_rela_offset(elf, AP_GET_05EE_VA, AP_GET_05EE_STOCK_TARGET)
    if current[get_rela_off:get_rela_off + 8] != struct.pack('<q', AP_GET_05EE_STOCK_TARGET):
        raise ValueError(f'自动 HDR AP 0x012a 读取回调 .rela.dyn 字节不符：{get_rela_off:#x}')

    grp_ptr_changes = []
    for file_off, va, old_ptr, new_ptr, label in AP_GROUP05_PTR_PATCHES:
        if current[file_off:file_off + 8] != struct.pack('<Q', old_ptr):
            raise ValueError(f'自动 HDR AP Group 0x05 指针前像不符：{label} @ {file_off:#x}')
        g_rela_off = _find_rela_offset(elf, va, old_ptr)
        if current[g_rela_off:g_rela_off + 8] != struct.pack('<q', old_ptr):
            raise ValueError(f'自动 HDR AP Group 0x05 .rela.dyn 前像不符：{label} @ {g_rela_off:#x}')
        grp_ptr_changes.append((file_off, struct.pack('<Q', old_ptr), struct.pack('<Q', new_ptr), label))
        grp_ptr_changes.append((g_rela_off, struct.pack('<q', old_ptr), struct.pack('<q', new_ptr), f'{label}_rela'))

    # 4. 核验全部代码钩子前像
    for address, _sym, _link, before_hex, label in AP_HOOKS:
        if current[address:address + 4] != bytes.fromhex(before_hex):
            raise ValueError(f'自动 HDR AP 钩子前像不符：{label} @ {address:#x}')

    # 5. 编译并静态链接 AP 代码段
    header_bytes = (len(segments) + 2) * 56
    code_offset = _align(header_bytes, 16)
    code, bss_bytes, symbols, commands = compile_ap(
        assembly, AP_RX + code_offset, AP_RW, prev_set_string=prev_target
    )

    rx_file = _align(len(current), AP_PAGE_ALIGN)
    rx_bytes = code_offset + len(code)
    rw_file = _align(rx_file + rx_bytes, AP_PAGE_ALIGN)

    segment_types = {
        'PT_LOAD': 1,
        'PT_DYNAMIC': 2,
        'PT_GNU_EH_FRAME': 0x6474e550,
        'PT_GNU_STACK': 0x6474e551,
        'PT_GNU_RELRO': 0x6474e552,
        'PT_PHDR': 6,
    }
    out_segments = []
    for seg in segments:
        copied = dict(seg)
        if copied['p_type'] == 'PT_PHDR':
            copied['p_offset'] = rx_file
            copied['p_vaddr'] = AP_RX
            copied['p_paddr'] = AP_RX
            copied['p_filesz'] = header_bytes
            copied['p_memsz'] = header_bytes
        out_segments.append(copied)
    headers = b''.join(
        struct.pack(
            '<II6Q', segment_types[seg['p_type']], seg['p_flags'],
            *(seg[k] for k in ('p_offset', 'p_vaddr', 'p_paddr',
                               'p_filesz', 'p_memsz', 'p_align')),
        )
        for seg in out_segments
    )
    headers += struct.pack('<II6Q', 1, 5, rx_file, AP_RX, AP_RX, rx_bytes, rx_bytes, AP_PAGE_ALIGN)
    headers += struct.pack('<II6Q', 1, 6, rw_file, AP_RW, AP_RW, 0, bss_bytes, AP_PAGE_ALIGN)

    candidate = bytearray(current)
    candidate.extend(bytes(rx_file - len(candidate)))
    candidate.extend(headers + bytes(code_offset - len(headers)) + code)
    candidate.extend(bytes(rw_file - len(candidate)))

    val_after = struct.pack('<Q', symbols['hdr_val_05ee'])
    avail_after = struct.pack('<Q', symbols['hdr_menu_012a_avail'])
    get_after = struct.pack('<Q', symbols['hdr_get_05ee'])
    changes = [
        *(
            (file_off, bytes.fromhex(before_hex), bytes.fromhex(after_hex), label)
            for file_off, before_hex, after_hex, label in (*AP_MENU_DESC_PATCHES, *AP_MENU_ROW_PATCHES, *AP_GROUP05_MKEY_PATCHES)
        ),
        (AP_VAL_05EE_FILE_OFF, val_before, val_after, 'val_05ee_fn'),
        (val_rela_off, struct.pack('<q', AP_VAL_05EE_STOCK_TARGET), val_after, 'val_05ee_rela'),
        (AP_AVAIL_012A_FILE_OFF, avail_before, avail_after, 'avail_012a_fn'),
        (avail_rela_off, struct.pack('<q', AP_AVAIL_012A_STOCK_TARGET), avail_after, 'avail_012a_rela'),
        (AP_GET_05EE_FILE_OFF, get_before, get_after, 'get_05ee_fn'),
        (get_rela_off, struct.pack('<q', AP_GET_05EE_STOCK_TARGET), get_after, 'get_05ee_rela'),
        *grp_ptr_changes,
        (AP_TEXT_HOOK_VA, text_before, aarch64_branch(AP_TEXT_HOOK_VA, symbols['hdr_text_hook'], link=True), 'text_hook'),
        *(
            (address, bytes.fromhex(before_hex), aarch64_branch(address, symbols[name], link), label)
            for address, name, link, before_hex, label in AP_HOOKS
        ),
        (32, current[32:40], struct.pack('<Q', rx_file), 'e_phoff'),
        (56, current[56:58], struct.pack('<H', len(segments) + 2), 'e_phnum'),
    ]

    patches = []
    for offset, before, after, reason in changes:
        if len(before) != len(after) or bytes(candidate[offset:offset + len(before)]) != before:
            raise ValueError(f'自动 HDR AP 写入前像校验失败：{reason} @ {offset:#x}')
        if any(offset < p['offset'] + len(bytes.fromhex(p['after'])) and p['offset'] < offset + len(after)
               for p in patches):
            raise ValueError(f'自动 HDR AP 补丁区间重叠：{reason} @ {offset:#x}')
        candidate[offset:offset + len(after)] = after
        patches.append({'offset': offset, 'before': before.hex(), 'after': after.hex(), 'reason': reason})

    # 6. 逐字节可逆还原审计
    reverse = bytearray(candidate[:len(current)])
    for row in reversed(patches):
        at = row['offset']
        raw_before = bytes.fromhex(row['before'])
        reverse[at:at + len(raw_before)] = raw_before
    if bytes(reverse) != current:
        raise ValueError('自动 HDR AP 反向补丁审计不匹配')

    # 7. 输出 ELF 段合法性与动态节不变性审计
    patched_elf = ELFFile(io.BytesIO(candidate))
    loads = [seg for seg in patched_elf.iter_segments() if seg['p_type'] == 'PT_LOAD']
    for seg in loads:
        if (seg['p_filesz'] > seg['p_memsz']
                or seg['p_offset'] % AP_PAGE_ALIGN != seg['p_vaddr'] % AP_PAGE_ALIGN
                or (seg['p_flags'] & 3) == 3):
            raise ValueError('自动 HDR AP 生成了非法 PT_LOAD 段属性或对齐')
    for left, right in zip(loads, loads[1:]):
        if _align(left['p_vaddr'] + left['p_memsz'], AP_PAGE_ALIGN) > right['p_vaddr']:
            raise ValueError('自动 HDR AP PT_LOAD 虚拟地址重叠')
    for sec_name in ('.dynsym', '.dynstr', '.init_array', '.fini_array'):
        old_sec = elf.get_section_by_name(sec_name)
        new_sec = patched_elf.get_section_by_name(sec_name)
        if (old_sec is None) != (new_sec is None) or (
                old_sec is not None and (old_sec.header != new_sec.header or old_sec.data() != new_sec.data())):
            raise ValueError(f'自动 HDR AP 意外改动了动态节：{sec_name}')
    if _source_fingerprints() != fingerprints:
        raise ValueError('自动 HDR AP 构建期间源码发生变更')

    return bytes(candidate), {
        'operation': 'auto_hdr_bracket_ap',
        'implementation_status': 'OFFLINE_VERIFIED_DEVICE_UNTESTED',
        'camera_io': False,
        'source_sha256': hashlib.sha256(current).hexdigest(),
        'target_sha256': hashlib.sha256(candidate).hexdigest(),
        'rx_va': AP_RX,
        'rx_file': rx_file,
        'rx_bytes': rx_bytes,
        'code_va': AP_RX + code_offset,
        'code_bytes': len(code),
        'rw_va': AP_RW,
        'rw_file': rw_file,
        'bss_bytes': bss_bytes,
        'prev_set_string_va': prev_target,
        'val_05ee_rela_offset': val_rela_off,
        'symbols': symbols,
        'bindings': {**NATIVE_AP, 'hdr_prev_set_string': prev_target},
        'source_fingerprints': fingerprints,
        'patches': patches,
        'commands': commands,
        'reverse_exact': True,
    }
