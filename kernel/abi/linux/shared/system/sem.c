#include "ipc.h"

enum { MAX_SEMS = 256, MAX_OPS = 500, UNDO = 0x1000, GETPID = 11, GETVAL, GETALL, GETNCNT, GETZCNT, SETVAL, SETALL };
struct undo {
  struct undo *next;
  struct domain *domain;
  int adjustment[MAX_SEMS];
};
struct sem_set {
  struct ipc_object obj;
  uint64_t operated;
  unsigned count;
  uint16_t values[MAX_SEMS];
  int pids[MAX_SEMS];
  struct undo *undo;
  struct sem_set *next;
};
static struct sem_set *sets;
struct operation {
  uint16_t num;
  int16_t delta;
  uint16_t flags;
};
struct sem_request {
  unsigned count, blocked;
  int pid;
  struct operation ops[MAX_OPS];
};
static_assert(sizeof(struct sem_request) <= 4096);
struct sem_stat {
  struct ipc_perm perm;
  uint64_t operated, changed, count, unused[2];
};

static void destroy(struct ipc_object *obj) {
  struct sem_set *s = (void *)obj;
  struct sem_set **link = &sets;
  while (*link && *link != s)
    link = &(*link)->next;
  if (*link) *link = s->next;
  while (s->undo) {
    struct undo *u = s->undo;
    s->undo = u->next;
    table_free(u, 1, sizeof(*u));
  }
  size_t cursor = 0;
  struct thread *t;
  while ((t = cell_next_waiter(WAIT_SEM, &cursor)))
    if (t->wait.target == obj->id) cell_finish_wait(t, -43);
  table_free(s, 1, sizeof(*s));
}

int sys_semget(int key, int count, unsigned flags) {
  if (count < 0 || count > MAX_SEMS) return -22;
  struct ipc_object *p;
  int rc = ipc_get(IPC_SEM, key, flags, &p);
  if (rc) return rc;
  if (p) return (unsigned)count > ((struct sem_set *)p)->count ? -22 : p->id;
  if (!count) return -22;
  struct sem_set *s = table_alloc(1, sizeof(*s));
  if (!s) return -12;
  s->count = count;
  s->next = sets;
  sets = s;
  return ipc_publish(&s->obj, IPC_SEM, key, flags, destroy);
}

// Evaluate the whole vector on scratch values, including repeated operations
// on one index. No visible change is made on error or while sleeping.
static int apply(struct sem_set *s, struct domain *d, struct sem_request *r) {
  uint16_t values[MAX_SEMS];
  int adjustment[MAX_SEMS] = {0};
  bool undo = false;
  kmemcpy(values, s->values, s->count * 2);
  for (unsigned i = 0; i < r->count; i++) {
    struct operation op = r->ops[i];
    int v = values[op.num] + op.delta;
    if (v < 0 || (!op.delta && v)) {
      r->blocked = i;
      return op.flags & IPC_NOWAIT ? -11 : CELL_SWITCHED;
    }
    if (v > 32767) return -34;
    values[op.num] = v;
    if (op.flags & UNDO) {
      undo = true;
      adjustment[op.num] -= op.delta;
    }
  }
  if (undo) {
    struct undo *u = s->undo;
    while (u && u->domain != d)
      u = u->next;
    for (unsigned i = 0; i < s->count; i++) {
      int a = adjustment[i] + (u ? u->adjustment[i] : 0);
      if (a < -32768 || a > 32767) return -34;
    }
    if (!u) {
      u = table_alloc(1, sizeof(*u));
      if (!u) return -12;
      u->domain = d;
      u->next = s->undo;
      s->undo = u;
    }
    for (unsigned i = 0; i < s->count; i++)
      u->adjustment[i] += adjustment[i];
  }
  kmemcpy(s->values, values, s->count * 2);
  for (unsigned i = 0; i < r->count; i++)
    s->pids[r->ops[i].num] = r->pid;
  s->operated = cell_realtime_seconds();
  return 0;
}
static void service(struct sem_set *s) {
  bool again;
  do {
    again = false;
    size_t cursor = 0;
    struct thread *t;
    while ((t = cell_next_waiter(WAIT_SEM, &cursor))) {
      if (t->wait.target != s->obj.id || t->domain->zombie) continue;
      int rc = apply(s, t->domain, t->wait.sem);
      if (rc == CELL_SWITCHED) continue;
      cell_finish_wait(t, rc);
      again = true;
    }
  } while (again);
}
void ipc_sem_exit(struct domain *d) {
  for (struct sem_set *s = sets; s; s = s->next) {
    struct undo **link = &s->undo;
    while (*link && (*link)->domain != d)
      link = &(*link)->next;
    if (!*link) continue;
    struct undo *u = *link;
    *link = u->next;
    for (unsigned i = 0; i < s->count; i++) {
      if (!u->adjustment[i]) continue;
      int v = s->values[i] + u->adjustment[i];
      s->values[i] = v < 0 ? 0 : v > 32767 ? 32767 : v;
      s->pids[i] = pidns_local(pidns_active(d), d->id);
    }
    table_free(u, 1, sizeof(*u));
    service(s);
  }
}

int sys_semop(struct trap_frame *f, int id, uint64_t addr, unsigned n, uint64_t timeout) {
  struct sem_set *s = (void *)ipc_lookup(IPC_SEM, id);
  if (!s || !n) return -22;
  if (n > MAX_OPS) return -7;
  uint64_t ticks = 0;
  if (timeout) {
    int64_t ts[2];
    if (ipc_read(ts, timeout, sizeof(ts))) return -14;
    if (ts[0] < 0 || (uint64_t)ts[1] >= 1000000000) return -22;
    ticks = (uint64_t)ts[0] > INT64_MAX / 100 ? INT64_MAX : ts[0] * 100 + (ts[1] + 9999999) / 10000000;
  }
  struct sem_request *r = table_alloc(1, 4096);
  if (!r) return -12;
  r->count = n;
  r->pid = ipc_pid();
  int rc = ipc_read(r->ops, addr, n * sizeof(struct operation));
  unsigned access = 4;
  for (unsigned i = 0; !rc && i < n; i++) {
    if (r->ops[i].num >= s->count) rc = -27;
    if (r->ops[i].delta) access = 2;
  }
  if (!rc && !ipc_allowed(&s->obj, access)) rc = -13;
  if (!rc) rc = apply(s, cell_current_domain_internal(), r);
  if (rc == CELL_SWITCHED) {
    if (!timeout || ticks)
      return cell_block_current(f, (struct thread_wait){.reason = WAIT_SEM,
                                                        .target = id,
                                                        .sem = r,
                                                        .has_deadline = timeout != 0,
                                                        .deadline_tick = cell_uptime_ticks() + ticks});
    rc = -11;
  }
  table_free(r, 1, 4096);
  if (!rc) service(s);
  return rc;
}
int sys_semctl(int id, int num, int cmd, uint64_t arg) {
  struct sem_set *s = (void *)ipc_lookup(IPC_SEM, id);
  if (!s) return -22;
  cmd &= ~0x100;
  if (cmd == IPC_RMID) {
    if (!ipc_owner(&s->obj)) return -1;
    ipc_remove(&s->obj);
    return 0;
  }
  if (cmd == IPC_SET) return ipc_change(&s->obj, arg);
  if (!ipc_allowed(&s->obj, (cmd == SETVAL || cmd == SETALL) ? 2 : 4)) return -13;
  if (cmd == IPC_STAT) {
    struct sem_stat info = {.perm = s->obj.perm, .operated = s->operated, .changed = s->obj.changed, .count = s->count};
    return ipc_write(arg, &info, sizeof(info));
  }
  if (cmd == GETALL) return ipc_write(arg, s->values, 2 * s->count);
  if (cmd != SETALL && (unsigned)num >= s->count) return -22;
  if (cmd == GETPID) return s->pids[num];
  if (cmd == GETVAL) return s->values[num];
  if (cmd == GETNCNT || cmd == GETZCNT) {
    int count = 0;
    size_t cursor = 0;
    struct thread *t;
    while ((t = cell_next_waiter(WAIT_SEM, &cursor))) {
      if (t->wait.target != id) continue;
      struct sem_request *r = t->wait.sem;
      struct operation op = r->ops[r->blocked];
      count += op.num == num && (cmd == GETNCNT ? op.delta < 0 : !op.delta);
    }
    return count;
  }
  if (cmd == SETALL) {
    uint16_t values[MAX_SEMS];
    if (ipc_read(values, arg, 2 * s->count)) return -14;
    for (unsigned i = 0; i < s->count; i++)
      if (values[i] > 32767) return -34;
    kmemcpy(s->values, values, 2 * s->count);
  } else if (cmd == SETVAL) {
    if ((uint32_t)arg > 32767) return -34;
    s->values[num] = arg;
  } else return -22;
  for (unsigned i = 0; i < s->count; i++)
    if (cmd == SETALL || i == (unsigned)num) {
      s->pids[i] = ipc_pid();
      for (struct undo *u = s->undo; u; u = u->next)
        u->adjustment[i] = 0;
    }
  s->obj.changed = cell_realtime_seconds();
  service(s);
  return 0;
}
