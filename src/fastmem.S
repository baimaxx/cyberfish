/*
 * PIE 128-bit 向量拷贝/填充的底层小工具，只在 ISR 或关中断的短临界区里调用：
 * ESP32-S3 的 FreeRTOS 上下文切换不保存 q0-q7 向量寄存器，主循环和 ISR
 * 同时用向量就会互相踩。
 *
 * fast_copy_iram(dst, src, nbytes): 任意对齐，按 16 字节/次拷贝。
 *   对齐时走 vld/vst；源不对齐时用 LD.128.USAR + SRC.Q 拼出对齐数据，
 *   只有头尾不足 16 字节的部分用标量补。数据按 2 字节对齐时头尾用 16 位读写
 *   （Xtensa 的 32 位读写要求 4 字节对齐）。
 * fast_fill_iram(dst, color, px): 用 VLDBC.16 广播颜色后按 16 字节/次写。
 */

    .section .iram1, "ax", @progbits
    .align 4
    .global fast_copy_iram
    .type fast_copy_iram, @function
# void fast_copy_iram(void *dst, const void *src, int nbytes)
# a2 = dst, a3 = src, a4 = nbytes
fast_copy_iram:
    entry a1, 32
    beqz a4, .Ldone
    /* 先把 dst 对齐到 16 字节，拷贝 1..15 字节头 */
    movi a5, 15
    bnone a2, a5, .Ldst_ok
    extui a6, a2, 0, 4
    movi a7, 16
    sub a6, a7, a6
    min a6, a6, a4
    mov a7, a6
    /* dst 是像素指针（2 字节对齐）时头尾走 16 位；否则走 8 位 */
    or a8, a2, a3
    extui a8, a8, 0, 1
    bnez a8, .Lh_byte
    srli a9, a7, 1
    beqz a9, .Lh_odd
.Lh_half:
    l16ui a10, a3, 0
    addi a3, a3, 2
    s16i a10, a2, 0
    addi a2, a2, 2
    addi a9, a9, -1
    bnez a9, .Lh_half
.Lh_odd:
    extui a9, a7, 0, 1
    beqz a9, .Lh_done
    l8ui a10, a3, 0
    s8i a10, a2, 0
    j .Lh_done
.Lh_byte:
    beqz a7, .Lh_done
    mov a9, a7
.Lh_bl:
    l8ui a10, a3, 0
    addi a3, a3, 1
    s8i a10, a2, 0
    addi a2, a2, 1
    addi a9, a9, -1
    bnez a9, .Lh_bl
.Lh_done:
    sub a4, a4, a6
    beqz a4, .Ldone
.Ldst_ok:
    /* dst 现在 16 字节对齐；USAR 载入会把源地址低 4 位放进 SAR_BYTE */
    ee.ld.128.usar.ip q0, a3, 0
    rur.sar_byte a13
    bnez a13, .Lunaligned
    /* 源和目的都 16 字节对齐：4 路展开减少循环开销 */
    srli a5, a4, 4
    beqz a5, .Ltail
    srli a6, a5, 2
    beqz a6, .Lal_single
.Lal_quad:
    ee.vld.128.ip q0, a3, 16
    ee.vst.128.ip q0, a2, 16
    ee.vld.128.ip q1, a3, 16
    ee.vst.128.ip q1, a2, 16
    ee.vld.128.ip q0, a3, 16
    ee.vst.128.ip q0, a2, 16
    ee.vld.128.ip q1, a3, 16
    ee.vst.128.ip q1, a2, 16
    addi a6, a6, -1
    bnez a6, .Lal_quad
    extui a5, a5, 0, 2
    beqz a5, .Ltail
.Lal_single:
    ee.vld.128.ip q0, a3, 16
    ee.vst.128.ip q0, a2, 16
    addi a5, a5, -1
    bnez a5, .Lal_single
    j .Ltail
.Lunaligned:
    /* 源不对齐：每 16 字节一块，q0 里带着上一块，和下一块拼出对齐结果 */
    srli a5, a4, 4              /* n16 = 16 字节块数 */
    beqz a5, .Ltail
    ee.ld.128.usar.ip q0, a3, 16
    srli a6, a5, 1              /* 32 字节对的数量 */
    beqz a6, .Lodd
.Lun_loop:
    ee.ld.128.usar.ip q1, a3, 16
    ee.src.q q0, q0, q1
    ee.vst.128.ip q0, a2, 16
    ee.ld.128.usar.ip q0, a3, 16
    ee.src.q q1, q1, q0
    ee.vst.128.ip q1, a2, 16
    addi a6, a6, -1
    bnez a6, .Lun_loop
.Lodd:
    extui a7, a5, 0, 1
    beqz a7, .Leven
    ee.ld.128.usar.ip q1, a3, 0
    ee.src.q q0, q0, q1
    ee.vst.128.ip q0, a2, 16
    j .Ltail
.Leven:
    addi a3, a3, -16            /* 预载多推进了 16 字节，退回去让尾部读对位置 */
.Ltail:
    extui a6, a4, 0, 4
    beqz a6, .Ldone
    or a8, a2, a3
    extui a8, a8, 0, 1
    bnez a8, .Lt_byte
    srli a7, a6, 1
    beqz a7, .Lt_odd
.Lt_half:
    l16ui a10, a3, 0
    addi a3, a3, 2
    s16i a10, a2, 0
    addi a2, a2, 2
    addi a7, a7, -1
    bnez a7, .Lt_half
.Lt_odd:
    extui a6, a6, 0, 1
    beqz a6, .Ldone
    l8ui a10, a3, 0
    s8i a10, a2, 0
    retw
.Lt_byte:
    mov a9, a6
.Lt_bl:
    l8ui a10, a3, 0
    addi a3, a3, 1
    s8i a10, a2, 0
    addi a2, a2, 1
    addi a9, a9, -1
    bnez a9, .Lt_bl
.Ldone:
    retw
    .size fast_copy_iram, .-fast_copy_iram

    .align 4
    .global fast_fill_iram
    .type fast_fill_iram, @function
# void fast_fill_iram(uint16_t *dst, uint16_t color, int px)
# a2 = dst（2 字节对齐的像素指针）, a3 = color, a4 = px
fast_fill_iram:
    entry a1, 32
    beqz a4, .Lf_done
    s16i a3, a1, 0
    mov a5, a1
    ee.vldbc.16 q0, a5
    /* 头：一直标量写到 dst 16 字节对齐 */
    extui a6, a2, 0, 4
    beqz a6, .Lf_mid
    movi a7, 16
    sub a6, a7, a6
    srli a6, a6, 1              /* 头部像素数 1..7 */
    min a6, a6, a4
    beqz a6, .Lf_mid
    mov a7, a6
.Lf_head:
    s16i a3, a2, 0
    addi a2, a2, 2
    addi a7, a7, -1
    bnez a7, .Lf_head
    sub a4, a4, a6
    beqz a4, .Lf_done
.Lf_mid:
    srli a5, a4, 3              /* 16 字节块数 = 8 像素 */
    beqz a5, .Lf_tail
.Lf_loop:
    ee.vst.128.ip q0, a2, 16
    addi a5, a5, -1
    bnez a5, .Lf_loop
.Lf_tail:
    extui a6, a4, 0, 3
    beqz a6, .Lf_done
.Lf_tloop:
    s16i a3, a2, 0
    addi a2, a2, 2
    addi a6, a6, -1
    bnez a6, .Lf_tloop
.Lf_done:
    retw
    .size fast_fill_iram, .-fast_fill_iram
