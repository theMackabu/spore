#include "abi/linux/shared/open.h"
#include "proc/domain.h"
#include "proc/epoll.h"
#include "proc/fd.h"
#include "proc/pid_namespace.h"
#include "proc/poll.h"
#include "proc/thread.h"

enum { PIDFD_NONBLOCK = 04000, PIDFD_THREAD = 0200, EINVAL = 22, ESRCH = 3, ENOENT = 2, ENFILE = 23 };

int cell_pidfd_open(int pid, unsigned flags) {
  if (pid <= 0 || (flags & ~(PIDFD_NONBLOCK | PIDFD_THREAD))) { return -EINVAL; }
  int id = pidns_global(pidns_current(), pid);
  if (!id) { return -ESRCH; }
  bool thread = flags & PIDFD_THREAD;
  struct domain *target = cell_find_domain(id);
  struct thread *t = cell_find_thread(id);
  if (!target && !t) { return -ESRCH; }
  if (!thread && !target) { return -ENOENT; }
  if (thread && !t) { return -ESRCH; }
  if (thread) { target = t->domain; }

  struct open_file *file = cell_alloc_open_file();
  if (!file) { return -ENFILE; }
  file->type = OPEN_PIDFD;
  file->flags = LINUX_O_RDWR | (flags & PIDFD_NONBLOCK);
  file->pidfd.id = id;
  file->pidfd.thread = thread;
  file->pidfd.exited = target->zombie || (thread && t->state == THREAD_ZOMBIE);
  // Link to this instance of the target. Reaping detaches the file before
  // the domain slot or the numeric ID can be reused.
  file->pidfd.link = &target->pidfds;
  file->pidfd.next = target->pidfds;
  if (target->pidfds) { target->pidfds->pidfd.link = &file->pidfd.next; }
  target->pidfds = file;
  return cell_install_fd(cell_current_domain_internal(), file, true);
}

void cell_pidfd_close(struct open_file *file) {
  if (!file->pidfd.link) { return; }
  *file->pidfd.link = file->pidfd.next;
  if (file->pidfd.next) { file->pidfd.next->pidfd.link = file->pidfd.link; }
  file->pidfd.link = NULL;
  file->pidfd.next = NULL;
  file->pidfd.id = 0;
}

static void notify(struct domain *target, int tid, bool reaped) {
  bool changed = false;
  for (struct open_file *file = target->pidfds, *next; file; file = next) {
    next = file->pidfd.next;
    if (tid && (!file->pidfd.thread || file->pidfd.id != tid)) { continue; }
    if (!reaped && file->pidfd.exited) { continue; }
    file->pidfd.exited = true;
    if (reaped) { cell_pidfd_close(file); }
    cell_epoll_file_changed(file);
    changed = true;
  }
  if (changed) { cell_wake_poll_waiters_internal(); }
}

void cell_pidfd_exit(struct domain *target) {
  notify(target, 0, false);
}
void cell_pidfd_reap(struct domain *target) {
  notify(target, 0, true);
}
void cell_pidfd_thread_exit(struct domain *target, int tid) {
  notify(target, tid, true);
}
