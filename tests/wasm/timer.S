.text
.global _start
_start:
    adr x0,delay
    mov x1,#0
    mov x8,#101
    svc #0
    mov x8,#93
    svc #0
.balign 8
delay: .quad 0, 50000000
