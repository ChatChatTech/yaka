/* Original ARM7TDMI homebrew. Move the square to collect the gold targets. */
.syntax unified
.cpu arm7tdmi
.arm
.section .text
.global _start
_start:
    b entry
    .org 0xa0
    .ascii "DOT HUNT    "
    .ascii "DHN2"
    .ascii "YK"
    .byte 0x96
    .org 0xc0
entry:
    ldr r0, =0x02000000
    ldr r1, =0x5941474d
    str r1, [r0]
    ldr r0, =0x04000000
    ldr r1, =0x0403
    strh r1, [r0]
    mov r1, #256
    strh r1, [r0, #0x20]
    strh r1, [r0, #0x26]
    ldr r11, =0x04000130
    /* VBlank interrupt wakes BIOS Halt without running a guest ISR. */
    mov r1, #8
    strh r1, [r0, #4]
    ldr r12, =0x04000202
    mov r1, #1
    strh r1, [r12, #-2]
    /* Enable the PSG and route square channel 2 to left and right. */
    mov r1, #0x80
    strh r1, [r0, #0x84]
    ldr r1, =0x2277
    strh r1, [r0, #0x80]
    mov r4, #32
    mov r5, #72
    mov r6, #112
    mov r7, #72
    mov r8, #0
    mov r9, #0
    mov r10, #0
    b paint_target

frame:
    mov r0, #1
    strh r0, [r12]
    swi #0x020000

    ldrh r10, [r11]
    eor r10, r10, #255
    tst r10, #4
    bne restart
    tst r10, #8
    moveq r9, #0
    beq move
    cmp r9, #0
    bne frame
    mov r9, #1
    eor r8, r8, #0x40000000
move:
    tst r8, #0x40000000
    bne frame
    mov r0, r4
    mov r1, r5
    mov r2, #0
    bl square
    mov r3, #1
    tst r10, #1
    movne r3, #3
    tst r10, #0x10
    addne r4, r4, r3
    tst r10, #0x20
    subne r4, r4, r3
    tst r10, #0x40
    subne r5, r5, r3
    tst r10, #0x80
    addne r5, r5, r3
    cmp r4, #0
    movlt r4, #0
    cmp r5, #0
    movlt r5, #0
    cmp r4, #232
    movgt r4, #232
    cmp r5, #152
    movgt r5, #152
    sub r0, r4, r6
    add r0, r0, #7
    cmp r0, #14
    bhi paint_player
    sub r0, r5, r7
    add r0, r0, #7
    cmp r0, #14
    bhi paint_player
    mov r0, r6
    mov r1, r7
    mov r2, #0
    bl square
    add r8, r8, #1
    ldr r0, =0x02000004
    str r8, [r0]
    ldr r0, =0x04000068
    ldr r1, =0xf242
    strh r1, [r0]
    ldr r1, =0xc765
    strh r1, [r0, #4]
    eor r6, r6, #0xa0
    and r6, r6, #0xc0
    add r6, r6, #16
    eor r7, r7, #0x60
    and r7, r7, #0x60
    add r7, r7, #32
    b paint_target

restart:
    mov r0, r4
    mov r1, r5
    mov r2, #0
    bl square
    mov r0, r6
    mov r1, r7
    mov r2, #0
    bl square
    mov r4, #32
    mov r5, #72
    mov r6, #112
    mov r7, #72
    mov r8, #0
    ldr r0, =0x02000004
    str r8, [r0]
paint_target:
    mov r0, r6
    mov r1, r7
    ldr r2, =0x03ff
    bl square
paint_player:
    mov r0, r4
    mov r1, r5
    ldr r2, =0x03e0
    tst r10, #2
    ldrne r2, =0x7c00
    bl square
    b frame

/* r0=x, r1=y, r2=GBA RGB555. Draw an 8×8 square. */
square:
    rsb r1, r1, r1, lsl #4
    add r0, r0, r1, lsl #4
    mov r0, r0, lsl #1
    add r0, r0, #0x06000000
    mov r3, #8
square_row:
    strh r2, [r0, #0]
    strh r2, [r0, #2]
    strh r2, [r0, #4]
    strh r2, [r0, #6]
    strh r2, [r0, #8]
    strh r2, [r0, #10]
    strh r2, [r0, #12]
    strh r2, [r0, #14]
    add r0, r0, #480
    subs r3, r3, #1
    bne square_row
    bx lr
    .ltorg
