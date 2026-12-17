#include "../iovec.h"
#include "../usercopy.h"
#include "handlers.h"
#include "mm/table.h"
#include "proc/domain.h"
#include "proc/memory.h"
#include "proc/pid_namespace.h"
#include "proc/thread.h"

static int import_vectors(struct iovec64 *v, uint64_t addr, unsigned count) {
  size_t bytes = count * sizeof(*v);
  if (!syscall_user_readable(addr, bytes) || !vmm_copy_from_user(syscall_active_as(), v, addr, bytes)) return -14;
  uint64_t total = 0;
  for (unsigned i = 0; i < count; i++) {
    if (v[i].len > INT64_MAX - total) return -22;
    total += v[i].len;
  }
  return 0;
}

static int64_t transfer(struct domain *source, struct iovec64 *dst, unsigned nl, struct iovec64 *src, unsigned nr) {
  uint8_t buf[512];
  int64_t total = 0;
  while (nl && nr) {
    if (!dst->len) {
      dst++;
      nl--;
      continue;
    }
    if (!src->len) {
      src++;
      nr--;
      continue;
    }
    uint64_t n = src->len < dst->len ? src->len : dst->len;
    if (n > sizeof(buf)) n = sizeof(buf);
    size_t room = 4096 - (src->base & 4095);
    if (n > room) n = room;
    if (!cell_domain_ensure_user_range(source, src->base, n, VMM_ACCESS_READ) ||
        !vmm_copy_from_user(cell_domain_as(source), buf, src->base, n) || !syscall_user_writable(dst->base, n) ||
        !vmm_copy_to_user(syscall_active_as(), dst->base, buf, n))
      return total ? total : -14;
    total += n;
    dst->base += n;
    dst->len -= n;
    src->base += n;
    src->len -= n;
  }
  return total;
}

int64_t sys_process_vm_readv(int pid, uint64_t local, uint64_t nl, uint64_t remote, uint64_t nr, uint64_t flags) {
  if (flags || nl > 1024 || nr > 1024) return -22;
  if (!nl || !nr) return 0;
  struct domain *caller = cell_current_domain_internal();
  struct thread *task = pid > 0 ? cell_find_thread(pidns_global(pidns_current(), pid)) : NULL;
  if (!task || !task->domain || !task->domain->mm) return -3;
  // Other address spaces require an existing opt-in tracing relationship.
  if (task->domain != caller && (task->trace.parent != caller->id || !cell_trace_permitted(caller, task->domain)))
    return -1;
  struct iovec64 *v = table_alloc(nl + nr, sizeof(*v));
  if (!v) return -12;
  int64_t rc = import_vectors(v, local, nl);
  if (!rc) rc = import_vectors(v + nl, remote, nr);
  if (!rc) rc = transfer(task->domain, v, nl, v + nl, nr);
  table_free(v, nl + nr, sizeof(*v));
  return rc;
}
