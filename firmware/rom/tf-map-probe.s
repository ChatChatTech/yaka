.arm
.cpu arm7tdmi
.section .text,"ax",%progbits
.global _start
_start:
    b far_code
.org 0xa0
.ascii "HIYAKA MAP  "
.ascii "HMAP"
.ascii "00"
.byte 0x96
.org 0xbd
.byte 0
.org 0x180000
far_code:
    ldr r0, =0x02000000
    ldr r1, =0x324d4150
    str r1, [r0]
    ldr r0, =0x04000000
    ldr r1, =0x0403
    strh r1, [r0]
    ldr r0, =0x06000000
    ldr r1, =0x001f
    strh r1, [r0]
steady:
    b steady
.ltorg
.org 0x1fffff
.byte 0
