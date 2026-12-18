#pragma once
#include "abi/linux/shared/signal.h"

#include "proc/accounting.h"
#include "proc/fdtable.h"
#include "proc/limits.h"
#include "proc/policy.h"
#include "proc/signal.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct open_file;
struct parent_notifications;
struct process_mm;

constexpr int DOMAIN_GROUP_LIMIT = 32;

struct domain {
  int id;
  int parent_id;
  int parent_tid;
  int pgrp_id;
  int session_id;
  int controlling_tty; // 0 detached, -1 console, positive PTY slot plus one
  uint16_t refcount;
  uint16_t umask;
  bool used;
  bool zombie;
  bool nondumpable;
  bool child_subreaper;
  // Suspension is independent of each thread's I/O or timer wait.
  uint8_t stop_signal, job_event;
  bool stop_complete;
  uint8_t exit_signal;
  int exit_status;
  int term_signal;
  uint32_t uid;
  uint32_t euid;
  uint32_t gid;
  uint32_t egid;
  uint32_t saved_uid;
  uint32_t saved_gid;
  uint32_t groups[DOMAIN_GROUP_LIMIT];
  unsigned group_count;
  uint64_t start_ticks;
  struct cpu_time cpu_time;
  struct resource_usage children_usage;
  struct posix_timer *timers;
  unsigned next_timer;
  uint64_t alarm_deadline;
  uint64_t alarm_interval;
  uint64_t previous_peak_rss;
  uint64_t minor_faults;
  uint64_t major_faults;
  uint64_t unsupported_syscalls;
  uint64_t last_unsupported_syscall;
  uint64_t unsupported_ioctls;
  uint64_t last_unsupported_ioctl;
  struct process_mm *mm;
  struct fd_table files;
  struct open_file *pidfds;
  int oom_score_adj;
  uint64_t io_calls[2], io_chars[2], io_bytes[2];
  uint32_t nofile_soft, nofile_hard;
  uint64_t fsize_soft, fsize_hard;
  uint64_t memlock_soft, memlock_hard;
  char name[32];
  char exec_path[CELL_PATH_MAX];
  char argv0[64];
  char cmdline[160];
  uint64_t cwd_covered_mount;
  char cwd[CELL_PATH_MAX];
  char chroot[CELL_PATH_MAX];
  struct capability_set *caps;
  struct seccomp_filter *filter;
  struct landlock *landlock;
  struct uts_namespace *uts;
  struct mount_namespace *mount_ns;
  struct user_namespace *user_ns;
  struct ipc_namespace *ipc_ns;
  struct net_namespace *net_ns;
  struct pid_namespace *child_pid_ns;
  struct pid_entry *pid_entry, *pgrp_entry, *session_entry;
  struct cpu_budget budget;
  struct signal_action signal_actions[65];
  uint64_t pending_signals;
  struct queued_signal *queued_signals;
  struct siginfo_fields64 pending_child;
  struct parent_notifications *parent_notifications;
  struct trace_target *tracees;
};

static inline struct open_file *cell_file_at(const struct domain *domain, uint64_t fd) {
  return domain ? fd_table_get(&domain->files, fd) : NULL;
}

bool cell_domain_reset(size_t capacity);
size_t cell_domain_slot_limit(void);
uint32_t cell_last_task_id(void);
int cell_new_task_id(void);
void cell_copy_domain_metadata(struct domain *dst, const struct domain *src);
void cell_destroy_domain(struct domain *domain);
void cell_set_domain_identity(struct domain *domain, const char *path, const char *const argv[], uint64_t argc);
int cell_current_pid(void);
int cell_current_ppid(void);
const char *cell_current_name(void);
void cell_set_current_name(const char *name);
uint16_t cell_creation_mode(uint32_t mode);
uint16_t cell_set_umask(uint32_t mask);
uint32_t cell_current_uid(void);
uint32_t cell_current_euid(void);
uint32_t cell_current_gid(void);
uint32_t cell_current_egid(void);
uint32_t cell_current_fsuid(void);
uint32_t cell_current_fsgid(void);
uint32_t cell_setfsid(bool group, uint32_t id);
bool cell_in_group(uint32_t gid);
int cell_setres_ids(bool group, uint32_t real, uint32_t effective, uint32_t saved);
int cell_setuid_current(uint32_t uid);
int cell_setgid_current(uint32_t gid);
void cell_apply_exec_creds(uint32_t mode, uint32_t uid, uint32_t gid);
const char *cell_current_cwd(void);
bool cell_set_cwd(const char *path);
const char *cell_current_chroot(void);
bool cell_set_chroot(const char *path);
int cell_getpgid(int pid);
int cell_setpgid(int pid, int pgid);
int cell_getsid(int pid);
int cell_setsid_current(void);
void cell_note_unsupported_syscall(uint64_t nr);
void cell_note_unsupported_ioctl(uint64_t request);
struct domain *cell_current_domain_internal(void);
struct domain *cell_domain_slot(size_t index);
struct domain *cell_find_domain(int id);
struct thread *cell_alloc_process(void);

void ipc_sem_exit(struct domain *d);
