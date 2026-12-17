#include "proc/landlock.h"
#include "../usercopy.h"
#include "abi/linux/shared/open.h"
#include "handlers.h"
#include "lib/kstr.h"
#include "lib/mem.h"
#include "mm/table.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/thread.h"

// Immutable rule tails let a ruleset descriptor grow without changing a
// policy that has already been applied or inherited.
struct rule {
  struct rule *next;
  unsigned refs, allow;
  struct vfs_node node;
};
struct ruleset {
  struct rule *rules;
  unsigned handled, count;
};
struct landlock {
  struct landlock *parent;
  struct ruleset policy;
  unsigned depth, refs;
};

static void release_rules(struct rule *rule) {
  while (rule && !--rule->refs) {
    struct rule *next = rule->next;
    vfs_release_node(&rule->node);
    table_free(rule, 1, sizeof(*rule));
    rule = next;
  }
}
static void close_ruleset(void *state) {
  struct ruleset *s = state;
  release_rules(s->rules);
  table_free(s, 1, sizeof(*s));
}
static const struct anon_ops ops = {.name = "anon_inode:[landlock-ruleset]", .close = close_ruleset};

struct landlock *landlock_retain(struct landlock *layer) {
  if (layer) layer->refs++;
  return layer;
}
void landlock_release(struct landlock *layer) {
  while (layer && !--layer->refs) {
    struct landlock *parent = layer->parent;
    release_rules(layer->policy.rules);
    table_free(layer, 1, sizeof(*layer));
    layer = parent;
  }
}

int sys_landlock_create(uint64_t addr, uint64_t size, unsigned flags) {
  if (flags) return flags == 1 && !addr && !size ? 1 : -22;
  if (size < 8) return -22;
  if (size > 4096) return -7;
  uint64_t mask = 0;
  if (!syscall_user_readable(addr, size) || !vmm_copy_from_user(syscall_active_as(), &mask, addr, 8)) return -14;
  for (unsigned i = 8; i < size; i++) {
    uint8_t byte;
    if (!vmm_copy_from_user(syscall_active_as(), &byte, addr + i, 1)) return -14;
    if (byte) return -7;
  }
  if (mask & ~(uint64_t)LL_ALL) return -22;
  if (!mask) return -42;
  struct ruleset *s = table_alloc(1, sizeof(*s));
  if (!s) return -12;
  s->handled = mask;
  return cell_anon_fd(&ops, s, LINUX_O_RDWR | LINUX_O_CLOEXEC);
}
int sys_landlock_add(int fd, unsigned type, uint64_t addr, unsigned flags) {
  if (type != 1 || flags) return -22;
  struct ruleset *s = cell_anon_state(fd, &ops);
  if (!s) return -9;
  struct __attribute__((packed)) {
    uint64_t allow;
    int parent;
  } in;
  if (!syscall_user_readable(addr, sizeof(in)) || !vmm_copy_from_user(syscall_active_as(), &in, addr, sizeof(in)))
    return -14;
  if (!in.allow) return -42;
  if (in.allow & ~(uint64_t)s->handled) return -22;
  struct open_file *file = cell_fd_file(in.parent);
  if (!file || file->type != OPEN_VFS) return -9;
  struct vfs_node node;
  if (!cell_fd_stat(in.parent, &node)) return -9;
  if (node.backend != VFS_EXT2 && node.backend != VFS_RAMFS) return -95;
  if (!node.is_dir && (in.allow & ~(LL_EXEC | LL_READ | LL_WRITE))) return -22;
  if (s->count >= 1024) return -7;
  struct rule *r = table_alloc(1, sizeof(*r));
  if (!r) return -12;
  if (!vfs_retain_node(&node)) {
    table_free(r, 1, sizeof(*r));
    return -12;
  }
  r->refs = 1;
  r->next = s->rules;
  r->node = node;
  r->allow = in.allow;
  s->rules = r;
  s->count++;
  return 0;
}
int sys_landlock_restrict(int fd, unsigned flags) {
  if (flags) return -22;
  struct thread *t = cell_current_thread_internal();
  struct domain *d = t->domain;
  if (!t->no_new_privs && !cell_capable(CAP_SYS_ADMIN)) return -1;
  if (d->refcount != 1) return -95;
  struct ruleset *s = cell_anon_state(fd, &ops);
  if (!s) return -9;
  if (d->landlock && d->landlock->depth >= 16) return -7;
  struct landlock *layer = table_alloc(1, sizeof(*layer));
  if (!layer) return -12;
  layer->refs = 1;
  layer->parent = d->landlock;
  layer->depth = d->landlock ? d->landlock->depth + 1 : 1;
  layer->policy = *s;
  if (s->rules) s->rules->refs++;
  d->landlock = layer;
  return 0;
}

static bool same(const struct vfs_node *a, const struct vfs_node *b) {
  return a->backend == b->backend && a->dev_id == b->dev_id && a->ino == b->ino &&
         (a->backend != VFS_RAMFS || a->ramfs.fs == b->ramfs.fs);
}
static size_t parent_length(const char *path) {
  size_t n = kstrlen(path);
  while (n > 1 && path[n - 1] == '/')
    n--;
  while (n > 1 && path[n - 1] != '/')
    n--;
  return n > 1 ? n - 1 : 1;
}
bool landlock_allowed(const char *path, const struct vfs_node *target, unsigned rights) {
  const struct domain *d = cell_current_domain_internal();
  if (!d || !d->landlock || !rights) return true;
  unsigned need[16] = {0}, remaining = 0;
  for (struct landlock *l = d->landlock; l; l = l->parent) {
    need[l->depth - 1] = rights & l->policy.handled;
    remaining |= need[l->depth - 1];
  }
  if (!remaining) return true;
  const char *root = cell_current_chroot();
  size_t prefix = root[1] ? kstrlen(root) : 0;
  if (!path || path[0] != '/' || (prefix && (!starts_with(path, root) || (path[prefix] && path[prefix] != '/'))))
    return false;
  const char *relative = path[prefix] ? path + prefix : "/";
  char resolved[CELL_PATH_MAX];
  if (vfs_walk(root, "/", 1, relative, kstrlen(relative), true, resolved, sizeof(resolved))) return false;
  for (;;) {
    struct vfs_node node;
    if (!vfs_lookup(resolved, &node) || (target && !same(target, &node))) return false;
    target = NULL;
    remaining = 0;
    for (struct landlock *l = d->landlock; l; l = l->parent) {
      unsigned *mask = &need[l->depth - 1];
      for (const struct rule *r = l->policy.rules; *mask && r; r = r->next) {
        if (same(&r->node, &node)) *mask &= ~r->allow;
      }
      remaining |= *mask;
    }
    if (!remaining) return true;
    if (!resolved[1] || str_eq(resolved, root)) return false;
    resolved[parent_length(resolved)] = 0;
  }
}
bool landlock_entry(const char *path, unsigned rights) {
  if (!cell_current_domain_internal()->landlock) return true;
  char parent[CELL_PATH_MAX];
  size_t n = parent_length(path);
  if (n >= sizeof(parent)) return false;
  kmemcpy(parent, path, n);
  parent[n] = 0;
  return landlock_allowed(parent, NULL, rights);
}
static unsigned make_right(unsigned mode) {
  switch (mode & 0170000) {
  case 0040000:
    return LL_DIR;
  case 0010000:
    return LL_FIFO;
  case 0120000:
    return LL_SYM;
  case 0140000:
    return LL_SOCK;
  case 0020000:
    return LL_CHAR;
  case 0060000:
    return LL_BLOCK;
  default:
    return LL_REG;
  }
}
int landlock_move(const char *old, const char *new_path, bool link) {
  if (!cell_current_domain_internal()->landlock) return 0;
  // ABI 1 forbids reparenting, even when both directories have rules.
  size_t n = parent_length(old);
  if (n != parent_length(new_path) || kmemcmp(old, new_path, n)) return -18;
  struct vfs_node src, dst;
  if (!vfs_lstat(old, &src)) return -2;
  unsigned rights = make_right(src.mode);
  if (!link) {
    rights |= src.is_dir ? LL_RMDIR : LL_UNLINK;
    if (vfs_lstat(new_path, &dst)) rights |= dst.is_dir ? LL_RMDIR : LL_UNLINK;
  }
  return landlock_entry(new_path, rights) ? 0 : -13;
}
