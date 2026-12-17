#include "../time/handlers.h"
#include "abi/linux/shared/layout.h"
#include "abi/linux/shared/open.h"
#include "lib/kstr.h"
#include "message.h"
#include "proc/epoll.h"
#include "proc/fd.h"
#include "proc/poll.h"

enum { CREAT = 0100, EXCL = 0200, NONBLOCK = 04000 };
struct mq_attr {
  int64_t flags, limit, size, count, pad[4];
};
struct queue {
  struct ipc_object obj;
  struct messages messages;
  char name[256];
  unsigned size, limit, refs;
  struct handle *handles;
  struct domain *observer;
  int signal;
  uint64_t value;
};
struct handle {
  struct queue *q;
  struct handle *next;
  struct open_file *file;
};

static void drop(struct ipc_object *obj) {
  struct queue *q = (void *)obj;
  if (!--q->refs) {
    message_clear(&q->messages);
    table_free(q, 1, sizeof(*q));
  }
}
static void detach(void *state, struct domain *d) {
  struct handle *h = state;
  if (h->q->observer == d) h->q->observer = NULL;
}
static void release(void *state) {
  struct handle *h = state;
  struct handle **link = &h->q->handles;
  while (*link && *link != h)
    link = &(*link)->next;
  if (*link) *link = h->next;
  drop(&h->q->obj);
  table_free(h, 1, sizeof(*h));
}
static int ready(struct open_file *file, int events) {
  struct handle *h = file->anon.state;
  struct queue *q = h->q;
  return events & ((q->messages.count ? CELL_POLLIN : 0) | (q->messages.count < q->limit ? CELL_POLLOUT : 0));
}
static const struct anon_ops ops = {
  .name = "anon_inode:[mqueue]", .poll = ready, .close = release, .detach = detach, .timeout_error = -110};
static int lookup(uint64_t addr, char *name, struct queue **out) {
  int n = syscall_read_user_string(addr, name, 256);
  if (n < 0) return n == -7 ? -36 : n;
  if (n == 1) return -2;
  for (int i = 0; i < n - 1; i++)
    if (name[i] == '/') return -13;
  *out = NULL;
  for (struct ipc_object *o = ipc_next(IPC_MQ, NULL); o; o = ipc_next(IPC_MQ, o)) {
    struct queue *q = (void *)o;
    if (str_eq(q->name, name)) {
      *out = q;
      break;
    }
  }
  return 0;
}
int sys_mq_open(uint64_t name, unsigned flags, unsigned mode, uint64_t attr) {
  if ((flags & 3) == 3 || flags & ~(3 | NONBLOCK | CREAT | EXCL | LINUX_O_CLOEXEC)) return -22;
  char key[256];
  struct queue *q;
  int rc = lookup(name, key, &q);
  if (rc) return rc;
  if (q) {
    if ((flags & CREAT) && (flags & EXCL)) return -17;
    if (!ipc_allowed(&q->obj, (flags & 3) == 2 ? 6 : (flags & 3) == 1 ? 2 : 4)) return -13;
  } else {
    if (!(flags & CREAT)) return -2;
    struct mq_attr a = {.limit = 10, .size = 8192};
    if (attr && ipc_read(&a, attr, sizeof(a))) return -14;
    if (a.limit < 1 || a.limit > 10 || a.size < 1 || a.size > 8192) return -22;
    q = table_alloc(1, sizeof(*q));
    if (!q) return -12;
    copy_cstr(q->name, sizeof(q->name), key);
    q->size = a.size;
    q->limit = a.limit;
    q->refs = 1;
    rc = ipc_publish(&q->obj, IPC_MQ, 0, mode & ~cell_current_domain_internal()->umask, drop);
    if (rc < 0) return rc;
  }
  struct handle *h = table_alloc(1, sizeof(*h));
  if (!h) return -12;
  h->q = q;
  q->refs++;
  h->next = q->handles;
  q->handles = h;
  int fd = cell_anon_fd(&ops, h, (flags & (3 | NONBLOCK)) | LINUX_O_CLOEXEC);
  if (fd >= 0) h->file = cell_fd_file(fd);
  return fd;
}
int sys_mq_unlink(uint64_t name) {
  char key[256];
  struct queue *q;
  int rc = lookup(name, key, &q);
  if (rc || !q) return rc ? rc : -2;
  if (!ipc_owner(&q->obj)) return -13;
  ipc_remove(&q->obj);
  return 0;
}
int sys_mq_attr(int fd, uint64_t set, uint64_t get) {
  struct handle *h = cell_anon_state(fd, &ops);
  if (!h) return -9;
  struct mq_attr a = {.flags = h->file->flags & NONBLOCK,
                      .limit = h->q->limit,
                      .size = h->q->size,
                      .count = h->q->messages.count},
                 next;
  if (set) {
    if (ipc_read(&next, set, sizeof(next))) return -14;
    if (next.flags & ~NONBLOCK) return -22;
  }
  if (get && ipc_write(get, &a, sizeof(a))) return -14;
  if (set) h->file->flags = (h->file->flags & ~NONBLOCK) | next.flags;
  return 0;
}
int sys_mq_notify(int fd, uint64_t addr) {
  struct handle *h = cell_anon_state(fd, &ops);
  if (!h) return -9;
  struct queue *q = h->q;
  if (!addr) {
    detach(h, cell_current_domain_internal());
    return 0;
  }
  struct {
    uint64_t value;
    int signo, notify;
  } ev;
  if (ipc_read(&ev, addr, sizeof(ev))) return -14;
  if (ev.notify != 0 && ev.notify != 1) return -95;
  if (!ev.notify && (ev.signo < 1 || ev.signo > 64)) return -22;
  if (q->observer) return -16;
  q->observer = cell_current_domain_internal();
  q->signal = ev.notify ? 0 : ev.signo;
  q->value = ev.value;
  return 0;
}
static void notify(struct queue *q) {
  if (!q->observer) return;
  size_t cursor = 0;
  struct thread *t;
  while ((t = cell_next_waiter(WAIT_POLL, &cursor))) {
    if (t->wait.poll_kind != 3 || t->wait.poll_nfds != CELL_POLLIN) continue;
    for (struct handle *h = q->handles; h; h = h->next)
      if (h->file == t->wait.held_file) return;
  }
  struct domain *d = q->observer;
  q->observer = NULL;
  if (q->signal)
    cell_post_signal(
      d, NULL,
      (struct siginfo_fields64){
        .si_signo = q->signal,
        .si_code = -3,
        .value = q->value,
        .sender = {pidns_local(pidns_active(d), cell_current_domain_internal()->id), cell_current_euid()}});
}

int sys_mq_io(struct trap_frame *f, int fd, uint64_t data, uint64_t size, uint64_t priority, uint64_t timeout,
              bool send) {
  struct handle *h = cell_anon_state(fd, &ops);
  if (!h || (send ? !linux_open_writable(h->file->flags) : !linux_open_readable(h->file->flags))) return -9;
  struct queue *q = h->q;
  if (send && priority >= 32768) return -22;
  if (send ? size > q->size : size < q->size) return -90;
  struct timespec64 ts = {0};
  if (timeout) {
    if (ipc_read(&ts, timeout, sizeof(ts))) return -14;
    if (ts.tv_sec < 0 || (uint64_t)ts.tv_nsec >= 1000000000) return -22;
  }
  if (send ? q->messages.count >= q->limit : !q->messages.count) {
    if (h->file->flags & NONBLOCK) return -11;
    uint64_t ticks = 0;
    if (timeout) {
      struct timespec64 now = syscall_wall_time(true);
      if (ts.tv_sec < now.tv_sec || (ts.tv_sec == now.tv_sec && ts.tv_nsec <= now.tv_nsec)) return -110;
      uint64_t secs = ts.tv_sec - now.tv_sec;
      int64_t ns = ts.tv_nsec - now.tv_nsec;
      if (ns < 0) {
        secs--;
        ns += 1000000000;
      }
      ticks = secs > INT64_MAX / 100 ? INT64_MAX : secs * 100 + (ns + 9999999) / 10000000;
    }
    return cell_retry_on_io(fd, send, ticks, f);
  }
  int rc = 0;
  if (send) {
    rc = message_put(&q->messages, priority, data, size, true);
    if (rc) return rc;
    if (q->messages.count == 1) notify(q);
  } else {
    struct message *m = q->messages.first;
    unsigned prio = m->type;
    if ((m->len && ipc_write(data, m->data, m->len)) || (priority && ipc_write(priority, &prio, sizeof(prio))))
      return -14;
    rc = m->len;
    message_remove(&q->messages, &q->messages.first);
  }
  for (struct handle *it = q->handles; it; it = it->next)
    cell_epoll_file_changed(it->file);
  cell_wake_poll_waiters_internal();
  return rc;
}
