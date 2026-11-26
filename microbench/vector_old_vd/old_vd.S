/* Real O3/IQ regression. CASE is selected by the assembler.
 * Success exits with a0=0. Any wrong result loops to the instruction limit.
 * CASE 4 tests rejection of elimination for nonzero vstart; it does not claim
 * that the upstream ordinary arithmetic path implements vstart execution.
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
    li s0, 0x80010000
    li t1, 0x3f800000
    sd t1, 0(s0)
    li t1, 0x40000000
    sd t1, 8(s0)
    li t1, 0x40800000
    sd t1, 16(s0)
    vsetvli t0, zero, e32, m1, ta, ma
    vmv.v.i v1, 3
    vmv.v.i v2, 5
    flw ft0, 0(s0)
    flw ft1, 8(s0)
    flw ft2, 16(s0)
    vfmv.v.f v10, ft0
    vfmv.v.f v12, ft1
    vfmv.v.f v14, ft2
    vmv.v.i v8, 9

.if CASE == 0
    /* old_vd and a genuine arithmetic source alias the same physical reg. */
    li s1, 48
alias_loop:
    vfdiv.vv v8, v14, v12
.global candidate
candidate:
    vadd.vv v8, v8, v1
    vse32.v v8, (s0)
    lw t1, 0(s0)
    li t2, 0x40000003
    bne t1, t2, fail
    addi s1, s1, -1
    bnez s1, alias_loop
.elseif CASE == 1
    /* FMA must preserve true old_vd, even at VLmax and ta/ma. */
    li s1, 48
fma_loop:
    vfdiv.vv v8, v14, v12
.global candidate
candidate:
    vfmacc.vv v8, v10, v12
    vse32.v v8, (s0)
    lw t1, 0(s0)
    li t2, 0x40800000
    bne t1, t2, fail
    addi s1, s1, -1
    bnez s1, fma_loop
.elseif CASE == 2
    /* Tail-undisturbed and mask-undisturbed are true merge dependencies. */
    vsetivli zero, 2, e32, m1, tu, mu
    vmv.v.i v0, 1
.global candidate
candidate:
    vadd.vv v8, v1, v2, v0.t
    vsetvli zero, zero, e32, m1, tu, mu
    /* x0,x0 keeps VL: explicitly restore VLmax for inspection. */
    vsetvli t0, zero, e32, m1, tu, mu
    vse32.v v8, (s0)
    lw t1, 0(s0)
    li t2, 8
    bne t1, t2, fail
    lw t1, 4(s0)
    li t2, 9
    bne t1, t2, fail
    lw t1, 8(s0)
    bne t1, t2, fail
.elseif CASE == 3
    /* VL=0 must retain the whole destination. */
    vsetivli zero, 0, e32, m1, ta, ma
.global candidate
candidate:
    vadd.vv v8, v1, v2
    vsetvli t0, zero, e32, m1, tu, mu
    vse32.v v8, (s0)
    lw t1, 0(s0)
    li t2, 9
    bne t1, t2, fail
.elseif CASE == 4
    csrwi vstart, 1
.global candidate
candidate:
    vadd.vv v8, v1, v2
    csrwi vstart, 0
.elseif CASE == 5
    /* Cold scalar AVL load delays VL. Cold old_vd load can replay/cancel;
     * the full overwrite must still produce 8 after late IQ elimination. */
    li s1, 32
    li s2, 0x80200000
late_loop:
    li t1, 4
    sd t1, 0(s2)
    fence rw,rw
    ld t0, 0(s2)
    vsetvli zero, t0, e32, m1, ta, ma
    addi t2, s2, 1024
    vle32.v v8, (t2)
.global candidate
candidate:
    vadd.vv v8, v1, v2
    vse32.v v8, (s0)
    lw t1, 0(s0)
    li t2, 8
    bne t1, t2, fail
    addi s2, s2, 1024
    addi s2, s2, 1024
    addi s1, s1, -1
    bnez s1, late_loop
.elseif CASE == 6
    /* Alternating delayed branch outcomes exercise squash and VL reuse. */
    li s1, 160
    li s3, 0
recovery_loop:
    xori s3, s3, 1
    li t1, 35
    li t2, 7
    div t1, t1, t2
    and t1, t1, s3
    bnez t1, taken
    vsetivli zero, 0, e32, m1, ta, ma
    j rejoin
taken:
    vsetvli t0, zero, e32, m1, ta, ma
rejoin:
    vmv.v.i v8, 9
    vsetvli t0, zero, e32, m1, ta, ma
.global candidate
candidate:
    vadd.vv v8, v1, v2
    vse32.v v8, (s0)
    lw t1, 0(s0)
    li t2, 8
    bne t1, t2, fail
    addi s1, s1, -1
    bnez s1, recovery_loop
.endif
    li a0, 0
    .word 0x0000006b
fail:
    j fail
