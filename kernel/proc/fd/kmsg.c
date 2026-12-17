#include "lib/kprintf.h"
#include "proc/domain.h"
#include "proc/epoll.h"
#include "proc/fd.h"
#include "proc/io.h"
#include "proc/memory.h"
#include "proc/pid_namespace.h"
#include "proc/poll.h"
#include "proc/thread.h"

enum { EAGAIN = 11, EFAULT = 14, EINVAL = 22, EPIPE = 32, O_NONBLOCK = 04000 };

static int read_record(struct domain *domain, struct open_file *file, uint64_t buf, uint64_t len) {
  if (domain->user_ns || pidns_active(domain)) { return -1; }
  if (file->offset == klog_next()) { return -EAGAIN; }
  char record[KLOG_RECORD_MAX];
  int n = klog_record(file->offset, record);
  if (n == -EPIPE) { file->offset = klog_first(); }
  if (n < 0) { return n; }
  if ((uint64_t)n > len) { return -EINVAL; }
  if (!vmm_copy_to_user(cell_domain_as(domain), buf, record, n)) { return -EFAULT; }
  ++file->offset;
  cell_epoll_file_changed(file);
  return n;
}

int64_t cell_kmsg_read(struct domain *domain, struct open_file *file, uint64_t buf, uint64_t len,
                       struct trap_frame *frame) {
  int n = read_record(domain, file, buf, len);
  if (n != -EAGAIN || !frame || (file->flags & O_NONBLOCK)) { return n; }
  cell_retain_open_file(file);
  return cell_block_current(frame,
                            (struct thread_wait){.reason = WAIT_KMSG, .held_file = file, .buf = buf, .len = len});
}

void cell_kmsg_wake(void) {
  size_t cursor = 0;
  struct thread *t;
  while ((t = cell_next_waiter(WAIT_KMSG, &cursor))) {
    int n = read_record(t->domain, t->wait.held_file, t->wait.buf, t->wait.len);
    if (n != -EAGAIN) { cell_finish_wait(t, n); }
  }
}

int64_t cell_kmsg_write(struct domain *domain, uint64_t buf, uint64_t len) {
  if (domain->user_ns || pidns_active(domain)) { return -1; }
  char line[KLOG_LINE_MAX];
  if (len > sizeof(line)) { return -EINVAL; }
  if (!vmm_copy_from_user(cell_domain_as(domain), line, buf, len)) { return -EFAULT; }
  size_t start = 0, end = len;
  unsigned priority = 14; // LOG_USER | LOG_INFO. Userspace cannot set LOG_KERN.
  if (len >= 3 && line[0] == '<') {
    unsigned code = 0;
    size_t i = 1;
    while (i < len && line[i] >= '0' && line[i] <= '9' && code < 192) {
      code = 10 * code + line[i++] - '0';
    }
    if (i > 1 && i < len && line[i] == '>' && code < 192) {
      start = i + 1;
      priority = code < 8 ? 8 + code : code;
    }
  }
  if (end > start && line[end - 1] == '\n') { --end; }
  klog_append(priority, line + start, end - start);
  cell_wake_poll_waiters_internal();
  return len;
}
