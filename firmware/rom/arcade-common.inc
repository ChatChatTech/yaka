/* Shared video, input and sound for the built-in YaKa cartridges. */
.syntax unified
.cpu arm7tdmi
.arm
.section .text
.global _start

.macro cartridge title, serial
_start:
    b entry
    .org 0xa0
    .ascii "\title"
    .ascii "\serial"
    .ascii "YK"
    .byte 0x96
    .org 0xc0
.endm

.macro arcade_routines
/* Initialize Mode 3, VBlank wakeup and PSG channel 2. */
video_start:
    ldr r0, =0x02000000
    ldr r1, =0x5941474d
    str r1, [r0]
    ldr r0, =0x04000000
    ldr r1, =0x0403
    strh r1, [r0]
    mov r1, #256
    strh r1, [r0, #0x20]
    strh r1, [r0, #0x26]
    mov r1, #8
    strh r1, [r0, #4]
    ldr r11, =0x04000130
    ldr r12, =0x04000202
    mov r1, #1
    strh r1, [r12, #-2]
    mov r1, #0x80
    strh r1, [r0, #0x84]
    ldr r1, =0x2277
    strh r1, [r0, #0x80]
    mov r10, #0
    bx lr

/* Return newly pressed keys in r0 and remember held keys in r10. */
read_keys:
    mov r0, #1
    strh r0, [r12]
    swi #0x020000
    ldrh r1, [r11]
    mvn r1, r1
    and r1, r1, #0xff
    bic r0, r1, r10
    mov r10, r1
    bx lr

/* Publish the score in r8 to the launcher; only a rise calls score_tone. */
report_score:
    ldr r0, =0x02000004
    str r8, [r0]
    bx lr

score_tone:
    ldr r0, =0x04000068
    ldr r1, =0xf242
    strh r1, [r0]
    ldr r1, =0xc765
    strh r1, [r0, #4]
    bx lr

/* r0=x, r1=y, r2=RGB555. Draw an 8 by 8 square. */
square:
    rsb r1, r1, r1, lsl #4
    add r0, r0, r1, lsl #4
    mov r0, r0, lsl #1
    add r0, r0, #0x06000000
    orr r2, r2, r2, lsl #16
    mov r3, #8
square_row:
    str r2, [r0, #0]
    str r2, [r0, #4]
    str r2, [r0, #8]
    str r2, [r0, #12]
    add r0, r0, #480
    subs r3, r3, #1
    bne square_row
    bx lr
.endm
