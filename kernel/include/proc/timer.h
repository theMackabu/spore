#pragma once
#include <stdbool.h>
#include <stdint.h>

struct domain;
struct trap_frame;
struct open_file;
struct interval_timer {
  uint64_t deadline, interval;
  int clock, cpu_id;
};

int sys_timerfd_create(int clock, unsigned flags);
int sys_timerfd_settime(int fd, unsigned flags, uint64_t value, uint64_t old);
int sys_timerfd_gettime(int fd, uint64_t value);
bool cell_timerfd_ready(struct open_file *file);
int cell_timerfd_read(int fd, struct open_file *file, uint64_t buf, uint64_t len, struct trap_frame *frame);
void cell_timerfd_close(struct open_file *file);
void cell_expire_timers(void);

int sys_timer_create(int clock, uint64_t event, uint64_t id);
int sys_timer_settime(int id, unsigned flags, uint64_t addr, uint64_t old);
int sys_timer_gettime(int id, uint64_t addr);
int sys_timer_getoverrun(int id);
int sys_timer_delete(int id);
void cell_delete_timers(struct domain *domain);
void cell_timer_delivered(struct domain *domain, int id, unsigned overrun);
