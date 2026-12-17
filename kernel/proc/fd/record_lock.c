#include "record_lock.h"
#include "mm/pool.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/thread.h"

struct record {
  struct record_lock_range range;
  uint64_t ino, dev;
  enum vfs_backend backend;
  struct record *next;
};

static struct record *records;
static struct object_pool pool;

static bool same_inode(const struct record *lock, const struct open_file *file) {
  return lock->ino == file->node.ino && lock->dev == file->node.dev_id && lock->backend == file->node.backend;
}

static bool overlaps(const struct record_lock_range *a, const struct record_lock_range *b) {
  return a->start < b->end && b->start < a->end;
}

static void remove_record(struct record **slot) {
  struct record *old = *slot;
  *slot = old->next;
  pool_free(&pool, old);
}

static void wake_waiters(void);

static bool same_owner(const struct record_lock_range *a, const struct record_lock_range *b) {
  return a->owner == b->owner && a->ofd == b->ofd;
}

void cell_record_unlock_file(int owner, const struct open_file *file) {
  if (!records || file->type != OPEN_VFS) { return; }
  struct record_lock_range key = {.owner = owner, .ofd = owner ? NULL : file};
  struct record **slot = &records;
  while (*slot) {
    if (same_owner(&(*slot)->range, &key) && same_inode(*slot, file)) {
      remove_record(slot);
    } else {
      slot = &(*slot)->next;
    }
  }
  wake_waiters();
}

static int update_lock(struct open_file *file, struct record_lock_range *range, bool query) {
  struct record *split = NULL;
  for (struct record *p = records; p; p = p->next) {
    if (!same_inode(p, file) || !overlaps(&p->range, range)) { continue; }
    if (!same_owner(&p->range, range)) {
      if (range->type == RECORD_UNLOCK || (range->type == RECORD_READ && p->range.type == RECORD_READ)) { continue; }
      if (!query) { return -11; }
      *range = p->range;
      return 0;
    }
    if (!query && p->range.start <= range->start && p->range.end >= range->end && p->range.type == range->type) {
      return 0;
    }
    if (p->range.start < range->start && range->end < p->range.end && p->range.type != range->type) { split = p; }
  }
  if (query) {
    range->type = RECORD_UNLOCK;
    return 0;
  }
  if (!pool.limit) { pool_init(&pool, sizeof(struct record), SIZE_MAX); }
  struct record *added = NULL;
  if (range->type != RECORD_UNLOCK) {
    added = pool_alloc(&pool);
    if (!added) { return -37; }
    *added =
      (struct record){.range = *range, .ino = file->node.ino, .dev = file->node.dev_id, .backend = file->node.backend};
  }
  if (split) {
    struct record *right = pool_alloc(&pool);
    if (!right) {
      if (added) { pool_free(&pool, added); }
      return -37;
    }
    *right = *split;
    right->range.start = range->end;
    split->range.end = range->start;
    split->next = right;
  }
  struct record **slot = &records;
  while (*slot) {
    struct record *p = *slot;
    if (same_owner(&p->range, range) && same_inode(p, file)) {
      if (added && p->range.type == range->type && p->range.start <= range->end && range->start <= p->range.end) {
        if (p->range.start < added->range.start) { added->range.start = p->range.start; }
        if (p->range.end > added->range.end) { added->range.end = p->range.end; }
        remove_record(slot);
        continue;
      }
      if (overlaps(&p->range, range)) {
        if (p->range.start < range->start) {
          p->range.end = range->start;
        } else if (p->range.end > range->end) {
          p->range.start = range->end;
        } else {
          remove_record(slot);
          continue;
        }
      }
    }
    slot = &p->next;
  }
  if (added) {
    added->next = records;
    records = added;
  }
  return 0;
}

static void wake_waiters(void) {
  static bool waking, rescan;
  if (waking) {
    rescan = true;
    return;
  }
  waking = true;
  do {
    rescan = false;
    size_t cursor = 0;
    struct thread *t;
    while ((t = cell_next_waiter(WAIT_RECORD_LOCK, &cursor))) {
      struct open_file *file = t->wait.held_file;
      struct record_lock_range range = {.start = t->wait.lock_start,
                                        .end = t->wait.lock_end,
                                        .type = t->wait.lock_type,
                                        .owner = t->wait.ofd ? 0 : t->domain->id,
                                        .ofd = t->wait.ofd ? file : NULL};
      int rc = !t->wait.ofd && cell_file_at(t->domain, t->wait.target) != file ? -9 : update_lock(file, &range, false);
      if (rc != -11) { cell_finish_wait(t, rc); }
    }
  } while (rescan);
  waking = false;
}

int cell_record_lock(struct open_file *file, struct record_lock_range *range, bool query) {
  int rc = update_lock(file, range, query);
  if (!rc && !query) { wake_waiters(); }
  return rc;
}
