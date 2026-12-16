.text
.global _start
_start:
    mov x0,#0
    mov w1,#0x40000
    bl count
    mov w1,#1
    bl count
    // The first loop crossed several slice boundaries, then one more iteration ran.
    sub x0,x0,#0x40,lsl #12
    cmp x0,#1
    b.ne fail
    ldr x2,[sp,#16]
    ldrb w2,[x2]
    cmp w2,#'z'
    b.ne done
    // W1 starts at zero even though X1 is nonzero. It must wrap on subtraction.
    mov x1,#0x100000000
    bl count
fail:
    mov x0,#1
    b exit
done:
    mov x0,#42
exit:
    mov x8,#93
    svc #0
count:
    add x0,x0,#1
    subs w1,w1,#1
    b.ne count
    ret
