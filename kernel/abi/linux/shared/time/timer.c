#include "proc/timer.h"
#include "abi/linux/shared/layout.h"
#include "abi/linux/shared/open.h"
#include "abi/linux/shared/usercopy.h"
#include "handlers.h"
#include "mm/pool.h"
#include "proc/domain.h"
#include "proc/epoll.h"
#include "proc/fd.h"
#include "proc/pid_namespace.h"
#include "proc/poll.h"
#include "proc/signal.h"
#include "proc/thread.h"

enum {
  EAGAIN = 11,
  EINVAL = 22,
  EFAULT = 14,
  EBADF = 9,
  NONBLOCK = 04000,
  REALTIME = 0,
  MONOTONIC = 1,
  CPU_PROCESS = 2,
  CPU_THREAD = 3,
  BOOTTIME = 7,
  ABSOLUTE = 1,
  CANCEL_ON_SET = 2
};
constexpr uint64_t SECOND = 1000000000;
struct itimerspec64 {
  struct timespec64 interval, value;
};
static struct open_file *timerfds;

static uint64_t nanoseconds(struct timespec64 ts) {
  if ((uint64_t)ts.tv_sec > (UINT64_MAX - ts.tv_nsec) / SECOND) { return UINT64_MAX; }
  return ts.tv_sec * SECOND + ts.tv_nsec;
}

static struct timespec64 split_time(uint64_t ns) {
  return (struct timespec64){ns / SECOND, ns % SECOND};
}

static uint64_t timer_now(const struct interval_timer *timer) {
  if (timer->clock == CPU_PROCESS) {
    const struct domain *d = cell_find_domain(timer->cpu_id);
    return d ? cpu_total_ns(d->cpu_time) : 0;
  }
  if (timer->clock == CPU_THREAD) {
    const struct thread *t = cell_find_thread(timer->cpu_id);
    return t ? cpu_total_ns(t->cpu_time) : 0;
  }
  return nanoseconds(syscall_wall_time(timer->clock == REALTIME));
}

// Advance from the previous deadline so a late scheduler tick neither
// loses periodic expirations nor shifts the phase of the next interval.
static uint64_t expire(struct interval_timer *timer, uint64_t now) {
  if (!timer->deadline || now < timer->deadline) { return 0; }
  if (!timer->interval) {
    timer->deadline = 0;
    return 1;
  }
  uint64_t count = 1 + (now - timer->deadline) / timer->interval;
  if (count > (UINT64_MAX - timer->deadline) / timer->interval) {
    timer->deadline = 0;
  } else {
    timer->deadline += count * timer->interval;
  }
  return count;
}

static int get_time(struct interval_timer *timer, uint64_t addr) {
  uint64_t now = timer_now(timer);
  struct itimerspec64 result = {split_time(timer->interval),
                                split_time(timer->deadline > now ? timer->deadline - now : 0)};
  return syscall_user_writable(addr, sizeof(result)) &&
             vmm_copy_to_user(syscall_active_as(), addr, &result, sizeof(result))
           ? 0
           : -EFAULT;
}

static int set_time(struct interval_timer *timer, unsigned flags, uint64_t addr, uint64_t old) {
  struct itimerspec64 next;
  if (!syscall_user_readable(addr, sizeof(next)) ||
      !vmm_copy_from_user(syscall_active_as(), &next, addr, sizeof(next))) {
    return -EFAULT;
  }
  if (next.value.tv_sec < 0 || next.interval.tv_sec < 0 || (uint64_t)next.value.tv_nsec >= SECOND ||
      (uint64_t)next.interval.tv_nsec >= SECOND) {
    return -EINVAL;
  }
  if (old && get_time(timer, old)) { return -EFAULT; }
  uint64_t deadline = nanoseconds(next.value);
  if (deadline && !(flags & ABSOLUTE)) {
    uint64_t now = timer_now(timer);
    deadline = deadline > UINT64_MAX - now ? UINT64_MAX : now + deadline;
  }
  timer->deadline = deadline;
  timer->interval = nanoseconds(next.interval);
  return 0;
}

int sys_timerfd_create(int clock, unsigned flags) {
  if (flags & ~(NONBLOCK | LINUX_O_CLOEXEC)) { return -EINVAL; }
  if (clock != MONOTONIC && clock != REALTIME && clock != BOOTTIME) { return -EINVAL; }
  struct open_file *f = cell_alloc_open_file();
  if (!f) { return -23; }
  f->type = OPEN_TIMERFD;
  f->flags = LINUX_O_RDWR | (flags & NONBLOCK);
  f->timer.schedule.clock = clock;
  f->timer.next = timerfds;
  f->timer.link = &timerfds;
  if (timerfds) { timerfds->timer.link = &f->timer.next; }
  timerfds = f;
  return cell_install_fd(cell_current_domain_internal(), f, flags & LINUX_O_CLOEXEC);
}

void cell_timerfd_close(struct open_file *f) {
  *f->timer.link = f->timer.next;
  if (f->timer.next) { f->timer.next->timer.link = f->timer.link; }
}

bool cell_timerfd_ready(struct open_file *f) {
  const struct interval_timer *timer = &f->timer.schedule;
  return f->timer.ticks || (timer->deadline && timer_now(timer) >= timer->deadline);
}

static bool update_timerfd(struct open_file *f) {
  struct interval_timer *timer = &f->timer.schedule;
  if (timer->deadline) {
    uint64_t n = expire(timer, timer_now(timer));
    f->timer.ticks = n > UINT64_MAX - f->timer.ticks ? UINT64_MAX : f->timer.ticks + n;
  }
  return f->timer.ticks != 0;
}

static void expire_posix_timers(void);

void cell_expire_timers(void) {
  expire_posix_timers();
  for (struct open_file *f = timerfds; f; f = f->timer.next) {
    if (!f->timer.ticks && update_timerfd(f)) { cell_epoll_file_changed(f); }
  }
}

int sys_timerfd_settime(int fd, unsigned flags, uint64_t addr, uint64_t old) {
  if (flags & ~(ABSOLUTE | CANCEL_ON_SET)) { return -EINVAL; }
  struct open_file *f = cell_fd_file(fd);
  if (!f || f->type != OPEN_TIMERFD) { return f ? -EINVAL : -EBADF; }
  if (!f->timer.ticks && update_timerfd(f)) { cell_epoll_file_changed(f); }
  int rc = set_time(&f->timer.schedule, flags, addr, old);
  if (!rc) {
    f->timer.ticks = 0;
    cell_epoll_file_changed(f);
    cell_wake_poll_waiters_internal();
  }
  return rc;
}

int sys_timerfd_gettime(int fd, uint64_t addr) {
  struct open_file *f = cell_fd_file(fd);
  if (!f || f->type != OPEN_TIMERFD) { return f ? -EINVAL : -EBADF; }
  if (!f->timer.ticks && update_timerfd(f)) { cell_epoll_file_changed(f); }
  return get_time(&f->timer.schedule, addr);
}

int cell_timerfd_read(int fd, struct open_file *f, uint64_t buf, uint64_t len, struct trap_frame *frame) {
  if (len < 8) { return -EINVAL; }
  if (!update_timerfd(f)) {
    if (!frame || (f->flags & NONBLOCK)) { return -EAGAIN; }
    return cell_retry_on_io(fd, false, 0, frame);
  }
  if (!vmm_copy_to_user(syscall_active_as(), buf, &f->timer.ticks, 8)) { return -EFAULT; }
  f->timer.ticks = 0;
  cell_epoll_file_changed(f);
  return 8;
}

enum { NOTIFY_SIGNAL = 0, NOTIFY_NONE = 1, NOTIFY_THREAD_ID = 4, SI_TIMER = -2 };
struct sigevent64 {
  uint64_t value;
  int32_t signo, notify, tid;
  uint8_t padding[44];
};
struct posix_timer {
  struct posix_timer *next;
  struct interval_timer schedule;
  int id, signo, tid, overrun;
  uint64_t value;
};
static struct object_pool timers;

static struct posix_timer *find_timer(const struct domain *d, int id) {
  for (struct posix_timer *t = d->timers; t; t = t->next) {
    if (t->id == id) { return t; }
  }
  return NULL;
}

void cell_timer_delivered(struct domain *domain, int id, unsigned overrun) {
  struct posix_timer *t = find_timer(domain, id);
  if (t) { t->overrun = overrun; }
}

static void update_posix(struct domain *d, struct posix_timer *t) {
  if (!t->schedule.deadline) { return; }
  uint64_t n = expire(&t->schedule, timer_now(&t->schedule));
  if (!n || !t->signo) { return; }
  struct thread *target = t->tid ? cell_find_thread(t->tid) : NULL;
  if (t->tid && (!target || target->domain != d)) { return; }
  struct siginfo_fields64 info = {.si_signo = t->signo,
                                  .si_code = SI_TIMER,
                                  .value = t->value,
                                  .sender = {t->id, n - 1 > INT32_MAX ? INT32_MAX : (uint32_t)(n - 1)}};
  cell_post_signal(d, target, info);
}

static void expire_posix_timers(void) {
  if (!timers.count) { return; }
  for (size_t i = 0; i < cell_domain_slot_limit(); ++i) {
    struct domain *d = cell_domain_slot(i);
    if (!d->used || d->zombie) { continue; }
    for (struct posix_timer *t = d->timers; t;) {
      struct posix_timer *next = t->next;
      update_posix(d, t);
      if (!d->used || d->zombie) { break; }
      t = next;
    }
  }
}

int sys_timer_create(int clock, uint64_t event, uint64_t id) {
  struct domain *d = cell_current_domain_internal();
  if (clock != MONOTONIC && clock != REALTIME && clock != BOOTTIME && clock != CPU_PROCESS && clock != CPU_THREAD) {
    return -EINVAL;
  }
  struct sigevent64 ev = {.signo = 14};
  if (event &&
      (!syscall_user_readable(event, sizeof(ev)) || !vmm_copy_from_user(syscall_active_as(), &ev, event, sizeof(ev)))) {
    return -EFAULT;
  }
  if (ev.notify != NOTIFY_NONE && ev.notify != NOTIFY_SIGNAL && ev.notify != NOTIFY_THREAD_ID) { return -EINVAL; }
  if (ev.notify != NOTIFY_NONE && (ev.signo < 1 || ev.signo > 64)) { return -EINVAL; }
  int tid = 0;
  if (ev.notify == NOTIFY_THREAD_ID) {
    tid = pidns_global(pidns_current(), ev.tid);
    const struct thread *target = cell_find_thread(tid);
    if (!target || target->domain != d) { return -EINVAL; }
  }
  if (!syscall_user_writable(id, sizeof(int))) { return -EFAULT; }
  if (!timers.limit && !pool_init(&timers, sizeof(struct posix_timer), MAX_THREADS * 8)) { return -EAGAIN; }
  struct posix_timer *t = pool_alloc(&timers);
  if (!t) { return -EAGAIN; }
  do {
    d->next_timer = d->next_timer == INT32_MAX ? 1 : d->next_timer + 1;
  } while (find_timer(d, d->next_timer));
  t->id = d->next_timer;
  t->tid = tid;
  t->signo = ev.notify == NOTIFY_NONE ? 0 : ev.signo;
  t->value = event ? ev.value : d->next_timer;
  t->schedule.clock = clock;
  t->schedule.cpu_id = clock == CPU_THREAD ? cell_current_tid() : d->id;
  if (!vmm_copy_to_user(syscall_active_as(), id, &t->id, sizeof(t->id))) {
    pool_free(&timers, t);
    return -EFAULT;
  }
  t->next = d->timers;
  d->timers = t;
  return 0;
}

int sys_timer_settime(int id, unsigned flags, uint64_t addr, uint64_t old) {
  struct domain *d = cell_current_domain_internal();
  struct posix_timer *t = find_timer(d, id);
  if (!t || (flags & ~ABSOLUTE)) { return -EINVAL; }
  update_posix(d, t);
  int rc = set_time(&t->schedule, flags, addr, old);
  if (!rc) { update_posix(d, t); }
  return rc;
}

int sys_timer_gettime(int id, uint64_t addr) {
  struct domain *d = cell_current_domain_internal();
  struct posix_timer *t = find_timer(d, id);
  if (!t) { return -EINVAL; }
  update_posix(d, t);
  return get_time(&t->schedule, addr);
}

int sys_timer_getoverrun(int id) {
  struct posix_timer *t = find_timer(cell_current_domain_internal(), id);
  return t ? t->overrun : -EINVAL;
}

int sys_timer_delete(int id) {
  struct posix_timer **link = &cell_current_domain_internal()->timers;
  while (*link && (*link)->id != id) {
    link = &(*link)->next;
  }
  if (!*link) { return -EINVAL; }
  struct posix_timer *t = *link;
  *link = t->next;
  pool_free(&timers, t);
  return 0;
}

void cell_delete_timers(struct domain *d) {
  while (d->timers) {
    struct posix_timer *t = d->timers;
    d->timers = t->next;
    pool_free(&timers, t);
  }
}
