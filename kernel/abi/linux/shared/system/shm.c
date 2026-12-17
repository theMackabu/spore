#include "../mm/handlers.h"
#include "ipc.h"
#include "proc/memory.h"

struct segment {
  struct ipc_object object;
  struct vfs_node node;
  uint64_t size, attached, detached;
  int creator, last;
};
struct shm_info {
  struct ipc_perm perm;
  uint64_t size, attached, detached, changed;
  int creator, last;
  uint64_t count, unused[2];
};
static void destroy(struct ipc_object *obj) {
  struct segment *s = (void *)obj;
  vfs_release_node(&s->node);
  table_free(s, 1, sizeof(*s));
}
static bool match(const struct vma *v, const struct segment *s) {
  return v->type == VMA_FILE && v->file_node.dev_id == s->node.dev_id && v->file_node.ino == s->node.ino;
}

int sys_shmget(int key, uint64_t size, unsigned flags) {
  if (flags & ~03777u) return -95;
  struct ipc_object *obj;
  int rc = ipc_get(IPC_MEMORY, key, flags, &obj);
  if (rc) return rc;
  if (obj) return size > ((struct segment *)obj)->size ? -22 : obj->id;
  if (!size || size > (1ull << 30)) return -22;
  struct vfs_node dir;
  if (!vfs_lookup("/run", &dir) || dir.backend != VFS_RAMFS) return -2;
  struct segment *s = table_alloc(1, sizeof(*s));
  if (!s) return -12;
  rc = vfs_tmpfile(&dir, 0600, cell_current_euid(), cell_current_egid(), false, &s->node);
  if (rc) {
    table_free(s, 1, sizeof(*s));
    return rc;
  }
  if (!vfs_truncate(&s->node, (size + 4095) & ~4095ull) || !vfs_refresh(&s->node, &dir)) {
    destroy(&s->object);
    return -28;
  }
  s->node = dir;
  s->size = size;
  s->creator = ipc_pid();
  return ipc_publish(&s->object, IPC_MEMORY, key, flags, destroy);
}

static unsigned attachments(const struct segment *s) {
  unsigned count = 0;
  for (size_t i = 0; i < cell_domain_slot_limit(); i++) {
    struct domain *d = cell_domain_slot(i);
    if (!d || !d->used || !d->mm) continue;
    const struct vma_list *vmas = &d->mm->vmas;
    uint64_t last = UINT64_MAX;
    for (size_t j = 0; j < vma_count(vmas); j++) {
      const struct vma *v = vma_at(vmas, j);
      if (match(v, s) && v->file_start != last) {
        last = v->file_start;
        count++;
      }
    }
  }
  return count;
}
int sys_shmctl(int id, int cmd, uint64_t addr) {
  struct segment *s = (void *)ipc_lookup(IPC_MEMORY, id);
  if (!s) return -22;
  struct ipc_object *obj = &s->object;
  switch (cmd & ~0x100) {
  case IPC_RMID:
    if (!ipc_owner(obj)) return -1;
    // Mappings retain the inode independently until the last detach or exit.
    ipc_remove(obj);
    return 0;
  case IPC_SET:
    return ipc_change(obj, addr);
  case IPC_STAT: {
    if (!ipc_allowed(obj, 4)) return -13;
    struct shm_info info = {.perm = obj->perm,
                            .size = s->size,
                            .attached = s->attached,
                            .detached = s->detached,
                            .changed = obj->changed,
                            .creator = s->creator,
                            .last = s->last,
                            .count = attachments(s)};
    return ipc_write(addr, &info, sizeof(info));
  }
  default:
    return -22;
  }
}

int64_t sys_shmat(int id, uint64_t addr, unsigned flags) {
  enum { RDONLY = 010000, RND = 020000, REMAP = 040000 };
  struct segment *s = (void *)ipc_lookup(IPC_MEMORY, id);
  if (!s || flags & ~(RDONLY | RND | REMAP)) return -22;
  if (flags & RND) addr &= ~4095ull;
  if ((addr & 4095) || (!addr && (flags & REMAP))) return -22;
  bool writable = !(flags & RDONLY);
  if (!ipc_allowed(&s->object, writable ? 6 : 4)) return -13;
  int64_t rc = linux_map_segment(addr, s->node.size, writable, flags & REMAP, &s->node);
  if (rc >= 0) {
    s->attached = cell_realtime_seconds();
    s->last = ipc_pid();
  }
  return rc;
}

int sys_shmdt(uint64_t addr) {
  if (addr & 4095) return -22;
  struct vma_list *list = cell_domain_vmas(cell_current_domain_internal());
  bool removed = false;
  // mprotect can split an attachment. Never unmap an unrelated replacement.
  for (size_t i = vma_first_ending_after(list, addr); i < vma_count(list);) {
    const struct vma *v = vma_at(list, i);
    if (v->type != VMA_FILE || v->file_start != addr || !v->sysv) {
      i++;
      continue;
    }
    if (!removed)
      for (struct ipc_object *p = ipc_next(IPC_MEMORY, NULL); p; p = ipc_next(IPC_MEMORY, p)) {
        struct segment *s = (void *)p;
        if (match(v, s)) {
          s->last = ipc_pid();
          s->detached = cell_realtime_seconds();
          break;
        }
      }
    if (!cell_remove_vma(v->start, v->end)) return -12;
    removed = true;
  }
  return removed ? 0 : -22;
}
