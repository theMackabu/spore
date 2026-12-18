#include "tty/pty.h"
#include "fs/mount_namespace.h"

#include "arch/regs.h"
#include "lib/kstr.h"
#include "lib/mem.h"
#include "mm/pmm.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/limits.h"
#include "proc/memory.h"
#include "proc/poll.h"
#include "proc/thread.h"

enum {
  EAGAIN = 11,
  EBUSY = 16,
  EFAULT = 14,
  EINVAL = 22,
  EIO = 5,
  ENOENT = 2,
  ENOTTY = 25,
  PTY_BUF_CAP = 8192,
  PTY_RING_PAGES = PTY_BUF_CAP / PAGE_SIZE,
  TTY_OPOST = 0000001,
  TTY_ONLCR = 0000004,
  TTY_ISIG = 0000001,
  TTY_ICANON = 0000002,
  TTY_ECHO = 0000010,
  CELL_O_CLOEXEC = 02000000,
};

struct pty_ring {
  uint64_t pages[PTY_RING_PAGES];
  size_t head;
  size_t len;
};

struct pty {
  bool used;
  struct ramfs *instance;
  unsigned number;
  uint64_t slave_ino;
  char slave_path[16];
  bool unlocked;
  bool slave_closed;
  uint16_t master_refs;
  uint16_t slave_refs;
  uint16_t rows;
  uint16_t cols;
  int foreground_pgrp;
  uint32_t oflag;
  uint32_t lflag;
  uint8_t erase, suspend;
  struct pty_ring to_master;
  struct pty_ring to_slave;
};

static struct pty ptys[CELL_PTY_CAP];
static bool pty_waking;

static void pty_notify(void);

static struct pty *pty_for_file(const struct open_file *file) {
  if (file == NULL || file->type != OPEN_PTY || file->pty_id >= CELL_PTY_CAP || !ptys[file->pty_id].used) {
    return NULL;
  }
  return &ptys[file->pty_id];
}

static size_t ring_room(const struct pty_ring *ring) {
  return PTY_BUF_CAP - ring->len;
}

static char *ring_data(struct pty_ring *ring, size_t index) {
  return (char *)pmm_phys_to_virt(ring->pages[index / PAGE_SIZE]) + index % PAGE_SIZE;
}

static size_t ring_chunk(size_t index, size_t limit) {
  size_t chunk = PTY_BUF_CAP - index;
  size_t page_room = PAGE_SIZE - index % PAGE_SIZE;
  if (chunk > page_room) { chunk = page_room; }
  return chunk < limit ? chunk : limit;
}

static void ring_release(struct pty_ring *ring) {
  for (size_t i = 0; i < PTY_RING_PAGES; ++i) {
    if (ring->pages[i] != 0) { pmm_free_page(ring->pages[i]); }
  }
  *ring = (struct pty_ring){};
}

static bool ring_allocate(struct pty_ring *ring) {
  for (size_t i = 0; i < PTY_RING_PAGES; ++i) {
    ring->pages[i] = pmm_alloc_zero_page();
    if (ring->pages[i] == 0) {
      ring_release(ring);
      return false;
    }
  }
  return true;
}

static bool ring_push(struct pty_ring *ring, char c) {
  if (ring->len >= PTY_BUF_CAP) { return false; }
  size_t index = (ring->head + ring->len) % PTY_BUF_CAP;
  *ring_data(ring, index) = c;
  ++ring->len;
  return true;
}

static int64_t ring_read_to_user(struct domain *domain, struct pty_ring *ring, uint64_t buf, uint64_t len) {
  uint64_t got = 0;
  while (got < len && ring->len != 0) {
    size_t chunk = ring_chunk(ring->head, ring->len);
    if ((uint64_t)chunk > len - got) { chunk = (size_t)(len - got); }
    size_t user_page_room = PAGE_SIZE - (buf + got) % PAGE_SIZE;
    if (chunk > user_page_room) { chunk = user_page_room; }
    if (!vmm_copy_to_user(cell_domain_as(domain), buf + got, ring_data(ring, ring->head), chunk)) {
      return got == 0 ? -EFAULT : (int64_t)got;
    }
    ring->head = (ring->head + chunk) % PTY_BUF_CAP;
    ring->len -= chunk;
    got += chunk;
  }
  return (int64_t)got;
}

static bool suspend_foreground(struct pty *pty) {
  bool found = false;
  for (size_t i = 0; i < cell_domain_slot_limit(); i++) {
    struct domain *d = cell_domain_slot(i);
    if (d && d->used && !d->zombie && d->controlling_tty == (int)(pty - ptys) + 1 &&
        d->pgrp_id == pty->foreground_pgrp) {
      cell_signal_domain(d, 20, NULL);
      found = true;
    }
  }
  return found;
}

static int64_t ring_write_from_user(struct domain *domain, struct pty *pty, struct pty_ring *ring, uint64_t buf,
                                    uint64_t len) {
  uint64_t wrote = 0;
  while (wrote < len && ring_room(ring) != 0) {
    size_t index = (ring->head + ring->len) % PTY_BUF_CAP;
    size_t chunk = ring_chunk(index, ring_room(ring));
    if ((uint64_t)chunk > len - wrote) { chunk = (size_t)(len - wrote); }
    size_t user_page_room = PAGE_SIZE - (buf + wrote) % PAGE_SIZE;
    if (chunk > user_page_room) { chunk = user_page_room; }
    if (!vmm_copy_from_user(cell_domain_as(domain), ring_data(ring, index), buf + wrote, chunk)) {
      return wrote == 0 ? -EFAULT : (int64_t)wrote;
    }
    if (ring == &pty->to_slave && (pty->lflag & TTY_ISIG) && pty->suspend) {
      char *bytes = ring_data(ring, index);
      size_t kept = 0;
      for (size_t i = 0; i < chunk; i++) {
        if ((uint8_t)bytes[i] == pty->suspend && suspend_foreground(pty)) continue;
        bytes[kept++] = bytes[i];
      }
      ring->len += kept;
    } else ring->len += chunk;
    wrote += chunk;
  }
  return (int64_t)wrote;
}

static void append_dec(char *dst, size_t cap, size_t *len, unsigned value) {
  char tmp[10];
  size_t n = 0;
  do {
    tmp[n++] = (char)('0' + (value % 10u));
    value /= 10u;
  } while (value != 0 && n < sizeof(tmp));
  while (n > 0 && *len + 1 < cap) {
    dst[(*len)++] = tmp[--n];
  }
  if (cap != 0) { dst[*len] = '\0'; }
}

static void pty_path(int id, char *out, size_t cap) {
  const char *prefix = "/dev/pts/";
  size_t len = 0;
  while (prefix[len] != '\0' && len + 1 < cap) {
    out[len] = prefix[len];
    ++len;
  }
  if (cap != 0) { out[len] = '\0'; }
  append_dec(out, cap, &len, (unsigned)id);
}

static int pty_slot(struct ramfs *instance, unsigned number) {
  for (int i = 0; i < CELL_PTY_CAP; ++i) {
    if (ptys[i].used && ptys[i].instance == instance && ptys[i].number == number) { return i; }
  }
  return -ENOENT;
}

static int install_pty_fd(struct domain *domain, int id, bool master, uint32_t flags, const char *path) {
  struct open_file *file = cell_alloc_open_file();
  if (file == NULL) { return -12; }
  int fd = cell_find_free_fd(domain, 0);
  if (fd < 0) {
    cell_release_open_file(file);
    return fd;
  }
  file->type = OPEN_PTY;
  file->flags = flags & ~(uint32_t)CELL_O_CLOEXEC;
  file->pty_id = (uint8_t)id;
  file->pty_master = master;
  cell_copy_open_path(file, path);
  cell_assign_fd(domain, fd, file, flags & CELL_O_CLOEXEC);
  return fd;
}

static int open_master(struct ramfs *instance, uint32_t flags, const char *path) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL) { return -12; }
  int id = -1;
  for (int i = 0; i < CELL_PTY_CAP; ++i) {
    if (!ptys[i].used) {
      id = i;
      break;
    }
  }
  if (id < 0) { return -EBUSY; }
  kmemset(&ptys[id], 0, sizeof(ptys[id]));
  if (!ring_allocate(&ptys[id].to_master) || !ring_allocate(&ptys[id].to_slave)) {
    ring_release(&ptys[id].to_master);
    ring_release(&ptys[id].to_slave);
    return -12;
  }
  unsigned number = 0;
  while (pty_slot(instance, number) >= 0) {
    ++number;
  }
  ptys[id].number = number;
  ptys[id].instance = instance;
  if (instance) {
    char *name = ptys[id].slave_path;
    name[0] = '/';
    size_t pos = 1;
    append_dec(name, sizeof(ptys[id].slave_path), &pos, number);
    int index =
      ramfs_device_node(instance, 0, name + 1, RAMFS_DEV_PTS, 0020000 | instance->pts_mode, domain->euid, domain->egid);
    if (index < 0) {
      ring_release(&ptys[id].to_master);
      ring_release(&ptys[id].to_slave);
      return -12;
    }
    struct ramfs_node node;
    ramfs_refresh_node(instance, index, &node);
    ptys[id].slave_ino = node.ino;
    ++instance->refs;
    ++instance->pins;
  }
  ptys[id].used = true;
  ptys[id].master_refs = 1;
  ptys[id].rows = 38;
  ptys[id].cols = 96;
  ptys[id].foreground_pgrp = domain->pgrp_id;
  ptys[id].oflag = TTY_OPOST | TTY_ONLCR;
  ptys[id].lflag = TTY_ISIG | TTY_ICANON | TTY_ECHO;
  ptys[id].erase = 0x7f;
  ptys[id].suspend = 26;
  int fd = install_pty_fd(domain, id, true, flags, path);
  if (fd < 0) {
    if (instance) {
      ramfs_remove(instance, 0, ptys[id].slave_path);
      --instance->pins;
      mountns_put_fs(instance);
    }
    ring_release(&ptys[id].to_master);
    ring_release(&ptys[id].to_slave);
    kmemset(&ptys[id], 0, sizeof(ptys[id]));
  }
  return fd;
}

static int cell_pty_open_slave(int id, uint32_t flags, const char *path) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL) { return -12; }
  if (id < 0 || id >= CELL_PTY_CAP || !ptys[id].used) { return -ENOENT; }
  if (!ptys[id].unlocked) { return -EIO; }
  ++ptys[id].slave_refs;
  int fd = install_pty_fd(domain, id, false, flags, path);
  if (fd < 0) {
    --ptys[id].slave_refs;
  } else {
    ptys[id].slave_closed = false;
  }
  return fd;
}

int cell_pty_open_node(const struct ramfs_node *node, uint32_t flags, const char *path) {
  struct ramfs *instance = node->fs->devpts ? node->fs : NULL;
  if (node->device == RAMFS_DEV_PTMX) { return open_master(instance, flags, path); }
  unsigned number = 0;
  if (!node->name || !*node->name) { return -ENOENT; }
  for (const char *p = node->name; *p; ++p) {
    if (*p < '0' || *p > '9') { return -ENOENT; }
    number = number * 10 + (*p - '0');
    if (number >= CELL_PTY_CAP) { return -ENOENT; }
  }
  int id = pty_slot(instance, number);
  if (id < 0 || (instance && ptys[id].slave_ino != node->ino)) { return -ENOENT; }
  return cell_pty_open_slave(id, flags, path);
}

int cell_pty_open_peer(struct open_file *master, uint32_t flags) {
  struct pty *pty = pty_for_file(master);
  if (pty == NULL || !master->pty_master) { return -ENOTTY; }
  char path[32];
  pty_path(pty->number, path, sizeof(path));
  pty->unlocked = true;
  return cell_pty_open_slave(master->pty_id, flags, path);
}

void cell_pty_release_file(struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  if (pty == NULL) { return; }
  if (file->pty_master) {
    if (pty->master_refs > 0 && !--pty->master_refs) {
      for (size_t i = 0; i < cell_domain_slot_limit(); ++i) {
        struct domain *d = cell_domain_slot(i);
        if (d->used && d->controlling_tty == file->pty_id + 1) { d->controlling_tty = 0; }
      }
      if (pty->instance) { ramfs_remove(pty->instance, 0, pty->slave_path); }
    }
  } else if (pty->slave_refs > 0) {
    pty->slave_closed = --pty->slave_refs == 0;
  }
  if (pty->master_refs == 0 && pty->slave_refs == 0) {
    if (pty->instance) {
      --pty->instance->pins;
      mountns_put_fs(pty->instance);
    }
    ring_release(&pty->to_master);
    ring_release(&pty->to_slave);
    kmemset(pty, 0, sizeof(*pty));
  }
  pty_notify();
}

static bool peer_closed(const struct pty *pty, const struct open_file *file) {
  return file->pty_master ? pty->slave_closed : !pty->master_refs;
}

bool cell_pty_file_readable(const struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  if (pty == NULL) { return false; }
  const struct pty_ring *ring = file->pty_master ? &pty->to_master : &pty->to_slave;
  return ring->len != 0 || peer_closed(pty, file);
}

bool cell_pty_file_writable(const struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  if (pty == NULL) { return false; }
  const struct pty_ring *ring = file->pty_master ? &pty->to_slave : &pty->to_master;
  return !peer_closed(pty, file) && ring_room(ring) != 0;
}

bool cell_pty_file_hup(const struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  if (pty == NULL) { return true; }
  return peer_closed(pty, file);
}

uint64_t cell_pty_read_available(const struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  if (pty == NULL) { return 0; }
  const struct pty_ring *ring = file->pty_master ? &pty->to_master : &pty->to_slave;
  return ring->len;
}

void cell_pty_flush(struct open_file *file, bool input, bool output) {
  struct pty *pty = pty_for_file(file);
  if (!pty) { return; }
  if (file->pty_master ? input : output) { pty->to_master.len = 0; }
  if (file->pty_master ? output : input) { pty->to_slave.len = 0; }
  pty_notify();
}

uint64_t cell_pty_write_pending(const struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  if (pty == NULL) { return 0; }
  const struct pty_ring *ring = file->pty_master ? &pty->to_slave : &pty->to_master;
  return ring->len;
}

int cell_pty_stat(unsigned slot, int *foreground) {
  if (slot >= CELL_PTY_CAP || !ptys[slot].used) { return 0; }
  *foreground = ptys[slot].foreground_pgrp;
  return (136 << 8) | ptys[slot].number;
}

int cell_pty_id(const struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  return pty ? (int)pty->number : -ENOTTY;
}

bool cell_pty_is_master(const struct open_file *file) {
  return pty_for_file(file) != NULL && file->pty_master;
}

bool cell_pty_unlocked(const struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  return pty != NULL && pty->unlocked;
}

int cell_pty_set_locked(struct open_file *file, int locked) {
  struct pty *pty = pty_for_file(file);
  if (pty == NULL || !file->pty_master) { return -ENOTTY; }
  pty->unlocked = locked == 0;
  return 0;
}

uint32_t cell_pty_oflag(const struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  return pty == NULL ? 0 : pty->oflag;
}

void cell_pty_set_oflag(struct open_file *file, uint32_t oflag) {
  struct pty *pty = pty_for_file(file);
  if (pty != NULL) { pty->oflag = oflag; }
}

uint32_t cell_pty_lflag(const struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  return pty == NULL ? 0 : pty->lflag;
}

void cell_pty_set_lflag(struct open_file *file, uint32_t lflag, bool flush_input) {
  struct pty *pty = pty_for_file(file);
  if (!pty) { return; }
  pty->lflag = lflag;
  if (flush_input) {
    pty->to_slave.len = 0;
    pty_notify();
  }
}

uint8_t cell_pty_suspend_char(const struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  return pty ? pty->suspend : 0;
}
void cell_pty_set_suspend_char(struct open_file *file, uint8_t c) {
  struct pty *pty = pty_for_file(file);
  if (pty) pty->suspend = c;
}

uint8_t cell_pty_erase_char(const struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  return pty == NULL ? 0x7f : pty->erase;
}

void cell_pty_set_erase_char(struct open_file *file, uint8_t ch) {
  struct pty *pty = pty_for_file(file);
  if (pty != NULL && ch != 0) { pty->erase = ch; }
}

void cell_pty_get_winsize(const struct open_file *file, uint16_t *rows, uint16_t *cols) {
  struct pty *pty = pty_for_file(file);
  if (rows != NULL) { *rows = pty == NULL ? 38 : pty->rows; }
  if (cols != NULL) { *cols = pty == NULL ? 96 : pty->cols; }
}

void cell_pty_set_winsize(struct open_file *file, uint16_t rows, uint16_t cols) {
  struct pty *pty = pty_for_file(file);
  if (pty == NULL) { return; }
  if (rows != 0) { pty->rows = rows; }
  if (cols != 0) { pty->cols = cols; }
}

int cell_pty_foreground_pgrp(const struct open_file *file) {
  struct pty *pty = pty_for_file(file);
  if (pty == NULL) { return -ENOTTY; }
  if (pty->foreground_pgrp <= 0) {
    struct domain *domain = cell_current_domain_internal();
    if (domain != NULL) { pty->foreground_pgrp = domain->pgrp_id; }
  }
  return pty->foreground_pgrp;
}

int cell_pty_set_foreground_pgrp(struct open_file *file, int pgid) {
  struct pty *pty = pty_for_file(file);
  if (pty == NULL) { return -ENOTTY; }
  if (pgid <= 0) { return -EINVAL; }
  pty->foreground_pgrp = pgid;
  return 0;
}

int64_t cell_pty_read_to_domain(struct domain *domain, struct open_file *file, uint64_t buf, uint64_t len) {
  if (domain == NULL || file == NULL || file->type != OPEN_PTY) { return -9; }
  if (len == 0) { return 0; }
  struct pty *pty = pty_for_file(file);
  if (pty == NULL) { return -EIO; }
  struct pty_ring *ring = file->pty_master ? &pty->to_master : &pty->to_slave;
  if (ring->len == 0) { return peer_closed(pty, file) ? 0 : -EAGAIN; }
  int64_t got = ring_read_to_user(domain, ring, buf, len);
  if (got > 0) { pty_notify(); }
  return got;
}

int64_t cell_pty_write_from_domain(struct domain *domain, struct open_file *file, uint64_t buf, uint64_t len) {
  if (domain == NULL || file == NULL || file->type != OPEN_PTY) { return -9; }
  if (len == 0) { return 0; }
  struct pty *pty = pty_for_file(file);
  if (pty == NULL) { return -EIO; }
  struct pty_ring *ring = file->pty_master ? &pty->to_slave : &pty->to_master;
  if (peer_closed(pty, file)) { return -EIO; }
  if (file->pty_master || (pty->oflag & (TTY_OPOST | TTY_ONLCR)) != (TTY_OPOST | TTY_ONLCR)) {
    int64_t wrote = ring_write_from_user(domain, pty, ring, buf, len);
    if (wrote > 0) { pty_notify(); }
    return wrote == 0 ? -EAGAIN : wrote;
  }
  uint64_t wrote = 0;
  char input[256];
  while (wrote < len) {
    size_t chunk = (size_t)(len - wrote);
    if (chunk > sizeof(input)) { chunk = sizeof(input); }
    size_t page_room = PAGE_SIZE - (buf + wrote) % PAGE_SIZE;
    if (chunk > page_room) { chunk = page_room; }
    if (!vmm_copy_from_user(cell_domain_as(domain), input, buf + wrote, chunk)) {
      if (wrote != 0) { pty_notify(); }
      return wrote == 0 ? -EFAULT : (int64_t)wrote;
    }
    size_t used = 0;
    while (used < chunk) {
      char c = input[used];
      bool map_newline = c == '\n' && (pty->oflag & TTY_OPOST) != 0 && (pty->oflag & TTY_ONLCR) != 0;
      size_t needed = map_newline ? 2u : 1u;
      if (ring_room(ring) < needed) { break; }
      if (map_newline) { (void)ring_push(ring, '\r'); }
      (void)ring_push(ring, c);
      ++used;
    }
    wrote += used;
    if (used != chunk) { break; }
  }
  if (wrote == 0) { return -EAGAIN; }
  if (wrote != 0) { pty_notify(); }
  return (int64_t)wrote;
}

static void wake_pty_waiters(void) {
  if (pty_waking) { return; }
  pty_waking = true;
  size_t cursor = 0;
  struct thread *thread;
  while ((thread = cell_next_waiter(WAIT_PTY, &cursor))) {
    int fd = thread->wait.target;
    if (fd < 0 || fd >= MAX_FDS || cell_file_at(thread->domain, fd) == NULL) {
      cell_finish_wait(thread, -9);
    } else {
      struct open_file *file = cell_file_at(thread->domain, fd);
      int64_t rc = thread->wait.write
                     ? cell_pty_write_from_domain(thread->domain, file, thread->wait.buf, thread->wait.len)
                     : cell_pty_read_to_domain(thread->domain, file, thread->wait.buf, thread->wait.len);
      if (rc == -EAGAIN) { continue; }
      cell_finish_wait(thread, rc);
    }
  }
  pty_waking = false;
  cell_wake_poll_waiters_internal();
}

int cell_block_current_on_pty(int fd, uint64_t buf, uint64_t len, bool write, struct trap_frame *frame) {
  return cell_block_current(
    frame, (struct thread_wait){.reason = WAIT_PTY, .target = fd, .buf = buf, .len = len, .write = write});
}

static void pty_notify(void) {
  wake_pty_waiters();
}
