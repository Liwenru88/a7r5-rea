.text

/* 0. 排他引擎 apid=0x05ee 映射表无损扩容跳板（挂在 appFw.so 0x0170eb68, BL）：
 *    原指令前像：99363694 = bl 0x0249c5cc (std::unordered_map<int,int> 构造)
 *    原厂 .rodata 0x0430eb40 仅含 5 项 {0, 3, 8, 6, 7}（其中 7 为 A7R V 出厂默认值）；
 *    本跳板原样保留全部 5 个原厂键值，并追加 1/2 映射至原厂静止态 0x3036（共 7 项），
 *    既确保开机期 NVRAM 默认值 7 正常通过，又根治菜单选 1/2 时触发 exclusion_manager.cpp:2097 断言。
 */
.section .text.hdr_excl_05ee_init_hook, "ax", %progbits
.balign 4
.global hdr_excl_05ee_init_hook
.type hdr_excl_05ee_init_hook, %function
hdr_excl_05ee_init_hook:
    adr     x1, .Lhdr_excl_05ee_pairs
    mov     x2, #7
    b       ap_native_excl_map_ctor
.balign 8
.Lhdr_excl_05ee_pairs:
    .word   0, 0x3032   /* 关 (原厂保留) */
    .word   1, 0x3036   /* 开（自然） -> 原厂默认静止态 0x3036 */
    .word   2, 0x3036   /* 开（增强） -> 原厂默认静止态 0x3036 */
    .word   3, 0x3036   /* 开（防重影） -> 原厂默认静止态 0x3036（避免触发原厂 0x3033 排他规则） */
    .word   6, 0x3035   /* 原厂保留 */
    .word   7, 0x3036   /* 原厂出厂默认值 7 完整保留 */
    .word   8, 0x3034   /* 原厂保留 */
.size hdr_excl_05ee_init_hook, . - hdr_excl_05ee_init_hook

/* 1. 阶段曝光设置第 4 项（mkey=0x012a, apid=0x05ee）参数校验器：
 *    接受 {0=关, 1=开(自然), 2=开(增强), 3=开(防重影)}。
 */
.section .text.hdr_val_05ee, "ax", %progbits
.balign 4
.global hdr_val_05ee
.type hdr_val_05ee, %function
hdr_val_05ee:
    cmp     w0, #4
    cset    w0, lo
    ret
.size hdr_val_05ee, . - hdr_val_05ee

/* 2. 链式菜单文本拦截器（挂在 AP_TEXT_HOOK_VA=0x01885b38，位于 wfm2_text_hook 之前）：
 *    x0 = TextSprite*, w1 = uint32_t string_id
 *    拦截：
 *      - 0x021c6291 -> idx 0 (标题：自动 HDR 合成)
 *      - 0x021c6292 -> idx 1 (总说明)
 *      - 0x02fe7700..0x02fe7707 -> idx 2..9 (4 档选项名 + 4 档选项说明)
 *    其余所有 string_id 无缝尾调 hdr_prev_set_string（即 wfm2_text_hook）。
 */
.section .text.hdr_text_hook, "ax", %progbits
.balign 4
.global hdr_text_hook
.type hdr_text_hook, %function
hdr_text_hook:
    movz    w9, #0x6291
    movk    w9, #0x021c, lsl #16
    sub     w10, w1, w9
    cmp     w10, #1
    b.ls    .Lhdr_text_hit

    movz    w9, #0x7700
    movk    w9, #0x02fe, lsl #16
    sub     w10, w1, w9
    cmp     w10, #7
    b.hi    .Lhdr_text_pass
    add     w10, w10, #2
.Lhdr_text_hit:
    stp     x0, x30, [sp, #-16]!
    mov     w0, w10
    bl      hdr_lookup_menu_text
    mov     x1, x0
    ldp     x0, x30, [sp], #16
    b       ap_plt_text_set_cstr
.Lhdr_text_pass:
    b       hdr_prev_set_string
.size hdr_text_hook, . - hdr_text_hook

/* 3. Hook at set_drive_mode_i (0x0354af00, B):
 *    入口前像：fd7bbea9 = stp x29, x30, [sp, #-0x20]!
 */
.section .text.hdr_drive_mode_hook, "ax", %progbits
.balign 4
.global hdr_drive_mode_hook
.type hdr_drive_mode_hook, %function
hdr_drive_mode_hook:
    stp     x29, x30, [sp, #-0x50]!
    stp     x0, x1, [sp, #0x10]
    stp     x2, x3, [sp, #0x20]
    stp     x4, x5, [sp, #0x30]
    str     x6, [sp, #0x40]
    bl      hdr_on_set_drive_mode
    ldr     x6, [sp, #0x40]
    ldp     x4, x5, [sp, #0x30]
    ldp     x2, x3, [sp, #0x20]
    ldp     x0, x1, [sp, #0x10]
    ldp     x29, x30, [sp], #0x50
    stp     x29, x30, [sp, #-0x20]!
    b       ap_native_set_drive_mode_cont
.size hdr_drive_mode_hook, . - hdr_drive_mode_hook

/* 4. Hook at set_bracket_mode_i (0x0354b144, B):
 *    入口前像：fd7bb9a9 = stp x29, x30, [sp, #-0x70]!
 *    参数：w0=drive_mode, w2=cont_bracket_enum, w5=bracket_order。
 */
.section .text.hdr_bracket_mode_hook, "ax", %progbits
.balign 4
.global hdr_bracket_mode_hook
.type hdr_bracket_mode_hook, %function
hdr_bracket_mode_hook:
    stp     x29, x30, [sp, #-0x60]!
    stp     x0, x1, [sp, #0x10]
    stp     x2, x3, [sp, #0x20]
    stp     x4, x5, [sp, #0x30]
    stp     x6, x7, [sp, #0x40]
    mov     w1, w2
    mov     w2, w5
    bl      hdr_on_set_bracket_mode
    ldp     x6, x7, [sp, #0x40]
    ldp     x4, x5, [sp, #0x30]
    ldp     x2, x3, [sp, #0x20]
    ldp     x0, x1, [sp, #0x10]
    ldp     x29, x30, [sp], #0x60
    stp     x29, x30, [sp, #-0x70]!
    b       ap_native_set_bracket_mode_cont
.size hdr_bracket_mode_hook, . - hdr_bracket_mode_hook

/* 5. Hook at mpr::RecordStill call site (0x03591fc4, BL):
 *    原指令前像：bb218597 = bl 0x16da6b0 <_ZN3mpr11RecordStill...@plt>
 *    x0 = const recordStillInParam*, x1 = recordStillOutParam*
 */
.section .text.hdr_record_still_hook, "ax", %progbits
.balign 4
.global hdr_record_still_hook
.type hdr_record_still_hook, %function
hdr_record_still_hook:
    stp     x29, x30, [sp, #-0x20]!
    stp     x19, x20, [sp, #0x10]
    mov     x19, x0
    bl      ap_plt_mpr_record_still
    mov     w20, w0
    mov     x0, x19
    mov     w1, w20
    bl      hdr_on_record_still
    mov     w0, w20
    ldp     x19, x20, [sp, #0x10]
    ldp     x29, x30, [sp], #0x20
    ret
.size hdr_record_still_hook, . - hdr_record_still_hook

/* 6. Hook at WidgetSystem::notifyDrawEv call site (0x01800f84, BL):
 *    原指令前像：b769fb97 = bl 0x16db660 <_ZN2ux6wgtsys12WidgetSystem10notifyDrawEv@plt>
 *    每帧先更新顶层 HDR Overlay 矩形状态，再执行原厂 notifyDrawEv。
 */
.section .text.hdr_ui_frame_hook, "ax", %progbits
.balign 4
.global hdr_ui_frame_hook
.type hdr_ui_frame_hook, %function
hdr_ui_frame_hook:
    stp     x29, x30, [sp, #-0x20]!
    str     x19, [sp, #0x10]
    mov     x19, x0
    bl      hdr_on_ui_frame
    mov     x0, x19
    ldr     x19, [sp, #0x10]
    ldp     x29, x30, [sp], #0x20
    b       ap_plt_wgtsys_notify_draw
.size hdr_ui_frame_hook, . - hdr_ui_frame_hook

/* 7. Hook at UI InfraInput callback (0x01800da4, B):
 *    入口前像：fd7bbba9 = stp x29, x30, [sp, #-0x50]!
 *    w0 = cb_id, x1 = const _InfraInputEvent*
 *    当全屏合成页激活且 hdr_on_key_event(x1) 返回 1 时直接返回（吞掉面板键防弹菜单）；
 *    否则重放首指令并跳回 0x01800da8 透传给原厂。
 */
.section .text.hdr_key_event_hook, "ax", %progbits
.balign 4
.global hdr_key_event_hook
.type hdr_key_event_hook, %function
hdr_key_event_hook:
    stp     x29, x30, [sp, #-0x20]!
    stp     x0, x1, [sp, #0x10]
    mov     x0, x1
    bl      hdr_on_key_event
    cbnz    w0, .Lhdr_key_swallow
    ldp     x0, x1, [sp, #0x10]
    ldp     x29, x30, [sp], #0x20
    stp     x29, x30, [sp, #-0x50]!
    b       ap_native_key_cb_cont
.Lhdr_key_swallow:
    ldp     x0, x1, [sp, #0x10]
    ldp     x29, x30, [sp], #0x20
    ret
.size hdr_key_event_hook, . - hdr_key_event_hook
