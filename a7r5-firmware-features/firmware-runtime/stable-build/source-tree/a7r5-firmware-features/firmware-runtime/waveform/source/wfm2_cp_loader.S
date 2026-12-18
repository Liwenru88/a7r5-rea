/* 原厂最后一次映射之后装载 0x01af9000..0x01afb000 两页；
 * 驻留于 .text 常驻空隙 0x00befde8..0x00befe9c (<=180 B)，全部使用 PC 相对 blx 调用以兼容 RAM/NOR 双启动，
 * 彻底释放 [0x00109000, 0x00128000) 给 AI Auto 压缩流与 Core 0 早启栈保护区。
 */
.syntax unified
.arch armv7-a
.thumb
.text
.global wfm2_cp_loader
.thumb_func
wfm2_cp_loader:
    push {r4, lr}
    blx wfm2_previous_mapper
    push {r0-r7}
    mrs r4, APSR
    ldr r5, =wfm2_rx
    movs r7, #1
    lsls r7, #12
    movs r0, r5
    lsls r1, r7, #1
    movs r2, r5
    movs r3, #12
    blx wfm2_native_map
    ldr r6, =wfm2_source
    ldr r0, =0x3e42000
    ldrb r0, [r0]
    cmp r0, #0
    beq 0f
    ldr r6, =wfm2_source_nor
0:
    movs r0, r6
    movs r1, r7
    ldr r2, =0x811c9dc5
    ldr r3, =0x01000193
1:
    ldrb r12, [r0], #1
    eor r2, r2, r12
    mul r2, r3, r2
    subs r1, #1
    bne 1b
    ldr r3, =wfm2_payload_fnv
    cmp r2, r3
    bne invalid
    movs r0, r5
    movs r1, r7
2:
    ldmia r6!, {r3}
    stmia r0!, {r3}
    subs r1, #4
    bne 2b
    movs r1, r7
    movs r3, #0
3:
    stmia r0!, {r3}
    subs r1, #4
    bne 3b
    movs r0, r5
    movs r1, r7
4:
    mcr p15, 0, r0, c7, c10, 1
    adds r0, #32
    subs r1, #32
    bne 4b
    dsb sy
    movs r0, r5
    movs r1, r7
    movs r2, r5
    movs r3, #15
    blx wfm2_native_map
    dsb sy
    blx wfm2_native_icache_sync
    msr APSR_nzcvqg, r4
    pop {r0-r7}
    pop {r4, pc}
invalid:
    wfi
    b invalid
.ltorg
