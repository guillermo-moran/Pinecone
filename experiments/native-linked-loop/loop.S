/* SPDX-License-Identifier: GPL-2.0-or-later */
.text
.globl _avz_probe_linked
.p2align 2
_avz_probe_linked:
    // x0 block, x1 state, x2 budget, x3 interrupt token, x4 expected.
    ldp x5, x6, [x1]             // guest X0 and X3
    mov x7, #0                   // retired
    ldr w13, [x1, #24]           // guest NZCV
.Lblock:
    cbz x0, .Lexit
    ldar x8, [x3]
    cmp x8, x4
    b.ne .Lexit
    ldp x8, x9, [x0, #16]        // source version pointer and snapshot
    ldar x10, [x8]
    cmp x10, x9
    b.ne .Lexit
    ldp x9, x10, [x0]            // handler and instruction count
    cmp x10, x2
    b.hi .Lexit
    sub x2, x2, x10
    add x7, x7, x10
    br x9
.globl _avz_probe_add_b
_avz_probe_add_b:
    add x5, x5, #1
    ldr x0, [x0, #32]
    b .Lblock
.globl _avz_probe_add_subs_bne
_avz_probe_add_subs_bne:
    add x5, x5, #1
    subs x6, x6, #1
    mrs x13, nzcv
    // First successor is the taken branch; second is the fallthrough.
    ldp x8, x9, [x0, #32]
    csel x0, x8, x9, ne
    b .Lblock
.Lexit:
    stp x5, x6, [x1]
    str x7, [x1, #16]
    str w13, [x1, #24]
    ret
