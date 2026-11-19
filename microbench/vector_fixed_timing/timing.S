/* Real O3 timing/recovery checks. MODE=0 is a hot-load/independent-ALU loop;
 * MODE=1 puts younger vector loads behind alternating delayed branches.
 * Success exits with a0=0; wrong values loop to the instruction limit.
 */
.section .text
.global _start
_start:
    li t0, 0x6600
    csrs mstatus, t0
    csrwi fcsr, 0
    csrwi vcsr, 0
    csrwi vstart, 0
    la t0, fail
    csrw mtvec, t0
    la s0, data
    li s3, 0x80020000
    vsetivli zero, 4, e32, m1, ta, ma
    vmv.v.i v1, 3
    vmv.v.i v2, 5
    vmv.v.i v8, 9
    vmv.v.i v24, 0
    vle32.v v16, (s0)
    vmv.x.s t0, v16
    li t1, 1
    bne t0, t1, fail
.if MODE == 0
    li s1, 16
hot_loop:
    vle32.v v8, (s0)
    .rept 8
    nop
    .endr
    vadd.vv v24, v1, v2
    vmv.x.s t0, v24
    li t1, 8
    bne t0, t1, fail
    addi s1, s1, -1
    bnez s1, hot_loop
    vmv.x.s t0, v8
    li t1, 1
    bne t0, t1, fail
.else
    li s1, 32
    li s2, 0
branch_loop:
    vmv.v.i v8, 9
    xori s2, s2, 1
    vmv.x.s t0, v16
    li t1, 1
    .rept 32
    div t0, t0, t1
    .endr
    and t2, t0, s2
    bnez t2, taken
.global wrong_path_load
wrong_path_load:
    vle32.v v8, (s0)
taken:
    vse32.v v8, (s3)
    lw t0, 0(s3)
    beqz s2, expect_loaded
    li t1, 9
    j compare
expect_loaded:
    li t1, 1
compare:
    bne t0, t1, fail
    addi s1, s1, -1
    bnez s1, branch_loop
.endif
    li a0, 0
    .word 0x0000006b
fail:
    j fail
.section .rodata
.balign 64
data:
    .word 1, 1, 1, 1
