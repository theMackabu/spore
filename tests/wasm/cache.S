// With -Ttext=0x410000 all five targets hash to the same four-way set.
.text
.global _start
_start:
    mov w0,#10000
    b a
.org 0x100
a:  b b1
.org 0x1104
b1: b c
.org 0x2108
c:  b d
.org 0x310c
d:  b e
.org 0x4110
e:  subs w0,w0,#1
    b.ne a
    mov x0,#42
    mov x8,#93
    svc #0
