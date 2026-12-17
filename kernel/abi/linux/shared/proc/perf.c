#include "../usercopy.h"
#include "abi/linux/shared/open.h"
#include "handlers.h"
#include "mm/table.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/pid_namespace.h"
#include "proc/thread.h"

enum { CPU_CLOCK = 0, TASK_CLOCK = 1, FAULTS = 2, SWITCHES = 3, MINOR = 5, MAJOR = 6, DUMMY = 9 };
struct perf_attr {
  uint32_t type, size;
  uint64_t config, period, sample, format, options;
  uint32_t wakeup, bp_type;
  uint64_t config1;
};
struct perf_counter {
  struct perf_counter *next;
  int tid;
  unsigned event, format, exclude;
  bool running;
  uint64_t base, count, since, elapsed;
};

static uint64_t sample(const struct perf_counter *c, const struct thread *t) {
  switch (c->event) {
  case CPU_CLOCK:
  case TASK_CLOCK:
    return ((c->exclude & 1) ? 0 : t->cpu_time.user_ns) + ((c->exclude & 2) ? 0 : t->cpu_time.system_ns);
  case FAULTS:
    return t->minor_faults + t->major_faults;
  case MINOR:
    return t->minor_faults;
  case MAJOR:
    return t->major_faults;
  case SWITCHES:
    return t->switches;
  default:
    return 0;
  }
}

static void count(struct perf_counter *c, const struct thread *t, bool run) {
  uint64_t now = cell_uptime_us() * 1000, value = sample(c, t);
  if (c->running) {
    c->count += value - c->base;
    c->elapsed += now - c->since;
  }
  c->since = now;
  c->base = value;
  c->running = run;
}

void cell_perf_exit(struct thread *t) {
  while (t->perf) {
    struct perf_counter *c = t->perf;
    t->perf = c->next;
    count(c, t, false);
    c->tid = 0;
    c->next = NULL;
  }
}

static void release(void *state) {
  struct perf_counter *c = state;
  struct thread *t = c->tid ? cell_find_thread(c->tid) : NULL;
  if (t) {
    struct perf_counter **link = &t->perf;
    while (*link && *link != c)
      link = &(*link)->next;
    if (*link) *link = c->next;
  }
  table_free(c, 1, sizeof(*c));
}

static int64_t perf_read(int fd, struct open_file *f, uint64_t buf, uint64_t len, struct trap_frame *frame) {
  (void)fd;
  (void)frame;
  struct perf_counter *c = f->anon.state;
  struct thread *t = c->tid ? cell_find_thread(c->tid) : NULL;
  if (t) count(c, t, c->running);
  uint64_t values[4] = {c->count};
  unsigned n = 1;
  if (c->format & 1) values[n++] = c->elapsed;
  if (c->format & 2) values[n++] = c->elapsed;
  if (c->format & 4) values[n++] = f->file_id;
  int bytes = n * 8;
  if (len < (unsigned)bytes) return -28;
  return vmm_copy_to_user(syscall_active_as(), buf, values, bytes) ? bytes : -14;
}

static int64_t control(struct open_file *f, uint32_t request, uint64_t arg) {
  struct perf_counter *c = f->anon.state;
  if (request == 0x80082407)
    return syscall_user_writable(arg, 8) && vmm_copy_to_user(syscall_active_as(), arg, &f->file_id, 8) ? 0 : -14;
  struct thread *t = c->tid ? cell_find_thread(c->tid) : NULL;
  if (!t) return -3;
  if (arg > 1) return -22;
  switch (request) {
  case 0x2400:
    count(c, t, true);
    break;
  case 0x2401:
    count(c, t, false);
    break;
  case 0x2403:
    count(c, t, c->running);
    c->count = 0;
    break;
  default:
    return -25;
  }
  return 0;
}

static const struct anon_ops perf_ops = {
  .name = "anon_inode:[perf_event]", .read = perf_read, .close = release, .ioctl = control};

int sys_perf_event_open(uint64_t addr, int pid, int cpu, int group, uint64_t flags) {
  if (flags & ~8ull) return -22;
  struct thread *t = cell_current_thread_internal();
  if (pid && pid != pidns_self_view(t->tid)) return -1;
  if (cpu != -1 || group != -1) return -95;
  struct perf_attr a;
  if (!syscall_user_readable(addr, sizeof(a)) || !vmm_copy_from_user(syscall_active_as(), &a, addr, sizeof(a)))
    return -14;
  if (a.size && (a.size < sizeof(a) || a.size > 4096)) return -7;
  if (a.type != 1 || a.period || a.sample || (a.format & ~7ull) || (a.options & ~0x71ull) || a.config1 || a.wakeup ||
      a.bp_type)
    return -95;
  for (unsigned i = sizeof(a); i < a.size; i++) {
    uint8_t byte;
    if (!syscall_user_readable(addr + i, 1) || !vmm_copy_from_user(syscall_active_as(), &byte, addr + i, 1)) return -14;
    if (byte) return -95;
  }
  switch (a.config) {
  case CPU_CLOCK:
  case TASK_CLOCK:
  case FAULTS:
  case SWITCHES:
  case MINOR:
  case MAJOR:
  case DUMMY:
    break;
  default:
    return -95;
  }
  struct perf_counter *c = table_alloc(1, sizeof(*c));
  if (!c) return -12;
  c->tid = t->tid;
  c->event = a.config;
  c->exclude = (a.options >> 4) & 3;
  c->format = a.format;
  c->next = t->perf;
  t->perf = c;
  count(c, t, !(a.options & 1));
  return cell_anon_fd(&perf_ops, c, LINUX_O_RDWR | ((flags & 8) ? LINUX_O_CLOEXEC : 0));
}
