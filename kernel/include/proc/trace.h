#pragma once
#include <stdbool.h>
#include <stdint.h>

struct trap_frame;
struct thread;

struct trace_state {
  int parent;
  uint32_t options, status;
  uint8_t stop;
  bool syscalls, replay, stepping;
};

int64_t trace_request(uint64_t request, int pid, uint64_t addr, uint64_t data);
bool trace_trap(struct trap_frame *frame, bool step);
bool trace_enter(struct thread *t, struct trap_frame *frame);
void trace_leave(struct thread *t, struct trap_frame *frame, bool stop, bool exec);
void trace_after_wait(struct thread *t);
void trace_forget(struct thread *t);
