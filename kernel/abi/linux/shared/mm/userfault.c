#include "../usercopy.h"
#include "abi/linux/shared/open.h"
#include "handlers.h"
#include "mm/pmm.h"
#include "mm/table.h"
#include "proc/domain.h"
#include "proc/epoll.h"
#include "proc/fd.h"
#include "proc/memory.h"
#include "proc/poll.h"
#include "proc/thread.h"

enum {
  API = 0xc018aa3f,
  REGISTER = 0xc020aa00,
  UNREGISTER = 0x8010aa01,
  WAKE = 0x8010aa02,
  COPY = 0xc028aa03,
  ZERO = 0xc020aa04,
  NONBLOCK = 04000
};
struct userfault {
  struct userfault *next;
  struct process_mm *mm;
  struct open_file *file;
  bool initialized;
};
struct fault_msg {
  uint8_t event, pad[7];
  uint64_t flags, addr, tid;
};

static struct thread *pending(struct userfault *ctx) {
  size_t cursor = 0;
  struct thread *t;
  while ((t = cell_next_waiter(WAIT_USERFAULT, &cursor))) {
    if (t->wait.fault_ctx == ctx && !t->wait.fault_read) return t;
  }
  return NULL;
}

static void resume(struct userfault *ctx, uint64_t start, uint64_t end) {
  size_t cursor = 0;
  struct thread *t;
  while ((t = cell_next_waiter(WAIT_USERFAULT, &cursor))) {
    if (t->wait.fault_ctx == ctx && t->wait.fault_addr >= start && t->wait.fault_addr < end) cell_resume_wait(t);
  }
}
void cell_userfault_unmap(struct process_mm *mm, uint64_t start, uint64_t end) {
  for (struct userfault *u = mm->uffds; u; u = u->next)
    resume(u, start, end);
}
void cell_userfault_release(struct process_mm *mm) {
  while (mm->uffds) {
    struct userfault *u = mm->uffds;
    mm->uffds = u->next;
    u->mm = NULL;
    u->next = NULL;
    cell_epoll_file_changed(u->file);
  }
}
static void release(void *state) {
  struct userfault *u = state;
  if (u->mm) {
    struct userfault **link = &u->mm->uffds;
    while (*link && *link != u)
      link = &(*link)->next;
    if (*link) *link = u->next;
    vma_drop_uffd(&u->mm->vmas, u);
    resume(u, 0, UINT64_MAX);
  }
  table_free(u, 1, sizeof(*u));
}

// The saved frame points at a faulting instruction. Resume without writing
// a syscall result into the interrupted thread's argument registers.
bool cell_userfault(struct trap_frame *frame, uint64_t address, enum vmm_access access) {
  struct domain *d = cell_current_domain_internal();
  if (!d || !d->mm || !d->mm->uffds) return false;
  const struct vma *v = vma_lookup(&d->mm->vmas, address);
  if (!v || !v->uffd || !(v->prot & (1u << access)) || vmm_is_mapped(&d->mm->as, address)) return false;
  struct thread *t = cell_current_thread_internal();
  struct userfault *u = v->uffd;
  t->wait = (struct thread_wait){.reason = WAIT_USERFAULT,
                                 .target = -1,
                                 .fault_ctx = u,
                                 .fault_addr = address & ~4095ull,
                                 .fault_write = access == VMM_ACCESS_WRITE};
  t->running_cpu = -1;
  cell_mark_blocked(t);
  cell_epoll_file_changed(u->file);
  cell_wake_poll_waiters_internal();
  cell_schedule(frame);
  return true;
}

static int ready(struct open_file *file, int events) {
  struct userfault *u = file->anon.state;
  if (!u->mm) return CELL_POLLHUP;
  return pending(u) ? events & CELL_POLLIN : 0;
}
static int64_t read_event(int fd, struct open_file *file, uint64_t addr, uint64_t len, struct trap_frame *f) {
  struct userfault *u = file->anon.state;
  if (!u->initialized || len < sizeof(struct fault_msg)) return -22;
  if (!u->mm) return 0;
  struct thread *t = pending(u);
  if (!t) return (file->flags & NONBLOCK) || !f ? -11 : cell_retry_on_io(fd, false, 0, f);
  struct fault_msg msg = {.event = 0x12, .flags = t->wait.fault_write, .addr = t->wait.fault_addr};
  if (!vmm_copy_to_user(syscall_active_as(), addr, &msg, sizeof(msg))) return -14;
  t->wait.fault_read = true;
  cell_epoll_file_changed(file);
  return sizeof(msg);
}
static int input(void *dst, uint64_t addr, unsigned n) {
  return syscall_user_readable(addr, n) && vmm_copy_from_user(syscall_active_as(), dst, addr, n) ? 0 : -14;
}
static int output(uint64_t addr, const void *src, unsigned n) {
  return syscall_user_writable(addr, n) && vmm_copy_to_user(syscall_active_as(), addr, src, n) ? 0 : -14;
}

static int populate(struct userfault *u, uint64_t dst, uint64_t src, uint64_t len, bool copy, uint64_t mode,
                    uint64_t result) {
  if (mode & ~1ull) return -22;
  if (!syscall_user_writable(result, 8)) return -14;
  if (copy && (src + len < src || src + len > USER_VA_LIMIT)) return -14;
  struct user_address_space *as = &u->mm->as;
  int64_t done = 0;
  int err = 0;
  while ((uint64_t)done < len) {
    uint64_t va = dst + done;
    const struct vma *v = vma_lookup(&u->mm->vmas, va);
    if (!v || v->uffd != u) {
      err = -2;
      break;
    }
    if (vmm_is_mapped(as, va)) {
      err = -17;
      break;
    }
    uint64_t pa = pmm_alloc_zero_page();
    if (!pa) {
      err = -12;
      break;
    }
    if (copy && input(pmm_phys_to_virt(pa), src + done, 4096)) err = -14;
    else if (!vmm_map_page(as, va, pa, v->prot)) err = -12;
    if (err) {
      pmm_free_page(pa);
      break;
    }
    done += 4096;
  }
  if (done && !(mode & 1)) resume(u, dst, dst + done);
  int64_t value = done ? done : err;
  if (output(result, &value, 8)) return -14;
  return done && err ? -11 : err;
}

static int64_t control(struct open_file *file, uint32_t request, uint64_t arg) {
  struct userfault *u = file->anon.state;
  if (!u->mm || u->mm != cell_current_domain_internal()->mm) return -1;
  uint64_t a[5] = {0};
  unsigned bytes;
  switch (request) {
  case API:
  case REGISTER:
  case ZERO:
    bytes = 24;
    break;
  case WAKE:
  case UNREGISTER:
    bytes = 16;
    break;
  case COPY:
    bytes = 32;
    break;
  default:
    return -25;
  }
  if (input(a, arg, bytes)) return -14;
  if (request == API) {
    if (u->initialized || a[0] != 0xaa || a[1]) return -22;
    a[2] = (1ull << 63) | 3;
    if (output(arg, a, 24)) return -14;
    u->initialized = true;
    return 0;
  }
  if (!u->initialized) return -22;
  uint64_t start = a[0], len = request == COPY ? a[2] : a[1], end = start + len;
  if ((start & 4095) || (len & 4095) || end <= start || end > USER_VA_LIMIT) return -22;
  if (request == WAKE) {
    resume(u, start, end);
    return 0;
  }
  if (request == COPY || request == ZERO)
    return populate(u, start, a[1], len, request == COPY, request == COPY ? a[3] : a[2], arg + bytes);
  if (request == REGISTER && a[2] != 1) return -22;
  struct vma_list *list = &u->mm->vmas;
  for (uint64_t pos = start; pos < end;) {
    const struct vma *v = vma_lookup(list, pos);
    if (!v || v->type != VMA_ANON || (v->flags & 1) || v->lock) return -22;
    if (v->uffd && v->uffd != u) return -16;
    pos = v->end;
  }
  if (request == REGISTER) {
    a[3] = (1 << 2) | (1 << 3) | (1 << 4);
    if (output(arg + 24, &a[3], 8)) return -14;
  }
  if (!vma_set_uffd(list, start, end, request == REGISTER ? u : NULL)) return -12;
  if (request == UNREGISTER) resume(u, start, end);
  return 0;
}
static const struct anon_ops ops = {
  .name = "anon_inode:[userfaultfd]", .close = release, .read = read_event, .ioctl = control, .poll = ready};

int sys_userfaultfd(unsigned flags) {
  if (flags & ~(1 | LINUX_O_CLOEXEC | NONBLOCK)) return -22;
  struct userfault *u = table_alloc(1, sizeof(*u));
  if (!u) return -12;
  u->mm = cell_current_domain_internal()->mm;
  u->next = u->mm->uffds;
  u->mm->uffds = u;
  int fd = cell_anon_fd(&ops, u, LINUX_O_RDWR | (flags & ~1u));
  if (fd >= 0) u->file = cell_fd_file(fd);
  return fd;
}
