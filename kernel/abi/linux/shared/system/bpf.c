#include "../usercopy.h"
#include "abi/linux/shared/open.h"
#include "handlers.h"
#include "lib/mem.h"
#include "mm/table.h"
#include "proc/fd.h"

// Data maps only. No program loader, kernel pointers, or attachment hooks.
enum {
  CREATE,
  LOOKUP,
  UPDATE,
  DELETE,
  NEXT,
  POP = 21,
  FREEZE = 22,
  HASH = 1,
  ARRAY = 2,
  READ_ONLY = 8,
  WRITE_ONLY = 16
};
enum { MAP_BYTES = 1024 * 1024, TOTAL_BYTES = 16 * MAP_BYTES };
struct create {
  uint32_t type, key_size, value_size, limit, flags, inner_fd, numa;
  char name[16];
};
struct elem {
  uint32_t fd, pad;
  uint64_t key, value, flags;
};
struct map {
  struct create attr;
  unsigned bytes, stride;
  bool frozen;
  uint8_t slots[];
};
static unsigned allocated;

static void release(void *state) {
  struct map *m = state;
  allocated -= m->bytes;
  table_free(m, 1, m->bytes);
}
static const struct anon_ops map_ops = {.name = "anon_inode:bpf-map", .close = release};

static int create(const struct create *a) {
  if (a->type != ARRAY && a->type != HASH) return -95;
  if ((a->flags & ~(READ_ONLY | WRITE_ONLY)) || a->inner_fd || a->numa) return -95;
  if (a->flags == (READ_ONLY | WRITE_ONLY) || !a->key_size || !a->value_size || !a->limit ||
      (a->type == ARRAY && a->key_size != 4))
    return -22;
  if (a->limit > 65536 || a->key_size > 512 || a->value_size > 65536) return -7;
  uint64_t stride = a->value_size + (a->type == HASH ? 1 + a->key_size : 0);
  uint64_t bytes = sizeof(struct map) + stride * a->limit;
  if (bytes > MAP_BYTES) return -7;
  if (bytes > TOTAL_BYTES - allocated) return -12;
  struct map *m = table_alloc(1, bytes);
  if (!m) return -12;
  allocated += bytes;
  m->attr = *a;
  m->stride = stride;
  m->bytes = bytes;
  unsigned mode = (a->flags & READ_ONLY) ? LINUX_O_RDONLY : (a->flags & WRITE_ONLY) ? LINUX_O_WRONLY : LINUX_O_RDWR;
  return cell_anon_fd(&map_ops, m, mode | LINUX_O_CLOEXEC);
}

static int output(uint64_t addr, const void *value, unsigned size) {
  return syscall_user_writable(addr, size) && vmm_copy_to_user(syscall_active_as(), addr, value, size) ? 0 : -14;
}

static int element(unsigned cmd, const struct elem *e) {
  struct map *m = cell_anon_state(e->fd, &map_ops);
  if (!m) return -9;
  struct create *a = &m->attr;
  bool writing = cmd == UPDATE || cmd == DELETE || cmd == POP || cmd == FREEZE;
  if ((writing && (m->frozen || (a->flags & READ_ONLY))) || ((!writing || cmd == POP) && (a->flags & WRITE_ONLY)))
    return -1;
  if (cmd == FREEZE) {
    m->frozen = true;
    return 0;
  }
  if (e->flags > (cmd == UPDATE ? 2u : 0u)) return -22;
  uint8_t key[512] = {0};
  if ((cmd != NEXT || e->key) && (!syscall_user_readable(e->key, a->key_size) ||
                                  !vmm_copy_from_user(syscall_active_as(), key, e->key, a->key_size)))
    return -14;
  unsigned i = 0, empty = a->limit;
  bool array = a->type == ARRAY;
  if (array) {
    kmemcpy(&i, key, 4);
  } else {
    for (; i < a->limit; i++) {
      uint8_t *slot = m->slots + i * m->stride;
      if (!*slot) {
        if (empty == a->limit) empty = i;
      } else if (!kmemcmp(slot + 1, key, a->key_size)) break;
    }
  }
  bool found = i < a->limit;
  if (cmd == NEXT) {
    i = found && e->key ? i + 1 : 0;
    if (!array)
      while (i < a->limit && !m->slots[i * m->stride])
        i++;
    if (i >= a->limit) return -2;
    return output(e->value, array ? (void *)&i : m->slots + i * m->stride + 1, a->key_size);
  }
  if (cmd == UPDATE) {
    if (found && e->flags == 1) return -17;
    if (!found && array) return -7;
    if (!found && e->flags == 2) return -2;
    if (!found) i = empty;
    if (i >= a->limit) return -7;
  } else if (!found) return -2;
  if (array && (cmd == DELETE || cmd == POP)) return -22;
  uint8_t *slot = m->slots + i * m->stride;
  uint8_t *value = slot + (array ? 0 : 1 + a->key_size);
  if (cmd == UPDATE) {
    if (!syscall_user_readable(e->value, a->value_size) ||
        !vmm_copy_from_user(syscall_active_as(), value, e->value, a->value_size))
      return -14;
    if (!array) {
      kmemcpy(slot + 1, key, a->key_size);
      *slot = 1;
    }
    return 0;
  }
  if (cmd != DELETE && output(e->value, value, a->value_size)) return -14;
  if (cmd != LOOKUP) *slot = 0;
  return 0;
}

int sys_bpf(unsigned cmd, uint64_t addr, unsigned size) {
  if (cmd > NEXT && cmd != POP && cmd != FREEZE) return -95;
  if (size > 4096) return -7;
  union {
    struct create create;
    struct elem elem;
  } a = {0};
  unsigned known = cmd == CREATE ? sizeof(a.create) : cmd == FREEZE ? 4 : sizeof(a.elem);
  if (!syscall_user_readable(addr, size) ||
      !vmm_copy_from_user(syscall_active_as(), &a, addr, size < known ? size : known))
    return -14;
  for (unsigned i = known; i < size; i++) {
    uint8_t extra;
    if (!vmm_copy_from_user(syscall_active_as(), &extra, addr + i, 1)) return -14;
    if (extra) return -7;
  }
  return cmd == CREATE ? create(&a.create) : element(cmd, &a.elem);
}
