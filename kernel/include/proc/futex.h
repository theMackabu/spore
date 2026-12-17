#pragma once

#include <stdbool.h>
#include <stdint.h>

struct domain;
struct thread;
struct trap_frame;

void cell_futex_cleanup_robust_list(struct thread *thread);
int cell_futex_wake_domain(struct domain *domain, uint64_t uaddr, uint32_t count, uint32_t bitset);
int cell_futex_requeue(uint64_t from, uint64_t to, int32_t wake_count, int32_t move_count);
int cell_set_robust_list_current(uint64_t robust_list);
int cell_futex_wait_current(uint64_t uaddr, uint32_t expected, uint32_t bitset, bool has_deadline,
                            uint64_t deadline_tick, struct trap_frame *frame);
int cell_futex_wake_current(uint64_t uaddr, uint32_t count, uint32_t bitset, bool private);
struct futex_vector;
void cell_futex_free_vector(struct futex_vector *vec);
int cell_futex_waitv(struct trap_frame *frame, uint64_t addr, unsigned count, bool timed, uint64_t deadline);
