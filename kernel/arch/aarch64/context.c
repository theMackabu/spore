#include "arch/aarch64/regs.h"
#include "arch/smp.h"
#include "proc/thread.h"

void arch_fp_save(struct fp_state *state);
void arch_fp_restore(const struct fp_state *state);

void arch_save_context(struct arch_thread_context *context) {
  arch_fp_save(&context->fp);
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(context->thread_pointer));
}

void arch_restore_context(const struct arch_thread_context *context) {
  static bool stepping[SPORE_BOOT_CPU_MAX];
  const struct thread *t = cell_current_thread_internal();
  bool step = t && t->trace.stepping;
  uint32_t cpu = smp_current_cpu();
  if (stepping[cpu] != step) {
    uint64_t mdscr;
    __asm__ volatile("mrs %0, mdscr_el1" : "=r"(mdscr));
    mdscr = (mdscr & ~1ull) | step;
    __asm__ volatile("msr mdscr_el1, %0; isb" ::"r"(mdscr));
    stepping[cpu] = step;
  }
  arch_fp_restore(&context->fp);
  __asm__ volatile("msr tpidr_el0, %0" : : "r"(context->thread_pointer));
}
