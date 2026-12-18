#include "proc/thread.h"
#include "mm/table.h"
#include "proc/pid_namespace.h"

#include "accounting_internal.h"
#include "arch/platform.h"
#include "arch/regs.h"
#include "arch/smp.h"
#include "lib/kprintf.h"
#include "lib/mem.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "net/net.h"
#include "net/socket.h"
#include "proc/accounting.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/limits.h"
#include "proc/memory.h"
#include "proc/poll.h"
#include "proc/process.h"
#include "proc/signal.h"

constexpr int EINVAL = 22;
constexpr int ETIMEDOUT = 110;

static struct thread *threads;
static size_t thread_capacity;
static size_t thread_slot_limit;

bool cell_thread_reset(size_t capacity) {
  if (capacity == 0 || capacity > MAX_THREADS) { return false; }
  if (threads == NULL || thread_capacity != capacity) {
    threads = table_alloc(capacity, sizeof(*threads));
    if (threads == NULL) { return false; }
    thread_capacity = capacity;
  } else {
    kmemset(threads, 0, thread_capacity * sizeof(*threads));
  }
  cell_wait_reset();
  thread_slot_limit = 0;
  return true;
}

size_t cell_thread_slot_limit(void) {
  return thread_slot_limit;
}

uint64_t cell_online_cpus(void) {
  uint64_t mask = 0;
  for (unsigned i = 0; i < smp_possible_cpu_count(); ++i) {
    if (smp_cpu_online(i)) { mask |= 1ull << i; }
  }
  return mask;
}

int cell_current_tid(void) {
  struct thread *thread = cell_current_thread_internal();
  return thread == NULL ? 0 : thread->tid;
}

struct domain *cell_current_domain_internal(void) {
  struct thread *current_thread = cell_current_thread_internal();
  return current_thread == NULL ? NULL : current_thread->domain;
}

struct thread *cell_current_thread_internal(void) {
  uint32_t cpu = smp_current_cpu();
  return smp_current_thread_slot(cpu);
}

void cell_set_current_thread(struct thread *thread) {
  uint32_t cpu = smp_current_cpu();
  smp_set_current_thread_slot(cpu, thread);
  if (thread != NULL) {
    thread->running_cpu = (int)cpu;
    cell_account_mode(CPU_USER);
  }
}

bool cell_scheduler_waiting_for_interrupt(void) {
  return smp_scheduler_waiting(smp_current_cpu());
}

struct thread *cell_thread_slot(size_t index) {
  return index < thread_capacity ? &threads[index] : NULL;
}

struct thread *cell_alloc_thread(struct domain *domain, bool leader) {
  for (size_t i = 0; i < thread_capacity; ++i) {
    if (threads[i].state == THREAD_UNUSED) {
      kmemset(&threads[i], 0, sizeof(threads[i]));
      if (i >= thread_slot_limit) { thread_slot_limit = i + 1; }
      threads[i].tid = leader ? domain->id : cell_new_task_id();
      if (!leader && pidns_allocate(pidns_active(domain), threads[i].tid, &threads[i].pid_entry)) { return NULL; }
      threads[i].start_ticks = cell_uptime_ticks();
      threads[i].running_cpu = -1;
      threads[i].domain = domain;
      const struct thread *parent = cell_current_thread_internal();
      threads[i].affinity = parent ? parent->affinity : UINT64_MAX;
      threads[i].personality = parent ? parent->personality : 0;
      threads[i].nice = parent ? parent->nice : 0;
      threads[i].sched_credit = 39;
      threads[i].fsuid = parent ? parent->fsuid : domain->euid;
      threads[i].fsgid = parent ? parent->fsgid : domain->egid;
      threads[i].capabilities = parent ? parent->capabilities : cell_initial_caps();
      threads[i].no_new_privs = parent && parent->no_new_privs;
      threads[i].wait.target = -1;
      threads[i].sigaltstack_flags = 2;
      ++domain->refcount;
      return &threads[i];
    }
  }
  return NULL;
}

void cell_release_thread(struct thread *thread) {
  if (thread == NULL || thread->domain == NULL) { return; }
  struct domain *domain = thread->domain;
  cell_perf_exit(thread);
  cell_pidfd_thread_exit(domain, thread->tid);
  if (domain->refcount > 0) { --domain->refcount; }
  cell_free_signals(&thread->queued_signals);
  cell_clear_wait(thread);
  pidns_drop_id(thread->pid_entry);
  thread->pid_entry = NULL;
  thread->state = THREAD_UNUSED;
  thread->running_cpu = -1;
  thread->domain = NULL;
  for (uint32_t cpu = 0; cpu < smp_present_cpu_count(); ++cpu) {
    smp_clear_current_thread_if(cpu, thread);
  }
}

struct thread *cell_find_thread(int tid) {
  for (size_t i = 0; i < thread_slot_limit; ++i) {
    if (threads[i].state != THREAD_UNUSED && threads[i].tid == tid) { return &threads[i]; }
  }
  return NULL;
}

struct thread *cell_thread_for_domain(const struct domain *domain) {
  for (size_t i = 0; i < thread_slot_limit; ++i) {
    if (threads[i].state != THREAD_UNUSED && threads[i].domain == domain) { return &threads[i]; }
  }
  return NULL;
}

size_t cell_runnable_or_blocked_threads_in_domain(const struct domain *domain) {
  size_t count = 0;
  for (size_t i = 0; i < thread_slot_limit; ++i) {
    if (threads[i].domain == domain && (threads[i].state == THREAD_RUNNABLE || threads[i].state == THREAD_BLOCKED)) {
      ++count;
    }
  }
  return count;
}

void cell_wake_vfork_parent_of(int child_id) {
  size_t cursor = 0;
  struct thread *thread;
  while ((thread = cell_next_waiter(WAIT_VFORK, &cursor))) {
    if (thread->wait.target == child_id) {
      cell_finish_wait(thread, pidns_local(pidns_active(thread->domain), child_id));
    }
  }
}

int cell_sleep_current(uint64_t timeout_ticks, struct trap_frame *frame) {
  if (cell_current_thread_internal() == NULL || cell_current_domain_internal() == NULL) { return -EINVAL; }
  if (timeout_ticks == 0) { return 0; }
  return cell_block_current_on_sleep(cell_uptime_ticks() + timeout_ticks, frame);
}

static void wake_timer_waiters(uint64_t scheduler_ticks) {
  for (size_t i = 0; i < thread_slot_limit; ++i) {
    struct thread *thread = cell_thread_slot(i);
    if (thread->state != THREAD_BLOCKED || !thread->wait.has_deadline || scheduler_ticks < thread->wait.deadline_tick) {
      continue;
    }
    switch (thread->wait.reason) {
    case WAIT_URING: {
      bool ready = uring_poll(&thread->wait.held_file->ring, CELL_POLLIN) != 0;
      int result = thread->wait.uring_submitted;
      cell_finish_wait(thread, result || ready ? result : -62);
      break;
    }
    case WAIT_SLEEP:
      cell_finish_wait(thread, 0);
      break;
    case WAIT_FUTEX:
      cell_finish_wait(thread, -ETIMEDOUT);
      break;
    case WAIT_SEM:
    case WAIT_SIGWAIT:
    case WAIT_PIPE:
      cell_finish_wait(thread, -11);
      break;
    default:
      break;
    }
  }
}

void cell_save_current(const struct trap_frame *frame) {
  struct thread *current_thread = cell_current_thread_internal();
  if (current_thread == NULL) { return; }
  current_thread->tf = *frame;
  arch_save_context(&current_thread->context);
}

static void restore_thread(struct thread *thread, struct trap_frame *frame) {
  vmm_install_user(cell_domain_as(thread->domain));
  arch_restore_context(&thread->context);
  *frame = thread->tf;
  if (thread->rseq_addr && !cell_rseq_resume(thread, frame, false)) {
    thread->rseq_addr = 0;
    cell_terminate_current(11, frame);
  }
}

static void cleanup_reaped_current_domain(struct domain *old_domain, struct thread *next) {
  if (old_domain == NULL || old_domain == next->domain || !old_domain->zombie || old_domain->parent_id != 0) { return; }
  for (size_t i = 0; i < thread_slot_limit; ++i) {
    struct thread *thread = cell_thread_slot(i);
    if (thread != NULL && thread->domain == old_domain && thread->running_cpu >= 0) { return; }
  }
  cell_destroy_domain(old_domain);
}

static void schedule(struct trap_frame *frame, bool saved) {
  uint32_t cpu = smp_current_cpu();
  struct thread *current_thread = cell_current_thread_internal();
  struct domain *old_domain = current_thread == NULL ? NULL : current_thread->domain;
  if (old_domain && old_domain->stop_signal && !old_domain->zombie) {
    if (!saved) cell_save_current(frame);
    saved = true;
    cell_account_mode(CPU_SYSTEM);
    current_thread->running_cpu = -1;
    smp_set_current_thread_slot(cpu, NULL);
    cell_complete_group_stop(old_domain);
    current_thread = NULL;
    old_domain = NULL;
  }
  size_t start = current_thread == NULL ? 0 : (size_t)(current_thread - threads) + 1;
  for (;;) {
    bool pending = false, eligible = false;
    size_t slot = start;
    for (size_t n = 0; n < thread_slot_limit; ++n) {
      if (slot >= thread_slot_limit) { slot = 0; }
      struct thread *candidate = &threads[slot++];
      if (candidate->state == THREAD_BLOCKED) { pending = true; }
      if (candidate->state != THREAD_RUNNABLE) { continue; }
      if (candidate->domain->stop_signal || !(candidate->affinity & (1ull << cpu)) ||
          (candidate->running_cpu >= 0 && candidate->running_cpu != (int)cpu)) {
        pending = true;
        continue;
      }
      // Accumulate one to forty shares per round. Even the lowest
      // priority receives a quantum when competing for a single CPU.
      eligible = true;
      candidate->sched_credit += 20 - candidate->nice;
      if (candidate->sched_credit < 40) { continue; }
      candidate->sched_credit -= 40;
      if (candidate == current_thread && candidate->running_cpu == (int)cpu && !saved) { return; }
      if (!saved) { cell_save_current(frame); }
      if (current_thread != NULL && current_thread->running_cpu == (int)cpu) { current_thread->running_cpu = -1; }
      cell_account_mode(CPU_SYSTEM);
      if (candidate != current_thread) {
        ++candidate->switches;
        cell_note_switch();
      }
      smp_set_current_thread_slot(cpu, candidate);
      candidate->running_cpu = (int)cpu;
      cleanup_reaped_current_domain(old_domain, candidate);
      restore_thread(candidate, frame);
      return;
    }
    if (eligible) { continue; }
    if (!pending) { break; }
    if (!saved) {
      cell_save_current(frame);
      saved = true;
    }
    cell_account_mode(CPU_IDLE);
    // If a sole runnable task just moved its mask off this CPU, publish
    // its saved context before waiting for work on the old CPU.
    if (current_thread && current_thread->running_cpu == (int)cpu && !(current_thread->affinity & (1ull << cpu))) {
      current_thread->running_cpu = -1;
      smp_set_current_thread_slot(cpu, NULL);
      current_thread = NULL;
      old_domain = NULL;
      smp_notify();
    }
    smp_set_scheduler_waiting(cpu, true);
#ifdef __wasm__
    if (current_thread && current_thread->running_cpu == (int)cpu) { current_thread->running_cpu = -1; }
    smp_set_current_thread_slot(cpu, NULL);
    return;
#else
    smp_kernel_unlock();
    smp_wait_for_irq();
    smp_kernel_lock();
    smp_set_scheduler_waiting(cpu, false);
#endif
  }
  kprintf("[kernel] no runnable threads\n");
  arch_poweroff();
}

void cell_schedule(struct trap_frame *frame) {
  schedule(frame, false);
}

#ifdef __wasm__
void cell_resume_scheduler(struct trap_frame *frame) {
  smp_set_scheduler_waiting(smp_current_cpu(), false);
  schedule(frame, true);
}
#endif

void cell_timer_tick(struct trap_frame *frame, bool from_lower_el) {
  uint32_t cpu = smp_current_cpu();
  cell_account_mode(from_lower_el ? CPU_SYSTEM : CPU_IDLE);
  uint64_t ticks = cell_account_tick(cpu);
  if (cpu == 0) {
    cell_expire_real_timers(ticks);
    cell_expire_timers();
    wake_timer_waiters(ticks);
    net_poll();
    cell_socket_timer_tick(ticks);
    cell_wake_poll_waiters_internal();
  }
  struct thread *current = cell_current_thread_internal();
  if (current == NULL || current->domain == NULL) { return; }
  if (!from_lower_el) { return; }
  struct domain *domain = current->domain;
  if (cell_charge_cpu_budget(domain)) {
    kprintf("[kernel] domain %d exceeded CPU budget -> killed\n", domain->id);
    cell_exit_group_current(137, frame);
  } else if (!cell_deliver_pending_signals_current(frame)) {
    cell_schedule(frame);
  }
  cell_account_mode(cell_scheduler_waiting_for_interrupt() ? CPU_IDLE : CPU_USER);
}
