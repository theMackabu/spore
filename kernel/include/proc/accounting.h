#pragma once

#include <stdint.h>

struct domain;

enum cpu_mode { CPU_IDLE, CPU_USER, CPU_SYSTEM };
struct cpu_time {
  uint64_t user_ns, system_ns;
};
static inline uint64_t cpu_total_ns(struct cpu_time cpu) {
  return cpu.user_ns + cpu.system_ns;
}
void cell_account_mode(enum cpu_mode mode);
uint64_t cell_cpu_system_ticks(uint32_t cpu);
uint64_t cell_timer_interrupts(uint32_t cpu);
uint64_t cell_context_switches(void);
void cell_note_switch(void);

struct resource_usage {
  uint64_t user_us, system_us, peak_pages, minor_faults, major_faults;
};

struct resource_usage cell_process_usage(const struct domain *domain);
void cell_merge_usage(struct resource_usage *total, const struct resource_usage *usage);
uint64_t cell_uptime_ticks(void);
uint64_t cell_uptime_us(void);
uint64_t cell_cpu_busy_ticks(uint32_t cpu);
uint64_t cell_cpu_idle_ticks(uint32_t cpu);
void cell_loadavg_scaled(uint64_t out[3]);
uint64_t cell_boot_epoch_seconds(void);
void cell_set_boot_epoch(uint64_t epoch_sec);
uint64_t cell_realtime_seconds(void);
int cell_set_budget(int domain_id, uint64_t ticks);
