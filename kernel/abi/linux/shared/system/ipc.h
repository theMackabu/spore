#pragma once
#include "../usercopy.h"
#include "handlers.h"
#include "lib/mem.h"
#include "mm/table.h"
#include "proc/domain.h"
#include "proc/ipc_namespace.h"
#include "proc/pid_namespace.h"
#include "proc/thread.h"

enum { IPC_CREAT = 01000, IPC_EXCL = 02000, IPC_NOWAIT = 04000, IPC_RMID = 0, IPC_SET = 1, IPC_STAT = 2 };
enum ipc_kind { IPC_MEMORY, IPC_SEM, IPC_MSG, IPC_MQ };
struct ipc_perm {
  int key;
  uint32_t uid, gid, cuid, cgid, mode;
  uint16_t seq, pad;
  uint64_t unused[2];
};
struct ipc_object {
  struct ipc_object *next;
  struct ipc_namespace *ns;
  struct ipc_perm perm;
  int id;
  enum ipc_kind kind;
  uint64_t changed;
  void (*destroy)(struct ipc_object *);
};
struct ipc_object *ipc_lookup(enum ipc_kind kind, int id);
struct ipc_object *ipc_next(enum ipc_kind kind, struct ipc_object *after);
int ipc_get(enum ipc_kind kind, int key, unsigned flags, struct ipc_object **out);
int ipc_publish(struct ipc_object *obj, enum ipc_kind kind, int key, unsigned flags,
                void (*destroy)(struct ipc_object *));
void ipc_remove(struct ipc_object *obj);
bool ipc_allowed(const struct ipc_object *obj, unsigned access);
bool ipc_owner(const struct ipc_object *obj);
int ipc_change(struct ipc_object *obj, uint64_t addr);
static inline int ipc_read(void *data, uint64_t addr, size_t bytes) {
  return syscall_user_readable(addr, bytes) && vmm_copy_from_user(syscall_active_as(), data, addr, bytes) ? 0 : -14;
}
static inline int ipc_write(uint64_t addr, const void *data, size_t bytes) {
  return syscall_user_writable(addr, bytes) && vmm_copy_to_user(syscall_active_as(), addr, data, bytes) ? 0 : -14;
}
static inline int ipc_pid(void) {
  return pidns_self_view(cell_current_domain_internal()->id);
}
