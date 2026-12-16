#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <ucontext.h>

static volatile sig_atomic_t faults;

static void recover(int sig, siginfo_t *info, void *ptr) {
  ucontext_t *uc = ptr;
  mcontext_t *c = &uc->uc_mcontext;
  if (sig != SIGBUS || (uintptr_t)info->si_addr != c->sp || (c->sp & 15) != 8 || c->regs[9] != 1 || c->regs[10] != 0 ||
      (c->pstate >> 28 & 15) != 6)
    _Exit(1);
  ++faults;
  c->sp += 8;
  c->pc += 4;
}

int main(void) {
  struct sigaction sa = {.sa_sigaction = recover, .sa_flags = SA_SIGINFO};
  if (sigaction(SIGBUS, &sa, NULL)) return 2;
  // On the last iteration force a side exit with a dirty W register and live NZCV.
  __asm__ volatile(".irp pad,0,1,2,3,4,5,6,7\n"
                   "mov x9,#1024\n"
                   "1: mov x10,#-1\n adds w10,w10,#1\n"
                   ".rept \\pad\n add x11,x11,#1\n .endr\n ldr x11,[sp]\n"
                   "subs x9,x9,#1\n b.eq 2f\n"
                   "cmp x9,#1\n cset x12,eq\n sub sp,sp,x12,lsl #3\n cmn xzr,xzr\n b 1b\n"
                   "2:\n .endr\n" ::
                     : "x9", "x10", "x11", "x12", "cc", "memory");
  return faults == 8 ? 42 : 3;
}
