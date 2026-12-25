// AAPCS64 leaf. x0 = next pair, x1 = tokens left, x2 = guest registers.
// x3..x15 are scratch. Relative label offsets keep the table position independent.
#ifdef __APPLE__
#define ENTRY _dispatch
#else
#define ENTRY dispatch
#endif
.text
.p2align 2
.globl ENTRY
ENTRY:
    cbz x1, .Ldone
    adr x15, .Ltargets
    b .Lnext
.p2align 2
.Ltargets:
    .word .Lii - .Ltargets
    .word .Lmm - .Ltargets
    .word .Lia - .Ltargets
    .word .Laa - .Ltargets

.macro NEXT
    add x0, x0, #20
    subs x1, x1, #1
    b.eq .Ldone
    ldr w3, [x0]
    ldrsw x4, [x15, x3, lsl #2]
    add x4, x15, x4
    br x4
.endm

// Optional forwarding from the first instruction to the second. Both writes
// retire before the next token. x12/x13 carry the first destination/value.
.macro READ reg, result, field, second
    ldrb w\reg, [x0, #\field]
#ifdef FORWARD
    .if \second
    cmp w\reg, w12
    b.ne 1f
    mov x\result, x13
    b 2f
1:
    .endif
#endif
    ldr x\result, [x2, x\reg, lsl #3]
2:
.endm
.macro OP kind, base, second
    .ifc \kind,mov
        READ 5, 7, (\base+2), \second
    .else
        READ 5, 7, (\base+1), \second
        .ifc \kind,addi
            ldr w8, [x0, #(\base+4)]
        .else
            READ 6, 8, (\base+2), \second
        .endif
        add x7, x7, x8
    .endif
    ldrb w9, [x0, #(\base+3)]
    cmp w9, #32
    uxtw x10, w7
    csel x7, x10, x7, eq
    ldrb w11, [x0, #\base]
    str x7, [x2, x11, lsl #3]
#ifdef FORWARD
    .if !\second
        mov w12, w11
        mov x13, x7
    .endif
#endif
.endm
.Lnext:
    ldr w3, [x0]
    ldrsw x4, [x15, x3, lsl #2]
    add x4, x15, x4
    br x4
.Lii:
    OP addi, 4, 0
    OP addi, 12, 1
    NEXT
.Lmm:
    OP mov, 4, 0
    OP mov, 12, 1
    NEXT
.Lia:
    OP addi, 4, 0
    OP add, 12, 1
    NEXT
.Laa:
    OP add, 4, 0
    OP add, 12, 1
    NEXT
.Ldone:
    ret
