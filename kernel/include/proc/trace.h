#pragma once
#include <stdbool.h>
#include <stdint.h>

struct domain;
struct trap_frame;
struct thread;

struct trace_state {
  int parent; // tracer PID, independent of the process that reaps this task
  int child_id;
  uint32_t event_tid, options, status;
  uint8_t event, stop;
  bool syscalls, replay, stepping;
};

bool cell_trace_link(struct domain *tracer, struct thread *t);
void cell_trace_exec(struct thread *t);
void cell_trace_unlink(struct thread *t);
void cell_trace_exit(struct thread *t, int status);
void cell_trace_detach_all(struct domain *tracer);
enum trace_creation { TRACE_FORK = 1, TRACE_VFORK = 2, TRACE_CLONE = 3 };
int trace_spawn(struct thread *child, struct trap_frame *frame, enum trace_creation event);
int64_t trace_request(uint64_t request, int pid, uint64_t addr, uint64_t data);
bool trace_trap(struct trap_frame *frame, bool step);
bool trace_enter(struct thread *t, struct trap_frame *frame);
void trace_leave(struct thread *t, struct trap_frame *frame, bool stop, bool exec);
void trace_after_wait(struct thread *t);
void trace_forget(struct thread *t);
bool cell_trace_permitted(const struct domain *parent, const struct domain *child);
