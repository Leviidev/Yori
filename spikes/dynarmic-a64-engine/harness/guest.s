// Tiny AArch64 EL0 guest: loop with load/store through the software page table, then SVCs.
// Entry: x2 = guest data address, x3 = iteration count.
.text
.globl _guest_entry
_guest_entry:
    mov  x0, #0
    mov  x4, #0
    mov  x1, x3
1:  add  x0, x0, #1
    eor  x4, x4, x0
    str  x0, [x2]
    ldr  x5, [x2]
    add  x4, x4, x5
    cmp  x0, x1
    b.ne 1b
    mov  x8, #1
    svc  #0x77
    mrs  x6, cntpct_el0
    mrs  x7, tpidr_el0
    mov  x8, #2
    svc  #0
    b    .
