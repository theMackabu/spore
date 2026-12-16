// Free a traced anonymous page and reuse its address as ordinary data.
// Only the release should invalidate code, even across thousands of stores.
.text
.global _start
_start:
    mov x0,#0
    mov x1,#4096
    mov x2,#3
    mov x3,#34
    mov x4,#-1
    mov x5,#0
    mov x8,#222
    svc #0
    tbnz x0,#63,fail
    mov x19,x0
    adr x1,template
    ldp x2,x3,[x1]
    stp x2,x3,[x19]
    mov x1,#4096
    mov x2,#5
    mov x8,#226
    svc #0
    cbnz x0,fail
    mov w0,#4096
    blr x19
    mov x0,x19
    mov x1,#4096
    mov x8,#215
    svc #0
    cbnz x0,fail
    mov x0,x19
    mov x1,#4096
    mov x2,#3
    mov x3,#50
    mov x4,#-1
    mov x5,#0
    mov x8,#222
    svc #0
    cmp x0,x19
    b.ne fail
    mov x9,#0x10000
1:  str x9,[x19]
    subs x9,x9,#1
    b.ne 1b
    ldr x0,[x19]
    cmp x0,#1
    b.ne fail
    mov x8,#172
    mov x9,#4096
2:  svc #0
    subs x9,x9,#1
    b.ne 2b
    mov x0,#42
    b exit
fail:
    mov x0,#1
exit:
    mov x8,#93
    svc #0
template:
    subs w0,w0,#1
    b.ne template
    ret
    nop
