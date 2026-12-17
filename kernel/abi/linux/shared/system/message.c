#include "message.h"
#include "arch/regs.h"

enum { NOERROR = 010000, EXCEPT = 020000, COPY = 040000, MAX_BYTES = 16384, MAX_SIZE = 8192 };
struct sysv_queue {
  struct ipc_object obj;
  struct messages messages;
  unsigned capacity;
  uint64_t sent, received;
  int sender, receiver;
};
struct msg_stat {
  struct ipc_perm perm;
  uint64_t sent, received, changed, bytes, count, capacity;
  int sender, receiver;
  uint64_t unused[2];
};

// Limit actual backing pages, including zero-length messages.
static unsigned pages;
static unsigned cost(unsigned len) {
  return (sizeof(struct message) + len + 4095) / 4096;
}
int message_put(struct messages *q, int64_t type, uint64_t addr, unsigned len, bool priority) {
  if (cost(len) + pages > 8192) return -12;
  struct message *m = table_alloc(1, sizeof(*m) + len);
  if (!m) return -12;
  if (len && ipc_read(m->data, addr, len)) {
    table_free(m, 1, sizeof(*m) + len);
    return -14;
  }
  m->type = type;
  m->len = len;
  struct message **slot = &q->first;
  while (*slot && (!priority || (*slot)->type >= type))
    slot = &(*slot)->next;
  m->next = *slot;
  *slot = m;
  q->count++;
  q->bytes += len;
  pages += cost(len);
  return 0;
}
void message_remove(struct messages *q, struct message **slot) {
  struct message *m = *slot;
  *slot = m->next;
  q->count--;
  q->bytes -= m->len;
  pages -= cost(m->len);
  table_free(m, 1, sizeof(*m) + m->len);
}
void message_clear(struct messages *q) {
  while (q->first)
    message_remove(q, &q->first);
}

// Restart before any bytes have been consumed. An id cannot be reused.
static void wake(int id, bool senders, bool removed) {
  size_t cursor = 0;
  struct thread *t;
  while ((t = cell_next_waiter(WAIT_MSG, &cursor))) {
    if (t->wait.target != id || (!removed && t->wait.write != senders)) continue;
    if (removed) cell_finish_wait(t, -43);
    else if (!arch_restart_syscall(&t->tf)) cell_finish_wait(t, -4);
    else {
      t->trace.replay = t->trace.syscalls;
      cell_resume_wait(t);
    }
  }
}
static void destroy(struct ipc_object *p) {
  struct sysv_queue *q = (void *)p;
  wake(p->id, false, true);
  message_clear(&q->messages);
  table_free(q, 1, sizeof(*q));
}

int sys_msgget(int key, unsigned flags) {
  struct ipc_object *p;
  int rc = ipc_get(IPC_MSG, key, flags, &p);
  if (rc || p) return rc ? rc : p->id;
  struct sysv_queue *q = table_alloc(1, sizeof(*q));
  if (!q) return -12;
  q->capacity = MAX_BYTES;
  return ipc_publish(&q->obj, IPC_MSG, key, flags, destroy);
}

int sys_msgctl(int id, int cmd, uint64_t addr) {
  struct sysv_queue *q = (void *)ipc_lookup(IPC_MSG, id);
  if (!q) return -22;
  struct msg_stat info = {0};
  switch (cmd & ~0x100) {
  case IPC_RMID:
    if (!ipc_owner(&q->obj)) return -1;
    ipc_remove(&q->obj);
    return 0;
  case IPC_STAT:
    if (!ipc_allowed(&q->obj, 4)) return -13;
    info = (struct msg_stat){.perm = q->obj.perm,
                             .sent = q->sent,
                             .received = q->received,
                             .changed = q->obj.changed,
                             .bytes = q->messages.bytes,
                             .count = q->messages.count,
                             .capacity = q->capacity,
                             .sender = q->sender,
                             .receiver = q->receiver};
    return ipc_write(addr, &info, sizeof(info));
  case IPC_SET: {
    if (ipc_read(&info, addr, sizeof(info))) return -14;
    if (info.capacity > MAX_BYTES) return -1;
    int rc = ipc_change(&q->obj, addr);
    if (rc) return rc;
    q->capacity = info.capacity;
    wake(id, true, false);
    return 0;
  }
  default:
    return -22;
  }
}

int sys_msgsnd(struct trap_frame *f, int id, uint64_t addr, uint64_t size, unsigned flags) {
  struct sysv_queue *q = (void *)ipc_lookup(IPC_MSG, id);
  if (!q || size > MAX_SIZE) return -22;
  if (!ipc_allowed(&q->obj, 2)) return -13;
  int64_t type;
  if (ipc_read(&type, addr, 8)) return -14;
  if (type <= 0) return -22;
  if (q->messages.count >= q->capacity || q->messages.bytes + size > q->capacity) {
    if (flags & IPC_NOWAIT) return -11;
    return cell_block_current(f, (struct thread_wait){.reason = WAIT_MSG, .target = id, .write = true});
  }
  int rc = message_put(&q->messages, type, addr + 8, size, false);
  if (!rc) {
    q->sent = cell_realtime_seconds();
    q->sender = ipc_pid();
    wake(id, false, false);
  }
  return rc;
}
static struct message **select_message(struct messages *q, int64_t type, unsigned flags) {
  struct message **best = NULL;
  int64_t index = 0;
  for (struct message **slot = &q->first; *slot; slot = &(*slot)->next) {
    int64_t t = (*slot)->type;
    if (flags & COPY) {
      if (index++ == type) return slot;
      continue;
    }
    if (!type) return slot;
    if (type > 0) {
      if ((flags & EXCEPT) ? t != type : t == type) return slot;
    } else if ((uint64_t)t <= 0 - (uint64_t)type && (!best || t < (*best)->type)) best = slot;
  }
  return best;
}
int sys_msgrcv(struct trap_frame *f, int id, uint64_t addr, uint64_t size, int64_t type, unsigned flags) {
  struct sysv_queue *q = (void *)ipc_lookup(IPC_MSG, id);
  if (!q || size > INT64_MAX || ((flags & COPY) && (!(flags & IPC_NOWAIT) || (flags & EXCEPT)))) return -22;
  if (!ipc_allowed(&q->obj, 4)) return -13;
  struct message **slot = select_message(&q->messages, type, flags);
  if (!slot) {
    if (flags & IPC_NOWAIT) return -42;
    return cell_block_current(f, (struct thread_wait){.reason = WAIT_MSG, .target = id});
  }
  struct message *m = *slot;
  if (m->len > size && !(flags & NOERROR)) return -7;
  unsigned n = m->len > size ? size : m->len;
  if (ipc_write(addr, &m->type, 8) || (n && ipc_write(addr + 8, m->data, n))) return -14;
  if (!(flags & COPY)) {
    message_remove(&q->messages, slot);
    q->received = cell_realtime_seconds();
    q->receiver = ipc_pid();
    wake(id, true, false);
  }
  return n;
}
