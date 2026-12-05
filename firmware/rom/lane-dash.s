/* Change lanes to avoid a falling hazard. Each safely passed hazard scores. */
.include "arcade-common.inc"
cartridge "LANE DASH   ", "LANE"

entry:
    bl video_start
    mov r4, #1
    mov r5, #0
    mov r6, #16
reset:
    bl erase
    mov r4, #1
    mov r5, #0
    mov r6, #16
    mov r7, #0
    mov r8, #0
    mov r9, #0
    bl report_score
    b draw
frame:
    bl read_keys
    tst r0, #4
    bne reset
    tst r0, #8
    eorne r9, r9, #1
    cmp r9, #0
    bne frame
    cmp r7, #0
    bne frame
    mov r7, r0
    bl erase
    tst r7, #0x10
    beq left
    cmp r4, #2
    addlt r4, r4, #1
left:
    tst r7, #0x20
    beq fall
    cmp r4, #0
    subgt r4, r4, #1
fall:
    mov r7, #0
    add r6, r6, #2
    cmp r6, #136
    blo draw
    cmp r4, r5
    moveq r7, #1
    beq draw
    mov r6, #16
    add r5, r5, #1
    cmp r5, #3
    moveq r5, #0
    add r8, r8, #1
    bl report_score
    bl score_tone
draw:
    mov r0, r5, lsl #6
    add r0, r0, #48
    mov r1, r6
    ldr r2, =0x025f
    bl square
    mov r0, r4, lsl #6
    add r0, r0, #48
    mov r1, #144
    cmp r7, #0
    ldrne r2, =0x001f
    ldreq r2, =0x7fe0
    bl square
    b frame

erase:
    push {lr}
    mov r0, r5, lsl #6
    add r0, r0, #48
    mov r1, r6
    mov r2, #0
    bl square
    mov r0, r4, lsl #6
    add r0, r0, #48
    mov r1, #144
    mov r2, #0
    bl square
    pop {pc}

arcade_routines
.ltorg
