// arm64e program written in assembly: exercises the PAuth instruction forms the loader rewrites
// (pacibsp/retab, paciza/blraaz, ldraa, braa, xpaci, pacga, autia). Returns 42 and prints one line.
    .text
    .p2align 2
_callee:
    pacibsp
    mov     x0, #40
    retab

    .p2align 2
_tail:                                  // reached through braa; returns 2 in x0
    mov     x0, #2
    ret

    .globl _main
    .p2align 2
_main:
    pacibsp
    stp     x29, x30, [sp, #-32]!
    stp     x20, x21, [sp, #16]
    mov     x29, sp
    adrp    x8, _callee@PAGE
    add     x8, x8, _callee@PAGEOFF
    paciza  x8
    blraaz  x8                          // x0 = 40
    mov     x20, x0
    adrp    x1, _table@PAGE
    add     x1, x1, _table@PAGEOFF
    ldraa   x2, [x1, #8]                // x2 = 2
    adrp    x9, _tail@PAGE
    add     x9, x9, _tail@PAGEOFF
    mov     x10, #1234
    pacia   x9, x10
    autia   x9, x10                     // sign + authenticate: identity once rewritten
    xpaci   x9
    pacga   x11, x9, x10                // becomes mov x11, #0
    cbnz    x11, Lbad
    adrp    x12, _gslot@PAGE
    add     x12, x12, _gslot@PAGEOFF
    str     x9, [x12]
    ldr     x9, [x12]
    add     x20, x20, x2                // 42
    adrp    x0, Lmsg@PAGE
    add     x0, x0, Lmsg@PAGEOFF
    bl      _puts
    mov     x0, x20
    ldp     x20, x21, [sp, #16]
    ldp     x29, x30, [sp], #32
    retab
Lbad:
    mov     x0, #1
    ldp     x20, x21, [sp, #16]
    ldp     x29, x30, [sp], #32
    retab

    .section __TEXT,__cstring,cstring_literals
Lmsg:
    .asciz  "arm64e ok"

    .data
    .p2align 3
_table:
    .quad   1, 2
_gslot:
    .quad   0
