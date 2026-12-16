#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct trap_frame {
  alignas(16) uint64_t x[31];
  uint64_t sp_el0;
  uint64_t elr_el1;
  uint64_t spsr_el1;
  uint64_t esr_el1;
  uint64_t pad;
};

static_assert(sizeof(struct trap_frame) == 288, "AArch64 exception frame size");

static_assert(offsetof(struct trap_frame, elr_el1) == 256, "AArch64 frame PC");
static_assert(offsetof(struct trap_frame, spsr_el1) == 264, "AArch64 frame PSTATE");

struct fp_state {
  uint8_t q[32][16];
  uint64_t fpcr;
  uint64_t fpsr;
} __attribute__((aligned(16)));

struct arch_thread_context {
  struct fp_state fp;
  uint64_t thread_pointer;
};

void arch_save_context(struct arch_thread_context *context);
void arch_restore_context(const struct arch_thread_context *context);

static inline uint64_t trap_syscall_number(const struct trap_frame *frame) {
  return frame->x[8];
}

static inline uint64_t trap_user_stack(const struct trap_frame *frame) {
  return frame->sp_el0;
}

static inline void trap_set_result(struct trap_frame *frame, uint64_t value) {
  frame->x[0] = value;
}

static inline void trap_set_stack(struct trap_frame *frame, uint64_t sp) {
  frame->sp_el0 = sp;
}

void arch_init_user_frame(struct trap_frame *frame, uint64_t entry, uint64_t sp, bool freebsd);
void arch_set_snapshot_entry(struct trap_frame *frame, uint64_t entry, uint64_t arg, uint64_t pid);
bool arch_restart_syscall(struct trap_frame *frame);
