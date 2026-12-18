#include "abi/linux/shared/open.h"
#include "exec/stack.h"
#include "fs/mount_namespace.h"
#include "fs/procfs.h"
#include "proc/pid_namespace.h"
#include "stream.h"

#include "arch/cpuinfo.h"
#include "arch/smp.h"
#include "fs/procfs_format.h"
#include "lib/kprintf.h"
#include "lib/kstr.h"
#include "lib/mem.h"
#include "lib/random.h"
#include "mm/pmm.h"
#include "mm/table.h"
#include "proc/accounting.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/info.h"
#include "proc/memory.h"
#include "proc/thread.h"
#include "proc/user_namespace.h"
#include "proc/uts.h"
#include "text.h"
#include "tty/pty.h"
#include "tty/tty.h"

#include <stddef.h>

#define STRINGIFY_VERSION_PART(n) #n
#define VERSION_PART(n) STRINGIFY_VERSION_PART(n)
#define CLANG_RELEASE                                                                                                  \
  VERSION_PART(__clang_major__) "." VERSION_PART(__clang_minor__) "." VERSION_PART(__clang_patchlevel__)

static char boot_cmdline[4096];
static size_t boot_cmdline_len;

void proc_set_cmdline(const char *args, const char *init_path) {
  if (boot_cmdline_len) { return; }
  if (args) {
    proc_append_str(boot_cmdline, sizeof(boot_cmdline) - 1, &boot_cmdline_len, args);
  } else {
    proc_append_str(boot_cmdline, sizeof(boot_cmdline) - 1, &boot_cmdline_len, "init=");
    proc_append_str(boot_cmdline, sizeof(boot_cmdline) - 1, &boot_cmdline_len, init_path);
  }
  proc_append_char(boot_cmdline, sizeof(boot_cmdline), &boot_cmdline_len, '\n');
}

// One generated sequence per open file description. Readers sharing an
// offset (dup or fork) must also share the bytes that defined that offset.
struct proc_page {
  struct proc_page *next;
  size_t used;
  char data[PAGE_SIZE - sizeof(struct proc_page *) - sizeof(size_t)];
};
struct proc_capture {
  struct proc_page *tail;
  bool failed;
};

void proc_discard_snapshot(struct open_file *file) {
  while (file->proc_snapshot) {
    struct proc_page *page = file->proc_snapshot;
    file->proc_snapshot = page->next;
    table_free(page, 1, sizeof(*page));
  }
}

static int64_t append_snapshot(struct proc_capture *capture, const char *data, size_t len) {
  size_t done = 0;
  while (done < len) {
    struct proc_page *p = capture->tail;
    if (p->used == sizeof(p->data)) {
      p->next = table_alloc(1, sizeof(*p));
      if (!p->next) {
        capture->failed = true;
        return -12;
      }
      capture->tail = p = p->next;
    }
    size_t n = sizeof(p->data) - p->used;
    if (n > len - done) n = len - done;
    kmemcpy(p->data + p->used, data + done, n);
    p->used += n;
    done += n;
  }
  return done;
}

int64_t read_text_device(const struct proc_read *out, const char *text, size_t text_len) {
  if (out->capture) return append_snapshot(out->capture, text, text_len);
  if (out->offset >= text_len) { return 0; }
  size_t chunk = text_len - out->offset;
  if (chunk > out->len) { chunk = out->len; }
  return vmm_copy_to_user(cell_domain_as(out->domain), out->buf, text + out->offset, chunk) ? (int64_t)chunk : -14;
}

// Skip whole records until the requested byte offset, then copy only what fits.
void proc_emit(struct proc_read *cursor, const char *data, size_t size) {
  if (cursor->offset >= size) {
    cursor->offset -= size;
    return;
  }
  int64_t n = read_text_device(cursor, data, size);
  if (n < 0) {
    if (!cursor->copied) { cursor->copied = n; }
    cursor->len = 0;
    return;
  }
  cursor->copied += n;
  cursor->buf += n;
  cursor->len -= n;
  cursor->offset = 0;
}

static const char *thread_state_text(enum thread_state state) {
  switch (state) {
  case THREAD_RUNNABLE:
    return "running";
  case THREAD_STOPPED:
    return "stopped";
  case THREAD_BLOCKED:
    return "blocked";
  case THREAD_ZOMBIE:
    return "zombie";
  case THREAD_UNUSED:
    return "unused";
  }
  return "unknown";
}

static const char *wait_reason_text(enum wait_reason reason) {
  switch (reason) {
  case WAIT_NONE:
    return "-";
  case WAIT_CHILD:
    return "child";
  case WAIT_STDIN:
    return "stdin";
  case WAIT_SOCKET:
    return "socket";
  case WAIT_THREAD:
    return "thread";
  case WAIT_FUTEX:
    return "futex";
  case WAIT_POLL:
    return "poll";
  case WAIT_SLEEP:
    return "sleep";
  case WAIT_VFORK:
    return "vfork";
  case WAIT_FIFO_OPEN:
    return "fifo-open";
  case WAIT_PIPE:
    return "pipe";
  case WAIT_RECVMMSG:
    return "recvmmsg";
  case WAIT_EPOLL:
    return "epoll";
  case WAIT_INOTIFY:
    return "inotify";
  case WAIT_PTY:
    return "pty";
  case WAIT_SIGWAIT:
    return "sigwait";
  case WAIT_SIGNALFD:
    return "signalfd";
  case WAIT_EVENTFD:
    return "eventfd";
  case WAIT_TRACE:
    return "ptrace";
  case WAIT_KMSG:
    return "kmsg";
  case WAIT_URING:
    return "io_uring";
  case WAIT_RECORD_LOCK:
    return "fcntl";
  case WAIT_FLOCK:
    return "flock";
  default:
    return "?";
  }
}

static const char *domain_state_text(const struct domain *domain) {
  enum thread_state state = cell_domain_state(domain);
  return state == THREAD_UNUSED ? "unknown" : thread_state_text(state);
}

static char proc_state_char(enum thread_state state) {
  switch (state) {
  case THREAD_RUNNABLE:
    return 'R';
  case THREAD_STOPPED:
    return 'T';
  case THREAD_BLOCKED:
    return 'S';
  case THREAD_ZOMBIE:
    return 'Z';
  default:
    return '?';
  }
}

static const char *domain_wait_text(const struct domain *domain) {
  if (domain == NULL || domain->zombie) { return "-"; }
  for (size_t i = 0, limit = cell_thread_slot_limit(); i < limit; ++i) {
    struct thread *thread = cell_thread_slot(i);
    if (thread != NULL && thread->domain == domain && thread->state == THREAD_BLOCKED) {
      return wait_reason_text(thread->wait.reason);
    }
  }
  return "-";
}

static int64_t read_procinfo(struct proc_read cursor) {
  char dst[1280];
  size_t cap = sizeof(dst), len = 0;
  proc_append_str(dst, cap, &len,
                  "pid ppid state wait vsz_pages rss_pages minflt majflt cpu_ticks age_ticks budget_remaining "
                  "budget_max unsupported_syscalls last_unsupported_syscall unsupported_ioctls last_unsupported_ioctl "
                  "name exec_path cwd cmdline\n");
  proc_emit(&cursor, dst, len);
  for (size_t i = 0, limit = cell_domain_slot_limit(); cursor.len && i < limit; ++i) {
    len = 0;
    const struct domain *domain = cell_domain_slot(i);
    if (domain == NULL || !domain->used || !pidns_self_view(domain->id)) { continue; }
    struct cell_memory_accounting mem = {0};
    (void)cell_memory_accounting(domain, &mem);
    proc_append_u64(dst, cap, &len, pidns_self_view((uint32_t)domain->id));
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, pidns_self_view((uint32_t)domain->parent_id));
    proc_append_char(dst, cap, &len, ' ');
    proc_append_str(dst, cap, &len, domain_state_text(domain));
    proc_append_char(dst, cap, &len, ' ');
    proc_append_str(dst, cap, &len, domain_wait_text(domain));
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, mem.virtual_pages);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, mem.resident_pages);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, mem.minor_faults);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, mem.major_faults);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, cpu_total_ns(domain->cpu_time) / 10000000);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, cell_uptime_ticks() - domain->start_ticks);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, domain->budget.remaining_ticks);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, domain->budget.max_ticks);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, domain->unsupported_syscalls);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, domain->last_unsupported_syscall);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, domain->unsupported_ioctls);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_u64(dst, cap, &len, domain->last_unsupported_ioctl);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_str(dst, cap, &len, domain->name);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_str(dst, cap, &len, domain->exec_path[0] == '\0' ? "-" : domain->exec_path);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_str(dst, cap, &len, domain->cwd);
    proc_append_char(dst, cap, &len, ' ');
    proc_append_str(dst, cap, &len, domain->cmdline[0] == '\0' ? domain->name : domain->cmdline);
    proc_append_char(dst, cap, &len, '\n');
    proc_emit(&cursor, dst, len);
  }
  return cursor.copied;
}

struct proc_task {
  struct pid_namespace *view;
  const struct domain *domain;
  const struct thread *thread;
};

static const char *task_name(const struct proc_task *task) {
  return task->thread && task->thread->tid != task->domain->id ? task->thread->comm : task->domain->name;
}

static size_t proc_pid_status_text(char *dst, size_t cap, const struct proc_task *task) {
  size_t len = 0;
  const struct domain *domain = task->domain;
  struct cell_memory_accounting mem = {0};
  (void)cell_memory_accounting(domain, &mem);
  proc_append_str(dst, cap, &len, "Name:\t");
  for (const char *p = task_name(task); *p; ++p) {
    if (*p == '\n' || *p == '\\') { proc_append_char(dst, cap, &len, '\\'); }
    proc_append_char(dst, cap, &len, *p == '\n' ? 'n' : *p);
  }
  proc_append_str(dst, cap, &len, "\nUmask:\t0");
  for (int shift = 6; shift >= 0; shift -= 3) {
    proc_append_char(dst, cap, &len, '0' + ((domain->umask >> shift) & 7));
  }
  proc_append_str(dst, cap, &len, "\nState:\t");
  enum thread_state state = task->thread && !domain->stop_signal ? task->thread->state : cell_domain_state(domain);
  const struct thread *thread = task->thread ? task->thread : cell_find_thread(domain->id);
  bool stopped = thread && thread->wait.reason == WAIT_TRACE;
  proc_append_char(dst, cap, &len, stopped ? 't' : proc_state_char(state));
  proc_append_str(dst, cap, &len, " (");
  proc_append_str(dst, cap, &len,
                  stopped                   ? "tracing stop"
                  : state == THREAD_BLOCKED ? "sleeping"
                                            : thread_state_text(state));
  proc_append_str(dst, cap, &len, ")\nTgid:\t");
  proc_append_u64(dst, cap, &len, pidns_local(task->view, (uint32_t)domain->id));
  proc_append_str(dst, cap, &len, "\nPid:\t");
  proc_append_u64(dst, cap, &len, pidns_local(task->view, task->thread ? task->thread->tid : domain->id));
  proc_append_str(dst, cap, &len, "\nThreads:\t");
  proc_append_u64(dst, cap, &len, domain->refcount);
  proc_append_str(dst, cap, &len, "\nPPid:\t");
  proc_append_u64(dst, cap, &len, pidns_local(task->view, (uint32_t)domain->parent_id));
  uint64_t cpus = cell_online_cpus() & (thread ? thread->affinity : UINT64_MAX);
  proc_append_str(dst, cap, &len, "\nCpus_allowed:\t");
  if (cpus >> 32) {
    proc_append_hex_digits(dst, cap, &len, cpus >> 32, 8);
    proc_append_char(dst, cap, &len, ',');
  }
  proc_append_hex_digits(dst, cap, &len, (uint32_t)cpus, 8);
  proc_append_str(dst, cap, &len, "\nCpus_allowed_list:\t");
  bool first = true;
  for (int i = 0; i < 64; ++i) {
    if (!(cpus & (1ull << i))) { continue; }
    if (!first) { proc_append_char(dst, cap, &len, ','); }
    first = false;
    int start = i;
    while (i < 63 && (cpus & (1ull << (i + 1)))) {
      ++i;
    }
    proc_append_u64(dst, cap, &len, start);
    if (i != start) {
      proc_append_char(dst, cap, &len, '-');
      proc_append_u64(dst, cap, &len, i);
    }
  }
  proc_append_str(dst, cap, &len, "\nTracerPid:\t");
  proc_append_u64(dst, cap, &len, thread && thread->trace.parent ? pidns_local(task->view, thread->trace.parent) : 0);
  struct user_namespace *view = cell_current_domain_internal()->user_ns;
  proc_append_str(dst, cap, &len, "\nUid:\t");
  proc_append_u64(dst, cap, &len, userns_visible(view, false, domain->uid));
  proc_append_char(dst, cap, &len, '\t');
  proc_append_u64(dst, cap, &len, userns_visible(view, false, domain->euid));
  proc_append_char(dst, cap, &len, '\t');
  proc_append_u64(dst, cap, &len, userns_visible(view, false, domain->saved_uid));
  proc_append_char(dst, cap, &len, '\t');
  proc_append_u64(dst, cap, &len, userns_visible(view, false, thread ? thread->fsuid : domain->euid));
  proc_append_str(dst, cap, &len, "\nGid:\t");
  proc_append_u64(dst, cap, &len, userns_visible(view, true, domain->gid));
  proc_append_char(dst, cap, &len, '\t');
  proc_append_u64(dst, cap, &len, userns_visible(view, true, domain->egid));
  proc_append_char(dst, cap, &len, '\t');
  proc_append_u64(dst, cap, &len, userns_visible(view, true, domain->saved_gid));
  proc_append_char(dst, cap, &len, '\t');
  proc_append_u64(dst, cap, &len, userns_visible(view, true, thread ? thread->fsgid : domain->egid));
  proc_append_str(dst, cap, &len, "\nGroups:\t");
  for (unsigned i = 0; i < domain->group_count; ++i) {
    if (i) { proc_append_char(dst, cap, &len, ' '); }
    proc_append_u64(dst, cap, &len, userns_visible(view, true, domain->groups[i]));
  }
  proc_append_str(dst, cap, &len, "\nSigPnd:\t");
  proc_append_hex_digits(dst, cap, &len, thread ? thread->pending_signals : 0, 16);
  proc_append_str(dst, cap, &len, "\nShdPnd:\t");
  proc_append_hex_digits(dst, cap, &len, domain->pending_signals, 16);
  proc_append_str(dst, cap, &len, "\nSigBlk:\t");
  proc_append_hex_digits(dst, cap, &len, thread ? thread->signal_mask : 0, 16);
  if (thread) {
    const struct linux_caps *caps = &thread->capabilities;
    proc_append_str(dst, cap, &len, "\nCapInh:\t");
    proc_append_hex_digits(dst, cap, &len, caps->inheritable, 16);
    proc_append_str(dst, cap, &len, "\nCapPrm:\t");
    proc_append_hex_digits(dst, cap, &len, caps->permitted, 16);
    proc_append_str(dst, cap, &len, "\nCapEff:\t");
    proc_append_hex_digits(dst, cap, &len, caps->effective, 16);
    proc_append_str(dst, cap, &len, "\nCapBnd:\t");
    proc_append_hex_digits(dst, cap, &len, caps->bounding, 16);
    proc_append_str(dst, cap, &len, "\nNoNewPrivs:\t");
    proc_append_u64(dst, cap, &len, thread->no_new_privs);
  }
  proc_append_str(dst, cap, &len, "\nSeccomp:\t");
  proc_append_u64(dst, cap, &len, domain->filter ? 2 : 0);
  proc_append_str(dst, cap, &len, "\nVmSize:\t");
  proc_append_u64(dst, cap, &len, mem.virtual_pages * 4);
  proc_append_str(dst, cap, &len, " kB\nVmLck:\t");
  proc_append_u64(dst, cap, &len, vma_locked_bytes(cell_domain_vmas_const(domain)) / 1024);
  proc_append_str(dst, cap, &len, " kB\nVmRSS:\t");
  proc_append_u64(dst, cap, &len, mem.resident_pages * 4);
  proc_append_str(dst, cap, &len, " kB\nVmSizePages:\t");
  proc_append_u64(dst, cap, &len, mem.virtual_pages);
  proc_append_str(dst, cap, &len, "\nVmRSSPages:\t");
  proc_append_u64(dst, cap, &len, mem.resident_pages);
  proc_append_str(dst, cap, &len, "\nMinFlt:\t");
  proc_append_u64(dst, cap, &len, mem.minor_faults);
  proc_append_str(dst, cap, &len, "\nMajFlt:\t");
  proc_append_u64(dst, cap, &len, mem.major_faults);
  proc_append_str(dst, cap, &len, "\nCpuTicks:\t");
  proc_append_u64(dst, cap, &len, cpu_total_ns(task->thread ? task->thread->cpu_time : domain->cpu_time) / 10000000);
  proc_append_str(dst, cap, &len, "\nCwd:\t");
  proc_append_str(dst, cap, &len, domain->cwd);
  proc_append_str(dst, cap, &len, "\nUnsupportedSyscalls:\t");
  proc_append_u64(dst, cap, &len, domain->unsupported_syscalls);
  proc_append_str(dst, cap, &len, "\nLastUnsupportedSyscall:\t");
  proc_append_u64(dst, cap, &len, domain->last_unsupported_syscall);
  proc_append_str(dst, cap, &len, "\nUnsupportedIoctls:\t");
  proc_append_u64(dst, cap, &len, domain->unsupported_ioctls);
  proc_append_str(dst, cap, &len, "\nLastUnsupportedIoctl:\t");
  proc_append_u64(dst, cap, &len, domain->last_unsupported_ioctl);
  proc_append_char(dst, cap, &len, '\n');
  return len;
}

static size_t proc_pid_proc_stat_text(char *dst, size_t cap, const struct proc_task *task) {
  size_t len = 0;
  const struct domain *domain = task->domain;
  struct cell_memory_accounting mem = {0};
  (void)cell_memory_accounting(domain, &mem);
  uint64_t start_time = task->thread ? task->thread->start_ticks : domain->start_ticks;
  struct cpu_time cpu = task->thread ? task->thread->cpu_time : domain->cpu_time;
  proc_append_u64(dst, cap, &len, pidns_local(task->view, task->thread ? task->thread->tid : domain->id));
  proc_append_str(dst, cap, &len, " (");
  proc_append_str(dst, cap, &len, task_name(task));
  proc_append_str(dst, cap, &len, ") ");
  const struct thread *thread = task->thread ? task->thread : cell_find_thread(domain->id);
  enum thread_state state = task->thread && !domain->stop_signal ? task->thread->state : cell_domain_state(domain);
  proc_append_char(dst, cap, &len, thread && thread->wait.reason == WAIT_TRACE ? 't' : proc_state_char(state));
  proc_append_char(dst, cap, &len, ' ');
  proc_append_u64(dst, cap, &len, pidns_local(task->view, (uint32_t)domain->parent_id));
  proc_append_char(dst, cap, &len, ' ');
  proc_append_u64(dst, cap, &len, pidns_local(task->view, domain->pgrp_id));
  proc_append_char(dst, cap, &len, ' ');
  proc_append_u64(dst, cap, &len, pidns_local(task->view, domain->session_id));
  int tty = 0, fg = 0;
  if (domain->controlling_tty < 0) {
    tty = (4 << 8) | 64;
    fg = cell_tty_foreground_pgrp();
  } else if (domain->controlling_tty) {
    tty = cell_pty_stat(domain->controlling_tty - 1, &fg);
  }
  proc_append_char(dst, cap, &len, ' ');
  proc_append_u64(dst, cap, &len, tty);
  proc_append_char(dst, cap, &len, ' ');
  if (fg) {
    proc_append_u64(dst, cap, &len, pidns_local(task->view, fg));
  } else {
    proc_append_str(dst, cap, &len, "-1");
  }
  proc_append_str(dst, cap, &len, " 0 ");
  proc_append_u64(dst, cap, &len, mem.minor_faults);
  proc_append_str(dst, cap, &len, " 0 ");
  proc_append_u64(dst, cap, &len, mem.major_faults);
  proc_append_str(dst, cap, &len, " 0 ");
  proc_append_u64(dst, cap, &len, cpu.user_ns / 10000000);
  proc_append_char(dst, cap, &len, ' ');
  proc_append_u64(dst, cap, &len, cpu.system_ns / 10000000);
  proc_append_char(dst, cap, &len, ' ');
  proc_append_u64(dst, cap, &len, domain->children_usage.user_us / 10000);
  proc_append_char(dst, cap, &len, ' ');
  proc_append_u64(dst, cap, &len, domain->children_usage.system_us / 10000);
  int nice = thread ? thread->nice : 0;
  proc_append_char(dst, cap, &len, ' ');
  proc_append_u64(dst, cap, &len, 20 + nice);
  proc_append_char(dst, cap, &len, ' ');
  if (nice < 0) { proc_append_char(dst, cap, &len, '-'); }
  proc_append_u64(dst, cap, &len, nice < 0 ? -nice : nice);
  proc_append_char(dst, cap, &len, ' ');
  proc_append_u64(dst, cap, &len, domain->refcount);
  proc_append_str(dst, cap, &len, " 0 ");
  proc_append_u64(dst, cap, &len, start_time);
  proc_append_str(dst, cap, &len, " ");
  proc_append_u64(dst, cap, &len, mem.virtual_pages * PAGE_SIZE);
  proc_append_str(dst, cap, &len, " ");
  proc_append_u64(dst, cap, &len, mem.resident_pages);
  proc_append_str(dst, cap, &len, " 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
  return len;
}

static int64_t read_exec_data(struct open_file *file, const struct proc_read *out) {
  const struct domain *target = cell_find_domain(file->node.proc.pid);
  if (target == NULL || target->zombie) { return 0; }
  const struct user_address_space *as = cell_domain_as_const(target);
  if (!as) { return 0; }
  enum ramfs_device kind = file->node.device;
  if (kind != RAMFS_DEV_PROC_PID_CMDLINE && !vfs_proc_may_inspect(target)) { return -13; }
  if (kind == RAMFS_DEV_PROC_PID_AUXV) { return read_text_device(out, (const char *)as->auxv, as->auxv_size); }
  bool env = kind == RAMFS_DEV_PROC_PID_ENVIRON;
  uint64_t start = env ? as->env_start : as->arg_start;
  uint64_t end = env ? as->env_end : as->arg_end;
  if (out->offset >= end - start) { return 0; }
  uint64_t src = start + out->offset;
  uint64_t len = out->len;
  if (len > end - src) { len = end - src; }
  size_t done = 0;
  uint8_t bytes[512];
  while (done < len) {
    size_t chunk = PAGE_SIZE - (src + done) % PAGE_SIZE;
    if (chunk > sizeof(bytes)) { chunk = sizeof(bytes); }
    if (chunk > len - done) { chunk = len - done; }
    if (!vmm_copy_from_user(as, bytes, src + done, chunk)) { break; }
    if (!vmm_copy_to_user(cell_domain_as(out->domain), out->buf + done, bytes, chunk)) {
      if (done == 0) { return -14; }
      break;
    }
    done += chunk;
  }
  return (int64_t)done;
}

static size_t proc_pid_statm_text(char *dst, size_t cap, const struct proc_task *task) {
  size_t len = 0;
  const struct domain *domain = task->domain;
  struct cell_memory_accounting mem = {0};
  (void)cell_memory_accounting(domain, &mem);
  proc_append_u64(dst, cap, &len, mem.virtual_pages);
  proc_append_char(dst, cap, &len, ' ');
  proc_append_u64(dst, cap, &len, mem.resident_pages);
  proc_append_str(dst, cap, &len, " 0 0 0 ");
  proc_append_u64(dst, cap, &len, mem.virtual_pages > mem.resident_pages ? mem.virtual_pages - mem.resident_pages : 0);
  proc_append_str(dst, cap, &len, " 0\n");
  return len;
}

static void limit_column(char *dst, size_t cap, size_t *n, uint64_t value) {
  size_t start = *n;
  if (value == UINT64_MAX) {
    proc_append_str(dst, cap, n, "unlimited");
  } else {
    proc_append_u64(dst, cap, n, value);
  }
  while (*n + 1 < cap && *n - start < 20) {
    proc_append_char(dst, cap, n, ' ');
  }
  proc_append_char(dst, cap, n, ' ');
}

static size_t proc_limits(char *dst, size_t cap, const struct proc_task *task) {
  const struct domain *d = task->domain;
  size_t n = 0;
  const struct {
    const char *name;
    uint64_t soft, hard;
    const char *unit;
  } rows[] = {
    {"Max cpu time", UINT64_MAX, UINT64_MAX, "seconds"},
    {"Max file size", d->fsize_soft, d->fsize_hard, "bytes"},
    {"Max data size", UINT64_MAX, UINT64_MAX, "bytes"},
    {"Max stack size", USER_STACK_SIZE, USER_STACK_SIZE, "bytes"},
    {"Max locked memory", d->memlock_soft, d->memlock_hard, "bytes"},
    {"Max open files", d->nofile_soft, d->nofile_hard, "files"},
    {"Max address space", USER_STACK_TOP, USER_STACK_TOP, "bytes"},
  };
  proc_append_str(dst, cap, &n, "Limit                     Soft Limit           Hard Limit           Units\n");
  for (size_t i = 0; i < sizeof(rows) / sizeof(*rows); ++i) {
    size_t start = n;
    proc_append_str(dst, cap, &n, rows[i].name);
    while (n + 1 < cap && n - start < 26) {
      proc_append_char(dst, cap, &n, ' ');
    }
    limit_column(dst, cap, &n, rows[i].soft);
    limit_column(dst, cap, &n, rows[i].hard);
    proc_append_str(dst, cap, &n, rows[i].unit);
    proc_append_char(dst, cap, &n, '\n');
  }
  return n;
}

static size_t proc_io(char *dst, size_t cap, const struct proc_task *task) {
  const struct domain *d = task->domain;
  size_t n = 0;
  const struct {
    const char *key;
    uint64_t value;
  } fields[] = {{"rchar", d->io_chars[0]},   {"wchar", d->io_chars[1]},      {"syscr", d->io_calls[0]},
                {"syscw", d->io_calls[1]},   {"read_bytes", d->io_bytes[0]}, {"write_bytes", d->io_bytes[1]},
                {"cancelled_write_bytes", 0}};
  for (size_t i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
    proc_append_str(dst, cap, &n, fields[i].key);
    proc_append_str(dst, cap, &n, ": ");
    proc_append_u64(dst, cap, &n, fields[i].value);
    proc_append_char(dst, cap, &n, '\n');
  }
  return n;
}

static size_t proc_oom_adj(char *dst, size_t cap, const struct proc_task *task) {
  int value = task->domain->oom_score_adj;
  size_t n = 0;
  if (value < 0) { proc_append_char(dst, cap, &n, '-'); }
  proc_append_u64(dst, cap, &n, value < 0 ? -value : value);
  proc_append_char(dst, cap, &n, '\n');
  return n;
}

static size_t proc_pid_comm_text(char *dst, size_t cap, const struct proc_task *task) {
  size_t len = 0;
  proc_append_str(dst, cap, &len, task_name(task));
  proc_append_char(dst, cap, &len, '\n');
  return len;
}

static size_t proc_pid_cwd_text(char *dst, size_t cap, const struct proc_task *task) {
  size_t len = 0;
  const struct domain *domain = task->domain;
  proc_append_str(dst, cap, &len, domain->cwd);
  proc_append_char(dst, cap, &len, '\n');
  return len;
}

static size_t proc_pid_exe_text(char *dst, size_t cap, const struct proc_task *task) {
  size_t len = 0;
  const struct domain *domain = task->domain;
  proc_append_str(dst, cap, &len, domain->exec_path[0] == '\0' ? "-" : domain->exec_path);
  proc_append_char(dst, cap, &len, '\n');
  return len;
}

static int64_t read_mounts(const struct proc_read *out, const struct domain *target, bool info) {
  if (!target) { return 0; }
  struct proc_read cursor = *out;
  const struct vfs_mount *m;
  for (size_t i = 0; cursor.len && (m = vfs_domain_mount_at(target, i)); ++i) {
    char line[8 * CELL_PATH_MAX + 160];
    size_t length = proc_mount_line(line, sizeof(line), m, info);
    proc_emit(&cursor, line, length);
  }
  return cursor.copied;
}

static int64_t read_generated_device(const struct proc_read *out, size_t (*fill)(char *, size_t)) {
  char text[4096];
  size_t text_len = fill(text, sizeof(text));
  return read_text_device(out, text, text_len);
}

static int64_t read_group(struct proc_read cursor, bool threads) {
  size_t count = threads ? cell_thread_slot_limit() : cell_domain_slot_limit();
  for (size_t i = 0; i < count && cursor.len; ++i) {
    int id;
    if (threads) {
      const struct thread *t = cell_thread_slot(i);
      if (!t || !t->domain || t->state == THREAD_UNUSED) { continue; }
      id = t->tid;
    } else {
      const struct domain *d = cell_domain_slot(i);
      if (!d || !d->used) { continue; }
      id = d->id;
    }
    id = pidns_self_view(id);
    if (!id) { continue; }
    char line[16];
    size_t len = 0;
    proc_append_u64(line, sizeof(line), &len, id);
    proc_append_char(line, sizeof(line), &len, '\n');
    proc_emit(&cursor, line, len);
  }
  return cursor.copied;
}

static bool sys_cpu_in_set(uint32_t cpu, enum ramfs_device device) {
  switch (device) {
  case RAMFS_DEV_SYS_CPU_POSSIBLE:
    return cpu < smp_possible_cpu_count();
  case RAMFS_DEV_SYS_CPU_PRESENT:
    return smp_cpu_present(cpu);
  case RAMFS_DEV_SYS_CPU_ONLINE:
    return smp_cpu_online(cpu);
  default:
    return false;
  }
}

static size_t sys_cpu_list_text(char *dst, size_t cap, enum ramfs_device device) {
  size_t len = 0;
  uint32_t limit = smp_possible_cpu_count();
  if (limit == 0) { limit = 1; }
  if (limit > SPORE_BOOT_CPU_MAX) { limit = SPORE_BOOT_CPU_MAX; }

  bool first = true;
  uint32_t range_start = 0;
  bool in_range = false;
  for (uint32_t cpu = 0; cpu <= limit; ++cpu) {
    bool included = cpu < limit && sys_cpu_in_set(cpu, device);
    if (included && !in_range) {
      range_start = cpu;
      in_range = true;
    }
    if ((!included || cpu == limit) && in_range) {
      uint32_t range_end = cpu - 1u;
      if (!first) { proc_append_char(dst, cap, &len, ','); }
      proc_append_u64(dst, cap, &len, range_start);
      if (range_end != range_start) {
        proc_append_char(dst, cap, &len, '-');
        proc_append_u64(dst, cap, &len, range_end);
      }
      first = false;
      in_range = false;
    }
  }
  if (first) { proc_append_char(dst, cap, &len, '0'); }
  proc_append_char(dst, cap, &len, '\n');
  return len;
}

static bool path_digit(char c) {
  return c >= '0' && c <= '9';
}

static bool sys_cpu_id_from_online_path(const char *path, uint32_t *out) {
  for (size_t i = 0; path[i] != '\0'; ++i) {
    if (path[i] != 'c' || path[i + 1] != 'p' || path[i + 2] != 'u' || !path_digit(path[i + 3])) { continue; }
    size_t j = i + 3;
    uint32_t value = 0;
    while (path_digit(path[j])) {
      value = value * 10u + (uint32_t)(path[j] - '0');
      ++j;
    }
    if (path[j] == '/' && path[j + 1] == 'o' && path[j + 2] == 'n' && path[j + 3] == 'l' && path[j + 4] == 'i' &&
        path[j + 5] == 'n' && path[j + 6] == 'e' && path[j + 7] == '\0') {
      *out = value;
      return true;
    }
  }
  return false;
}

static size_t sys_cpu_core_online_text(char *dst, size_t cap, const char *path) {
  size_t len = 0;
  uint32_t cpu = 0;
  bool online = sys_cpu_id_from_online_path(path, &cpu) && smp_cpu_online(cpu);
  proc_append_char(dst, cap, &len, online ? '1' : '0');
  proc_append_char(dst, cap, &len, '\n');
  return len;
}

static int64_t read_generated_pid_device(struct open_file *file, const struct proc_read *out,
                                         size_t (*fill)(char *, size_t, const struct proc_task *)) {
  struct proc_task task = {.domain = cell_find_domain(file->node.proc.pid), .view = vfs_proc_view(file->node.access)};
  if (task.domain == NULL) { return 0; }
  if (file->node.proc.tid != 0) {
    task.thread = cell_find_thread(file->node.proc.tid);
    if (task.thread == NULL || task.thread->domain != task.domain) { return 0; }
  }
  char text[4096];
  size_t text_len = fill(text, sizeof(text), &task);
  return read_text_device(out, text, text_len);
}

static int64_t generate(struct open_file *file, struct proc_read out) {
  struct domain *domain = out.domain;
  uint64_t offset = out.offset, len = out.len;
  switch (file->node.device) {
  case RAMFS_DEV_PROCINFO:
    return read_procinfo(out);
  case RAMFS_DEV_MEMINFO:
    return read_generated_device(&out, proc_meminfo_text);
  case RAMFS_DEV_CPUINFO:
    return read_generated_device(&out, proc_cpuinfo_text);
  case RAMFS_DEV_UPTIME:
    return read_generated_device(&out, proc_uptime_text);
  case RAMFS_DEV_LOADAVG:
    return read_generated_device(&out, proc_loadavg_text);
  case RAMFS_DEV_MOUNTS:
    return read_mounts(&out, domain, false);
  case RAMFS_DEV_KALLSYMS: {
    // The preliminary ELF link precedes generation of the symbol table.
#ifdef __wasm__
    extern const char spore_kallsyms[];
    extern const size_t spore_kallsyms_size;
#else
    extern const char spore_kallsyms[] __attribute__((weak));
    extern const size_t spore_kallsyms_size __attribute__((weak));
#endif
    return read_text_device(&out, spore_kallsyms, spore_kallsyms_size);
  }
  case RAMFS_DEV_VERSION: {
    static const char version[] =
      "Linux version " SPORE_VERSION " (Spore) (clang " CLANG_RELEASE ") " __DATE__ " " __TIME__ " UTC\n";
    return read_text_device(&out, version, sizeof(version) - 1);
  }
  case RAMFS_DEV_CMDLINE:
    return read_text_device(&out, boot_cmdline, boot_cmdline_len);
  case RAMFS_DEV_FILE_MAX: {
    char text[24];
    size_t n = 0;
    proc_append_u64(text, sizeof(text), &n, cell_open_file_limit());
    proc_append_char(text, sizeof(text), &n, '\n');
    return read_text_device(&out, text, n);
  }
  case RAMFS_DEV_OSRELEASE:
    return read_text_device(&out, SPORE_VERSION "\n", sizeof(SPORE_VERSION));
  case RAMFS_DEV_HOSTNAME: {
    char name[UTS_NAME_SIZE + 1];
    size_t n = 0;
    proc_append_str(name, sizeof(name), &n, uts_name(domain, true));
    proc_append_char(name, sizeof(name), &n, '\n');
    return read_text_device(&out, name, n);
  }
  case RAMFS_DEV_UUID: {
    if (offset >= 37) { return 0; }
    if (!offset || !file->uuid[0]) {
      uint8_t bytes[16];
      random_bytes(bytes, sizeof(bytes));
      bytes[6] = (bytes[6] & 15) | 0x40;
      bytes[8] = (bytes[8] & 63) | 0x80;
      size_t n = 0;
      for (size_t i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) { proc_append_char(file->uuid, sizeof(file->uuid), &n, '-'); }
        proc_append_hex_digits(file->uuid, sizeof(file->uuid), &n, bytes[i], 2);
      }
      proc_append_char(file->uuid, sizeof(file->uuid), &n, '\n');
    }
    return read_text_device(&out, file->uuid, 37);
  }
  case RAMFS_DEV_INTERRUPTS:
    return read_generated_device(&out, proc_interrupts_text);
  case RAMFS_DEV_DISKSTATS:
    return read_generated_device(&out, proc_diskstats_text);
  case RAMFS_DEV_VMSTAT:
    return read_generated_device(&out, proc_vmstat_text);
  case RAMFS_DEV_STAT:
    return read_generated_device(&out, proc_stat_text);
  case RAMFS_DEV_NET_SOCKSTAT:
  case RAMFS_DEV_NET_SNMP:
  case RAMFS_DEV_NET_TCP:
  case RAMFS_DEV_NET_UDP:
  case RAMFS_DEV_NET_UNIX:
  case RAMFS_DEV_NET_TCP6:
  case RAMFS_DEV_NET_UDP6:
  case RAMFS_DEV_NET_IF_INET6:
  case RAMFS_DEV_NET_EMPTY:
    return read_sockets(out, file->node.device);
  case RAMFS_DEV_NET_DEV:
    return read_generated_device(&out, proc_net_dev_text);
  case RAMFS_DEV_KMSG:
    if (domain->user_ns || pidns_active(domain)) { return -1; }
    {
      char chunk[4096];
      size_t n = klog_read(chunk, len < sizeof(chunk) ? len : sizeof(chunk), offset);
      out.offset = 0;
      return read_text_device(&out, chunk, n);
    }
  case RAMFS_DEV_FILESYSTEMS:
    return read_generated_device(&out, proc_filesystems_text);
  case RAMFS_DEV_PARTITIONS:
    return read_generated_device(&out, proc_partitions_text);
  case RAMFS_DEV_DEVICES:
    return read_generated_device(&out, proc_devices_text);
  case RAMFS_DEV_FSSTATS:
    return read_generated_device(&out, proc_fsstats_text);
  case RAMFS_DEV_PROC_UID_MAP:
  case RAMFS_DEV_PROC_GID_MAP:
  case RAMFS_DEV_PROC_SETGROUPS: {
    const struct domain *target = cell_find_domain(file->node.proc.pid);
    if (!target) { return -3; }
    const struct user_namespace *ns = target->user_ns;
    if (file->node.device == RAMFS_DEV_PROC_SETGROUPS) {
      const char *text = ns && ns->groups_denied ? "deny\n" : "allow\n";
      return read_text_device(&out, text, kstrlen(text));
    }
    bool group = file->node.device == RAMFS_DEV_PROC_GID_MAP;
    if (!ns && !domain->user_ns) {
      const char text[] = "0 0 4294967295\n";
      return read_text_device(&out, text, sizeof(text) - 1);
    }
    if (!ns || (domain->user_ns != ns && !userns_contains(domain->user_ns, ns))) { return -1; }
    const struct id_map *map = group ? &ns->gid : &ns->uid;
    if (!map->mapped) { return 0; }
    char text[40] = {};
    size_t size = 0;
    proc_append_u64(text, sizeof(text), &size, map->inner);
    proc_append_char(text, sizeof(text), &size, ' ');
    proc_append_u64(text, sizeof(text), &size,
                    userns_visible(domain->user_ns == ns ? ns->parent : domain->user_ns, group, map->outer));
    proc_append_str(text, sizeof(text), &size, " 1\n");
    return read_text_device(&out, text, size);
  }
  case RAMFS_DEV_PROC_PID_FDINFO: {
    if (!vfs_proc_node_live(&file->node)) { return -13; }
    struct domain *target = cell_find_domain(file->node.proc.pid);
    int fd = file->node.proc.fd;
    struct open_file *f = cell_file_at(target, fd);
    if (!f) { return -2; }
    struct fd_chunk *chunk = fd_chunk_at(&target->files, fd / FDS_PER_CHUNK);
    uint32_t flags = f->flags;
    if (chunk->cloexec & (1u << (fd % FDS_PER_CHUNK))) { flags |= LINUX_O_CLOEXEC; }
    struct vfs_node st;
    bool valid = cell_file_stat(f, &st);
    char text[160];
    size_t n = 0;
    proc_append_str(text, sizeof(text), &n, "pos:\t");
    proc_append_u64(text, sizeof(text), &n, f->offset);
    proc_append_str(text, sizeof(text), &n, "\nflags:\t0");
    for (int i = 30; i >= 0; i -= 3) {
      if (!(flags >> i) && i) { continue; }
      proc_append_char(text, sizeof(text), &n, '0' + ((flags >> i) & 7));
    }
    proc_append_str(text, sizeof(text), &n, "\nmnt_id:\t");
    proc_append_u64(text, sizeof(text), &n, valid ? (st.mount_id ? st.mount_id : st.dev_id) : 0);
    proc_append_str(text, sizeof(text), &n, "\nino:\t");
    proc_append_u64(text, sizeof(text), &n, valid ? st.ino : f->file_id);
    if (f->type == OPEN_PIDFD) {
      proc_append_str(text, sizeof(text), &n, "\nPid:\t");
      if (f->pidfd.id) {
        proc_append_u64(text, sizeof(text), &n, pidns_local(vfs_proc_view(file->node.access), f->pidfd.id));
      } else {
        proc_append_str(text, sizeof(text), &n, "-1");
      }
    }
    proc_append_char(text, sizeof(text), &n, '\n');
    return read_text_device(&out, text, n);
  }
  case RAMFS_DEV_PROC_PID_STAT:
    return read_generated_pid_device(file, &out, proc_pid_proc_stat_text);
  case RAMFS_DEV_PROC_PID_STATUS:
    return read_generated_pid_device(file, &out, proc_pid_status_text);
  case RAMFS_DEV_PROC_PID_ENVIRON:
  case RAMFS_DEV_PROC_PID_AUXV:
  case RAMFS_DEV_PROC_PID_CMDLINE:
    return read_exec_data(file, &out);
  case RAMFS_DEV_PROC_PID_MAPS:
  case RAMFS_DEV_PROC_PID_SMAPS:
  case RAMFS_DEV_PROC_PID_ROLLUP:
    return read_maps(&out, cell_find_domain(file->node.proc.pid), file->node.device);
  case RAMFS_DEV_PROC_PID_STATM:
    return read_generated_pid_device(file, &out, proc_pid_statm_text);
  case RAMFS_DEV_PROC_PID_LIMITS:
    return read_generated_pid_device(file, &out, proc_limits);
  case RAMFS_DEV_PROC_PID_IO:
    if (!vfs_proc_may_inspect(cell_find_domain(file->node.proc.pid))) { return -13; }
    return read_generated_pid_device(file, &out, proc_io);
  case RAMFS_DEV_PROC_PID_OOM_ADJ:
    return read_generated_pid_device(file, &out, proc_oom_adj);
  case RAMFS_DEV_PROC_PID_COMM:
    return read_generated_pid_device(file, &out, proc_pid_comm_text);
  case RAMFS_DEV_PROC_PID_MOUNTINFO:
    return read_mounts(&out, cell_find_domain(file->node.proc.pid), true);
  case RAMFS_DEV_PROC_PID_MOUNTS:
    return read_mounts(&out, cell_find_domain(file->node.proc.pid), false);
  case RAMFS_DEV_PROC_PID_CWD:
    return read_generated_pid_device(file, &out, proc_pid_cwd_text);
  case RAMFS_DEV_PROC_PID_EXE:
    return read_generated_pid_device(file, &out, proc_pid_exe_text);
  case RAMFS_DEV_FS_ROOT:
    return read_generated_device(&out, proc_fs_root_text);
  case RAMFS_DEV_FS_BOOT:
    return read_generated_device(&out, proc_fs_boot_text);
  case RAMFS_DEV_FS_RAM0:
    return read_generated_device(&out, proc_fs_ram0_text);
  case RAMFS_DEV_FS_TMP:
    return read_generated_device(&out, proc_fs_tmp_text);
  case RAMFS_DEV_PROC_PID_CGROUP:
    return read_text_device(&out, "0::/\n", 5);
  case RAMFS_DEV_SYS_CGROUP_PROCS:
  case RAMFS_DEV_SYS_CGROUP_THREADS:
    return read_group(out, file->node.device == RAMFS_DEV_SYS_CGROUP_THREADS);
  case RAMFS_DEV_SYS_NET_LO:
  case RAMFS_DEV_SYS_NET_ETH:
    return read_interface(&out, &file->node);
  case RAMFS_DEV_SYS_CPU_POSSIBLE:
  case RAMFS_DEV_SYS_CPU_PRESENT:
  case RAMFS_DEV_SYS_CPU_ONLINE: {
    char text[128] = {0};
    size_t text_len = sys_cpu_list_text(text, sizeof(text), file->node.device);
    return read_text_device(&out, text, text_len);
  }
  case RAMFS_DEV_SYS_CPU_CORE_ONLINE: {
    char text[4] = {0};
    size_t text_len = sys_cpu_core_online_text(text, sizeof(text), file->path);
    return read_text_device(&out, text, text_len);
  }
  default:
    return -22;
  }
}

int64_t cell_procfs_read_device(struct open_file *file, struct domain *domain, uint64_t buf, uint64_t len,
                                uint64_t offset) {
  if (file->node.backend == VFS_PROC && !pidns_self_view(file->node.proc.pid)) return -2;
  struct proc_read out = {.domain = domain, .buf = buf, .len = len, .offset = offset};
  switch (file->node.device) {
  case RAMFS_DEV_PROC_PID_FDINFO:
    if (!vfs_proc_node_live(&file->node)) return -13;
    break;
  case RAMFS_DEV_PROC_PID_IO:
  case RAMFS_DEV_PROC_PID_MAPS:
  case RAMFS_DEV_PROC_PID_SMAPS:
  case RAMFS_DEV_PROC_PID_ROLLUP:
    if (!vfs_proc_may_inspect(cell_find_domain(file->node.proc.pid))) return -13;
    break;
  // Live streams, raw process memory and immutable strings already have
  // their own offset semantics. UUID regenerates on a read at offset zero.
  case RAMFS_DEV_KMSG:
  case RAMFS_DEV_UUID:
  case RAMFS_DEV_KALLSYMS:
  case RAMFS_DEV_VERSION:
  case RAMFS_DEV_CMDLINE:
  case RAMFS_DEV_OSRELEASE:
  case RAMFS_DEV_PROC_PID_ENVIRON:
  case RAMFS_DEV_PROC_PID_AUXV:
  case RAMFS_DEV_PROC_PID_CMDLINE:
  case RAMFS_DEV_PROC_UID_MAP:
  case RAMFS_DEV_PROC_GID_MAP:
  case RAMFS_DEV_PROC_SETGROUPS:
    return generate(file, out);
  default:
    break;
  }
  if (!len) return 0;
  if (!file->proc_snapshot) {
    struct proc_capture capture = {.tail = table_alloc(1, sizeof(struct proc_page))};
    if (!capture.tail) return -12;
    file->proc_snapshot = capture.tail;
    int64_t rc = generate(file, (struct proc_read){.domain = domain, .capture = &capture, .len = UINT64_MAX});
    if (rc < 0 || capture.failed) {
      proc_discard_snapshot(file);
      return rc < 0 ? rc : -12;
    }
  }
  for (const struct proc_page *p = file->proc_snapshot; p && out.len; p = p->next)
    proc_emit(&out, p->data, p->used);
  return out.copied;
}
