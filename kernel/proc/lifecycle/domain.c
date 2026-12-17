#include "proc/domain.h"
#include "fs/mount_namespace.h"
#include "lib/kstr.h"
#include "lib/mem.h"
#include "mm/pmm.h"
#include "mm/table.h"
#include "net/namespace.h"
#include "proc/accounting.h"
#include "proc/fd.h"
#include "proc/ipc_namespace.h"
#include "proc/landlock.h"
#include "proc/limits.h"
#include "proc/memory.h"
#include "proc/pid_namespace.h"
#include "proc/process.h"
#include "proc/seccomp.h"
#include "proc/thread.h"
#include "proc/user_namespace.h"
#include "proc/uts.h"
#include "tty/tty.h"

enum {
  EPERM = 1,
  ESRCH = 3,
  EINVAL = 22,
};

static struct domain *domains;
static size_t domain_capacity;
static size_t domain_slot_limit;
static int last_task_id;
static bool task_ids_wrapped;

bool cell_domain_reset(size_t capacity) {
  if (capacity == 0 || capacity > MAX_DOMAINS) { return false; }
  if (domains == NULL || domain_capacity != capacity) {
    domains = table_alloc(capacity, sizeof(*domains));
    if (domains == NULL) { return false; }
    domain_capacity = capacity;
  } else {
    kmemset(domains, 0, domain_capacity * sizeof(*domains));
  }
  domain_slot_limit = 0;
  last_task_id = 0;
  task_ids_wrapped = false;
  return true;
}

size_t cell_domain_slot_limit(void) {
  return domain_slot_limit;
}

struct domain *cell_domain_slot(size_t index) {
  return index < domain_capacity ? &domains[index] : NULL;
}

uint32_t cell_last_task_id(void) {
  return (uint32_t)last_task_id;
}

struct domain *cell_find_domain(int id) {
  for (size_t i = 0; i < domain_slot_limit; ++i) {
    if (domains[i].used && domains[i].id == id) { return &domains[i]; }
  }
  return NULL;
}

static bool task_id_in_use(int id) {
  for (size_t i = 0; i < domain_slot_limit; ++i) {
    const struct domain *d = &domains[i];
    if (d->used && (d->id == id || d->pgrp_id == id || d->session_id == id)) { return true; }
  }
  return cell_find_thread(id) != NULL;
}

int cell_new_task_id(void) {
  do {
    if (last_task_id == INT32_MAX) {
      last_task_id = 0;
      task_ids_wrapped = true;
    }
    ++last_task_id;
  } while (task_ids_wrapped && task_id_in_use(last_task_id));
  return last_task_id;
}

struct thread *cell_alloc_process(void) {
  for (size_t i = 0; i < domain_capacity; ++i) {
    if (!domains[i].used) {
      kmemset(&domains[i], 0, sizeof(domains[i]));
      if (i == domain_slot_limit) { ++domain_slot_limit; }
      domains[i].used = true;
      domains[i].exit_signal = 17;
      domains[i].umask = 0022;
      domains[i].memlock_soft = domains[i].memlock_hard = 8 * 1024 * 1024;
      domains[i].fsize_soft = domains[i].fsize_hard = UINT64_MAX;
      domains[i].nofile_soft = domains[i].nofile_hard = MAX_FDS;
      domains[i].id = cell_new_task_id();
      domains[i].pgrp_id = domains[i].id;
      domains[i].session_id = domains[i].id;
      domains[i].start_ticks = cell_uptime_ticks();
      copy_cstr(domains[i].name, sizeof(domains[i].name), "?");
      domains[i].cwd[0] = '/';
      domains[i].chroot[0] = '/';
      struct thread *leader = cell_alloc_thread(&domains[i], true);
      if (leader == NULL) { domains[i].used = false; }
      return leader;
    }
  }
  return NULL;
}

void cell_copy_domain_metadata(struct domain *dst, const struct domain *src) {
  dst->cwd_covered_mount = src->cwd_covered_mount;
  kmemcpy(dst->cwd, src->cwd, sizeof(dst->cwd));
  kmemcpy(dst->chroot, src->chroot, sizeof(dst->chroot));
  kmemcpy(dst->name, src->name, sizeof(dst->name));
  kmemcpy(dst->exec_path, src->exec_path, sizeof(dst->exec_path));
  kmemcpy(dst->argv0, src->argv0, sizeof(dst->argv0));
  kmemcpy(dst->cmdline, src->cmdline, sizeof(dst->cmdline));
  dst->child_pid_ns = pidns_retain(src->child_pid_ns);
  dst->pgrp_entry = pidns_retain_id(src->pgrp_entry);
  dst->session_entry = pidns_retain_id(src->session_entry);
  dst->parent_tid = cell_current_tid();
  dst->user_ns = userns_retain(src->user_ns);
  dst->mount_ns = mountns_retain(src->mount_ns);
  dst->net_ns = netns_retain(src->net_ns);
  dst->ipc_ns = ipcns_retain(src->ipc_ns);
  dst->uts = uts_retain(src->uts);
  dst->landlock = landlock_retain(src->landlock);
  dst->filter = seccomp_inherit(src->filter);
  dst->caps = cell_policy_retain(src->caps);
  dst->budget = src->budget;
  dst->memlock_soft = src->memlock_soft;
  dst->memlock_hard = src->memlock_hard;
  dst->fsize_soft = src->fsize_soft;
  dst->fsize_hard = src->fsize_hard;
  dst->nofile_soft = src->nofile_soft;
  dst->nofile_hard = src->nofile_hard;
  dst->umask = src->umask;
  dst->uid = src->uid;
  dst->euid = src->euid;
  dst->gid = src->gid;
  dst->egid = src->egid;
  dst->saved_uid = src->saved_uid;
  dst->saved_gid = src->saved_gid;
  dst->group_count = src->group_count;
  kmemcpy(dst->groups, src->groups, src->group_count * sizeof(src->groups[0]));
  dst->pgrp_id = src->pgrp_id;
  dst->nondumpable = src->nondumpable;
  dst->oom_score_adj = src->oom_score_adj;
  dst->session_id = src->session_id;
  dst->controlling_tty = src->controlling_tty;
  kmemcpy(dst->signal_actions, src->signal_actions, sizeof(dst->signal_actions));
  dst->start_ticks = cell_uptime_ticks();
  dst->cpu_time = (struct cpu_time){0};
}

void cell_destroy_domain(struct domain *domain) {
  ipc_sem_exit(domain);
  cell_delete_timers(domain);
  cell_pidfd_reap(domain);
  for (size_t i = 0, limit = cell_thread_slot_limit(); i < limit; ++i) {
    struct thread *thread = cell_thread_slot(i);
    if (thread != NULL && thread->domain == domain) {
      cell_perf_exit(thread);
      cell_free_signals(&thread->queued_signals);
      cell_trace_unlink(thread);
      cell_clear_wait(thread);
      pidns_drop_id(thread->pid_entry);
      thread->pid_entry = NULL;
      thread->state = THREAD_UNUSED;
      thread->running_cpu = -1;
      thread->domain = NULL;
    }
  }
  cell_free_signals(&domain->queued_signals);
  cell_free_parent_notifications(domain);
  cell_close_all_fds(domain);
  cell_mm_release(domain->mm);
  domain->mm = NULL;
  userns_release(domain->user_ns);
  domain->user_ns = NULL;
  mountns_release(domain->mount_ns);
  domain->mount_ns = NULL;
  pidns_drop_id(domain->pid_entry);
  pidns_drop_id(domain->session_entry);
  pidns_drop_id(domain->pgrp_entry);
  pidns_release(domain->child_pid_ns);
  domain->pid_entry = domain->session_entry = domain->pgrp_entry = NULL;
  domain->child_pid_ns = NULL;
  netns_release(domain->net_ns);
  domain->net_ns = NULL;
  ipcns_release(domain->ipc_ns);
  domain->ipc_ns = NULL;
  uts_release(domain->uts);
  domain->uts = NULL;
  landlock_release(domain->landlock);
  domain->landlock = NULL;
  seccomp_release(domain->filter);
  domain->filter = NULL;
  cell_policy_release(domain->caps);
  domain->caps = NULL;
  domain->used = false;
  domain->zombie = false;
  domain->refcount = 0;
}

void cell_set_domain_identity(struct domain *domain, const char *path, const char *const argv[], uint64_t argc) {
  if (domain == NULL) { return; }
  const char *argv0 = argc > 0 && argv != NULL && argv[0] != NULL && argv[0][0] != '\0' ? argv[0] : path;
  copy_cstr(domain->exec_path, sizeof(domain->exec_path), path == NULL ? "" : path);
  copy_cstr(domain->argv0, sizeof(domain->argv0), argv0 == NULL ? "" : argv0);
  copy_cstr(domain->name, sizeof(domain->name), base_name(argv0 == NULL || argv0[0] == '\0' ? path : argv0));
  domain->cmdline[0] = '\0';
  size_t len = 0;
  for (uint64_t i = 0; i < argc && argv != NULL && argv[i] != NULL; ++i) {
    if (i != 0 && len + 1 < sizeof(domain->cmdline)) { domain->cmdline[len++] = ' '; }
    const char *arg = argv[i];
    while (*arg != '\0' && len + 1 < sizeof(domain->cmdline)) {
      domain->cmdline[len++] = *arg++;
    }
  }
  if (len == 0) {
    copy_cstr(domain->cmdline, sizeof(domain->cmdline), domain->argv0);
  } else {
    domain->cmdline[len] = '\0';
  }
}

int cell_current_pid(void) {
  struct domain *domain = cell_current_domain_internal();
  return domain == NULL ? 0 : domain->id;
}

int cell_current_ppid(void) {
  struct domain *domain = cell_current_domain_internal();
  return domain == NULL ? 0 : domain->parent_id;
}

const char *cell_current_name(void) {
  const struct thread *t = cell_current_thread_internal();
  if (!t || !t->domain) { return "-"; }
  return t->tid == t->domain->id ? t->domain->name : t->comm;
}

void cell_set_current_name(const char *name) {
  struct thread *t = cell_current_thread_internal();
  if (!t || !t->domain) { return; }
  if (t->tid == t->domain->id) {
    copy_cstr(t->domain->name, sizeof(t->domain->name), name);
  } else {
    copy_cstr(t->comm, sizeof(t->comm), name);
  }
}

int cell_getpgid(int pid) {
  struct domain *domain =
    pid == 0 ? cell_current_domain_internal() : cell_find_domain(pidns_global(pidns_current(), pid));
  return domain == NULL ? -ESRCH : pidns_self_view(domain->pgrp_id);
}

int cell_setpgid(int pid, int pgid) {
  struct domain *current = cell_current_domain_internal();
  if (current == NULL) { return -ESRCH; }
  struct domain *target = pid == 0 ? current : cell_find_domain(pidns_global(pidns_current(), pid));
  if (target == NULL) { return -ESRCH; }
  if (target != current && target->parent_id != current->id) { return -EPERM; }
  if (pgid < 0) { return -EINVAL; }
  pgid = pgid ? pidns_global(pidns_current(), pgid) : target->id;
  if (!pgid) { return -EPERM; }
  if (pidns_current()) {
    if (target->session_id != current->session_id || target->session_id == target->id) { return -EPERM; }
    if (pgid != target->id) {
      bool found = false;
      for (size_t i = 0; i < cell_domain_slot_limit(); ++i) {
        const struct domain *member = cell_domain_slot(i);
        if (member->used && member->session_id == current->session_id && member->pgrp_id == pgid) {
          found = true;
          break;
        }
      }
      if (!found) { return -EPERM; }
    }
  }
  struct pid_entry *id = pidns_hold_id(pidns_current(), pgid);
  pidns_drop_id(target->pgrp_entry);
  target->pgrp_entry = id;
  target->pgrp_id = pgid;
  return 0;
}

int cell_getsid(int pid) {
  struct domain *domain =
    pid == 0 ? cell_current_domain_internal() : cell_find_domain(pidns_global(pidns_current(), pid));
  return domain == NULL ? -ESRCH : pidns_self_view(domain->session_id);
}

int cell_setsid_current(void) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL) { return -ESRCH; }
  if (domain->pgrp_id == domain->id) { return -EPERM; }
  pidns_drop_id(domain->session_entry);
  pidns_drop_id(domain->pgrp_entry);
  domain->pgrp_entry = pidns_hold_id(pidns_current(), domain->id);
  domain->session_entry = pidns_hold_id(pidns_current(), domain->id);
  domain->session_id = domain->id;
  domain->controlling_tty = 0;
  domain->pgrp_id = domain->id;
  return pidns_self_view(domain->session_id);
}

uint16_t cell_creation_mode(uint32_t mode) {
  return (uint16_t)(mode & 07777u & ~cell_current_domain_internal()->umask);
}

uint16_t cell_set_umask(uint32_t mask) {
  struct domain *domain = cell_current_domain_internal();
  uint16_t old = domain->umask;
  domain->umask = mask & 0777;
  return old;
}

uint32_t cell_current_uid(void) {
  struct domain *domain = cell_current_domain_internal();
  return domain == NULL ? 0 : domain->uid;
}

uint32_t cell_current_euid(void) {
  struct domain *domain = cell_current_domain_internal();
  return domain == NULL ? 0 : domain->euid;
}

uint32_t cell_current_gid(void) {
  struct domain *domain = cell_current_domain_internal();
  return domain == NULL ? 0 : domain->gid;
}

uint32_t cell_current_egid(void) {
  struct domain *domain = cell_current_domain_internal();
  return domain == NULL ? 0 : domain->egid;
}

bool cell_in_group(uint32_t gid) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL) { return false; }
  if (gid == cell_current_fsgid()) { return true; }
  for (unsigned i = 0; i < domain->group_count; ++i) {
    if (domain->groups[i] == gid) { return true; }
  }
  return false;
}

static bool held_id(uint32_t id, uint32_t real, uint32_t effective, uint32_t saved) {
  return id == UINT32_MAX || id == real || id == effective || id == saved;
}

uint32_t cell_current_fsuid(void) {
  return cell_current_thread_internal()->fsuid;
}
uint32_t cell_current_fsgid(void) {
  return cell_current_thread_internal()->fsgid;
}

uint32_t cell_setfsid(bool group, uint32_t id) {
  struct thread *t = cell_current_thread_internal();
  const struct domain *d = t->domain;
  uint32_t *current = group ? &t->fsgid : &t->fsuid;
  uint32_t old = userns_visible(d->user_ns, group, *current);
  if (id == UINT32_MAX || !userns_translate(d->user_ns, group, id, &id)) { return old; }
  if ((group ? held_id(id, d->gid, d->egid, d->saved_gid) : held_id(id, d->uid, d->euid, d->saved_uid)) ||
      cell_capable(group ? CAP_SETGID : CAP_SETUID)) {
    if (!group && *current != id) {
      const uint32_t fs_caps = (1u << CAP_CHOWN) | (1u << CAP_DAC_OVERRIDE) | (1u << CAP_DAC_READ_SEARCH) |
                               (1u << CAP_FOWNER) | (1u << CAP_FSETID);
      if (!old) {
        t->capabilities.effective &= ~fs_caps;
      } else if (!userns_visible(d->user_ns, false, id)) {
        t->capabilities.effective |= t->capabilities.permitted & fs_caps;
      }
    }
    *current = id;
  }
  return old;
}

int cell_setres_ids(bool group, uint32_t real, uint32_t effective, uint32_t saved) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL) { return -ESRCH; }
  uint32_t *real_id = group ? &domain->gid : &domain->uid;
  uint32_t *effective_id = group ? &domain->egid : &domain->euid;
  uint32_t *saved_id = group ? &domain->saved_gid : &domain->saved_uid;
  uint32_t old_euid = domain->euid;
  bool had_root = !domain->uid || !domain->euid || !domain->saved_uid;
  if (!cell_capable(group ? CAP_SETGID : CAP_SETUID) &&
      (!held_id(real, *real_id, *effective_id, *saved_id) || !held_id(effective, *real_id, *effective_id, *saved_id) ||
       !held_id(saved, *real_id, *effective_id, *saved_id))) {
    return -EPERM;
  }
  if (effective != UINT32_MAX && effective != *effective_id) {
    for (size_t i = 0; i < cell_thread_slot_limit(); ++i) {
      struct thread *t = cell_thread_slot(i);
      if (t && t->domain == domain) { t->parent_death_signal = 0; }
    }
  }
  if (real != UINT32_MAX) { *real_id = real; }
  if (effective != UINT32_MAX) { *effective_id = effective; }
  if (saved != UINT32_MAX) { *saved_id = saved; }
  for (size_t i = 0; i < cell_thread_slot_limit(); ++i) {
    struct thread *t = cell_thread_slot(i);
    if (!t || t->domain != domain) { continue; }
    if (group) {
      t->fsgid = *effective_id;
    } else {
      t->fsuid = *effective_id;
    }
  }
  if (!group) { cell_caps_after_setuid(domain, old_euid, had_root); }
  return 0;
}

int cell_setuid_current(uint32_t uid) {
  if (uid == UINT32_MAX) { return -EINVAL; }
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL) { return -ESRCH; }
  if (!cell_capable(CAP_SETUID) && uid != domain->uid && uid != domain->saved_uid) { return -EPERM; }
  if (cell_capable(CAP_SETUID)) { return cell_setres_ids(false, uid, uid, uid); }
  return cell_setres_ids(false, UINT32_MAX, uid, UINT32_MAX);
}

int cell_setgid_current(uint32_t gid) {
  if (gid == UINT32_MAX) { return -EINVAL; }
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL) { return -ESRCH; }
  if (!cell_capable(CAP_SETGID) && gid != domain->gid && gid != domain->saved_gid) { return -EPERM; }
  if (cell_capable(CAP_SETGID)) { return cell_setres_ids(true, gid, gid, gid); }
  return cell_setres_ids(true, UINT32_MAX, gid, UINT32_MAX);
}

void cell_apply_exec_creds(uint32_t mode, uint32_t uid, uint32_t gid) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL) { return; }
  if (mode & 06000u) { cell_current_thread_internal()->parent_death_signal = 0; }
  if ((mode & 04000u) != 0) { domain->euid = uid; }
  if ((mode & 02000u) != 0) { domain->egid = gid; }
  domain->nondumpable = domain->uid != domain->euid || domain->gid != domain->egid;
  domain->saved_uid = domain->euid;
  domain->saved_gid = domain->egid;
  cell_current_thread_internal()->fsuid = domain->euid;
  cell_current_thread_internal()->fsgid = domain->egid;
  cell_caps_after_exec(domain);
}

const char *cell_current_cwd(void) {
  struct domain *domain = cell_current_domain_internal();
  return domain == NULL ? "/" : domain->cwd;
}

bool cell_set_cwd(const char *path) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL || path == NULL || path[0] != '/') { return false; }
  size_t len = kstrlen(path);
  if (len >= sizeof(domain->cwd)) { return false; }
  domain->cwd_covered_mount = 0;
  kmemcpy(domain->cwd, path, len + 1);
  return true;
}

const char *cell_current_chroot(void) {
  struct domain *domain = cell_current_domain_internal();
  return domain == NULL ? "/" : domain->chroot;
}

bool cell_set_chroot(const char *path) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL || path == NULL || path[0] != '/') { return false; }
  size_t len = kstrlen(path);
  if (len >= sizeof(domain->chroot)) { return false; }
  kmemcpy(domain->chroot, path, len + 1);
  return true;
}

void cell_note_unsupported_syscall(uint64_t nr) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL) { return; }
  ++domain->unsupported_syscalls;
  domain->last_unsupported_syscall = nr;
}

void cell_note_unsupported_ioctl(uint64_t request) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL) { return; }
  ++domain->unsupported_ioctls;
  domain->last_unsupported_ioctl = request;
}
