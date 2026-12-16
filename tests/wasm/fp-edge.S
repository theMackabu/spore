// Print result bits and FPSR for comparison with QEMU.
.text
.global _start
_start:
    sub sp,sp,#160
    mov x9,sp
    .macro record
        fmov w0,s3
        mrs x1,fpsr
        stp w0,w1,[x9],#8
        msr fpsr,xzr
    .endm
    msr fpsr,xzr
    mov w0,#0x00800000
    fmov s0,w0
    .irp flush,0,0x01000000
        mov w0,#\flush
        msr fpcr,x0
        ldr w1,=0x3f7fffff
        fmov s1,w1
        fmul s3,s0,s1
        record
        fmul v3.4s,v0.4s,v1.4s
        record
        ldr w1,=0x3f000001
        fmov s1,w1
        fmul s3,s0,s1
        record
        mov x0,#16
        msr fpsr,x0
        fmul s3,s0,s1
        record
    .endr
    msr fpcr,xzr
    ldr w0,=0x7fc00111
    ldr w1,=0x7f800222
    fmov s0,w0
    fmov s1,w1
    fmov s2,#1.0
    fadd s3,s0,s1
    record
    fadd v3.4s,v0.4s,v1.4s
    record
    fmadd s3,s0,s1,s2
    record
    fmadd s3,s0,s2,s1
    record
    fmadd s3,s1,s2,s0
    record
    ldr w1,=0x7fc00222
    fmov s1,w1
    fmadd s3,s0,s2,s1
    record
    mrs x0,ctr_el0
    tbz x0,#31,fail
    mov x0,#1
    mov x1,sp
    sub x2,x9,x1
    mov x8,#64
    svc #0
    mov x0,#42
    b exit
fail:
    mov x0,#1
exit:
    mov x8,#93
    svc #0
