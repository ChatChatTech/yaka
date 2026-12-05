/* Match the lit direction before it expires. A miss resets the streak. */
.include "arcade-common.inc"
cartridge "SIGNAL MATCH", "SIGN"

entry:
    bl video_start
reset:
    mov r4, #0
    mov r5, #0
    mov r6, #0
    mov r8, #0
    bl report_score
    b draw
frame:
    bl read_keys
    tst r0, #4
    bne reset
    tst r0, #8
    eorne r6, r6, #1
    cmp r6, #0
    bne frame
    ands r0, r0, #0xf0
    bne check
    add r5, r5, #1
    cmp r5, #75
    blo frame
    b miss
check:
    adr r1, cues
    add r1, r1, r4, lsl #2
    ldrb r1, [r1, #2]
    cmp r0, r1
    bne miss
    add r8, r8, #1
    bl report_score
    bl score_tone
    b advance
miss:
    mov r8, #0
    bl report_score
advance:
    add r4, r4, #1
    and r4, r4, #3
    mov r5, #0
draw:
    mov r7, #0
draw_each:
    adr r3, cues
    add r3, r3, r7, lsl #2
    ldrb r0, [r3]
    ldrb r1, [r3, #1]
    cmp r7, r4
    ldreq r2, =0x03ff
    ldrne r2, =0x18c6
    bl square
    add r7, r7, #1
    cmp r7, #4
    blo draw_each
    b frame

.align 2
cues:
    .byte 116, 40, 0x40, 0
    .byte 152, 76, 0x10, 0
    .byte 116, 112, 0x80, 0
    .byte 80, 76, 0x20, 0

arcade_routines
.ltorg
