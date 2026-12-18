#include "proc/accounting.h"
#include "accounting_internal.h"
#include "arch/clock.h"
#include "arch/smp.h"
#include "lib/kprintf.h"
#include "lib/mem.h"
#include "proc/domain.h"
#include "proc/memory.h"
#include "proc/thread.h"

static struct {
  uint64_t stamp, interrupts;
  uint64_t ns[3];
  enum cpu_mode mode;
} cpu_usage[SPORE_BOOT_CPU_MAX];

static uint64_t switches;
static uint64_t boot_epoch_sec;
static uint64_t loadavg_scaled[3];
static uint64_t next_loadavg_tick;

enum {
  LOADAVG_FSHIFT = 11,
  LOADAVG_FSCALE = 1u << LOADAVG_FSHIFT,
  LOADAVG_INTERVAL_TICKS = 5 * 100,
  LOADAVG_EXP_1 = 1884,
  LOADAVG_EXP_5 = 2014,
  LOADAVG_EXP_15 = 2037,
};

static uint64_t runnable_thread_count(void) {
  uint64_t count = 0;
  for (size_t i = 0, limit = cell_thread_slot_limit(); i < limit; ++i) {
    struct thread *thread = cell_thread_slot(i);
    if (thread != NULL && thread->domain != NULL && thread->state == THREAD_RUNNABLE && !thread->domain->stop_signal) {
      ++count;
    }
  }
  return count;
}

static uint64_t loadavg_step(uint64_t old, uint64_t active, uint64_t exp) {
  return (old * exp + active * LOADAVG_FSCALE * (LOADAVG_FSCALE - exp)) >> LOADAVG_FSHIFT;
}

static void update_loadavg(uint64_t scheduler_ticks) {
  if (next_loadavg_tick == 0) { next_loadavg_tick = LOADAVG_INTERVAL_TICKS; }
  if (scheduler_ticks < next_loadavg_tick) { return; }
  uint64_t active = runnable_thread_count();
  while (scheduler_ticks >= next_loadavg_tick) {
    loadavg_scaled[0] = loadavg_step(loadavg_scaled[0], active, LOADAVG_EXP_1);
    loadavg_scaled[1] = loadavg_step(loadavg_scaled[1], active, LOADAVG_EXP_5);
    loadavg_scaled[2] = loadavg_step(loadavg_scaled[2], active, LOADAVG_EXP_15);
    next_loadavg_tick += LOADAVG_INTERVAL_TICKS;
  }
}

void cell_accounting_reset(void) {
  kmemset(cpu_usage, 0, sizeof(cpu_usage));
  switches = 0;
  loadavg_scaled[0] = 0;
  loadavg_scaled[1] = 0;
  loadavg_scaled[2] = 0;
  next_loadavg_tick = LOADAVG_INTERVAL_TICKS;
}

// All transitions run under the kernel lock. Charge the outgoing task before
// changing the CPU slot, and leave the scheduler's interrupt wait uncharged.
void cell_account_mode(enum cpu_mode next) {
  uint32_t id = smp_current_cpu();
  typeof(cpu_usage[0]) *cpu = &cpu_usage[id];
  uint64_t count = arch_counter_value(), freq = arch_counter_frequency();
  uint64_t now = count / freq * 1000000000ULL + (count % freq) * 1000000000ULL / freq;
  uint64_t elapsed = cpu->stamp && now >= cpu->stamp ? now - cpu->stamp : 0;
  enum cpu_mode mode = cpu->mode;
  cpu->ns[mode] += elapsed;
  cpu->stamp = now;
  cpu->mode = next;
  struct thread *t = cell_current_thread_internal();
  if (!t || !t->domain || mode == CPU_IDLE) { return; }
  if (mode == CPU_USER) {
    t->cpu_time.user_ns += elapsed;
    t->domain->cpu_time.user_ns += elapsed;
  } else {
    t->cpu_time.system_ns += elapsed;
    t->domain->cpu_time.system_ns += elapsed;
  }
}

uint64_t cell_timer_interrupts(uint32_t cpu) {
  return cpu_usage[cpu].interrupts;
}
uint64_t cell_context_switches(void) {
  return switches;
}
void cell_note_switch(void) {
  ++switches;
}

uint64_t cell_account_tick(uint32_t cpu) {
  ++cpu_usage[cpu].interrupts;
  uint64_t now = cell_uptime_ticks();
  if (!cpu) { update_loadavg(now); }
  return now;
}

bool cell_charge_cpu_budget(struct domain *domain) {
  if (!domain->budget.max_ticks || !domain->budget.remaining_ticks) { return false; }
  return --domain->budget.remaining_ticks == 0;
}

void cell_set_boot_epoch(uint64_t epoch_sec) {
  boot_epoch_sec = epoch_sec;
}

uint64_t cell_realtime_seconds(void) {
  return boot_epoch_sec + cell_uptime_ticks() / 100;
}

uint64_t cell_cpu_busy_ticks(uint32_t cpu) {
  return cpu < smp_present_cpu_count() ? cpu_usage[cpu].ns[CPU_USER] / 10000000 : 0;
}

uint64_t cell_cpu_system_ticks(uint32_t cpu) {
  return cpu < smp_present_cpu_count() ? cpu_usage[cpu].ns[CPU_SYSTEM] / 10000000 : 0;
}

uint64_t cell_cpu_idle_ticks(uint32_t cpu) {
  return cpu < smp_present_cpu_count() ? cpu_usage[cpu].ns[CPU_IDLE] / 10000000 : 0;
}

void cell_loadavg_scaled(uint64_t out[3]) {
  if (out == NULL) { return; }
  out[0] = loadavg_scaled[0];
  out[1] = loadavg_scaled[1];
  out[2] = loadavg_scaled[2];
}

uint64_t cell_boot_epoch_seconds(void) {
  return boot_epoch_sec;
}

struct resource_usage cell_process_usage(const struct domain *domain) {
  const struct user_address_space *as = cell_domain_as_const(domain);
  uint64_t peak = domain->previous_peak_rss;
  if (as && as->peak_resident_pages > peak) { peak = as->peak_resident_pages; }
  return (struct resource_usage){.user_us = domain->cpu_time.user_ns / 1000,
                                 .system_us = domain->cpu_time.system_ns / 1000,
                                 .peak_pages = peak,
                                 .minor_faults = domain->minor_faults,
                                 .major_faults = domain->major_faults};
}

void cell_merge_usage(struct resource_usage *total, const struct resource_usage *usage) {
  total->user_us += usage->user_us;
  total->system_us += usage->system_us;
  total->minor_faults += usage->minor_faults;
  total->major_faults += usage->major_faults;
  if (usage->peak_pages > total->peak_pages) { total->peak_pages = usage->peak_pages; }
}

int cell_set_budget(int domain_id, uint64_t ticks) {
  struct domain *domain = domain_id == 0 ? cell_current_domain_internal() : cell_find_domain(domain_id);
  if (domain == NULL) { return -3; }
  domain->budget.max_ticks = ticks;
  domain->budget.remaining_ticks = ticks;
  if (ticks != 0) { kprintf("[kernel] domain %d CPU budget set to %u ticks\n", domain->id, (unsigned)ticks); }
  return 0;
}
