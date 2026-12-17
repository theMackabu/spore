#include "proc/namespace.h"
#include "fs/mount_namespace.h"
#include "fs/procfs.h"
#include "net/namespace.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/ipc_namespace.h"
#include "proc/pid_namespace.h"
#include "proc/thread.h"
#include "proc/user_namespace.h"
#include "proc/uts.h"

uint64_t namespace_new_ino(void) {
  static uint64_t last = NS_COUNT;
  return ++last;
}

struct namespace_ref namespace_of(const struct domain *d, enum namespace_kind kind) {
  void *object = NULL;
  switch (kind) {
  case NS_MOUNT:
    object = d->mount_ns;
    break;
  case NS_USER:
    object = d->user_ns;
    break;
  case NS_PID:
    object = pidns_active(d);
    break;
  case NS_NET:
    object = d->net_ns;
    break;
  case NS_IPC:
    object = d->ipc_ns;
    break;
  case NS_UTS:
    object = d->uts;
    break;
  default:
    break;
  }
  return (struct namespace_ref){kind, object};
}

const char *namespace_name(enum namespace_kind kind) {
  static const char *const names[NS_COUNT] = {
    [NS_MOUNT] = "mnt", [NS_USER] = "user", [NS_UTS] = "uts", [NS_IPC] = "ipc", [NS_NET] = "net", [NS_PID] = "pid"};
  return names[kind];
}

uint64_t namespace_ino(struct namespace_ref ns) {
  if (!ns.object) { return 1 + ns.kind; }
  switch (ns.kind) {
  case NS_MOUNT:
    return mountns_ino(ns.object);
  case NS_USER:
    return ((struct user_namespace *)ns.object)->ino;
  case NS_PID:
    return pidns_ino(ns.object);
  case NS_NET:
    return ((struct net_namespace *)ns.object)->ino;
  case NS_IPC:
    return ((struct ipc_namespace *)ns.object)->ino;
  case NS_UTS:
    return uts_ino(ns.object);
  default:
    return 0;
  }
}

void namespace_retain(struct namespace_ref ns) {
  switch (ns.kind) {
  case NS_MOUNT:
    mountns_retain(ns.object);
    break;
  case NS_USER:
    userns_retain(ns.object);
    break;
  case NS_PID:
    pidns_retain(ns.object);
    break;
  case NS_NET:
    netns_retain(ns.object);
    break;
  case NS_IPC:
    ipcns_retain(ns.object);
    break;
  case NS_UTS:
    uts_retain(ns.object);
    break;
  default:
    break;
  }
}

void namespace_release(struct namespace_ref ns) {
  switch (ns.kind) {
  case NS_MOUNT:
    mountns_release(ns.object);
    break;
  case NS_USER:
    userns_release(ns.object);
    break;
  case NS_PID:
    pidns_release(ns.object);
    break;
  case NS_NET:
    netns_release(ns.object);
    break;
  case NS_IPC:
    ipcns_release(ns.object);
    break;
  case NS_UTS:
    uts_release(ns.object);
    break;
  default:
    break;
  }
}

static struct user_namespace *owner_of(struct namespace_ref ns) {
  if (!ns.object) { return NULL; }
  switch (ns.kind) {
  case NS_MOUNT:
    return mountns_owner(ns.object);
  case NS_USER:
    return ns.object;
  case NS_UTS:
    return uts_owner(ns.object);
  case NS_PID:
    return pidns_owner(ns.object);
  case NS_NET:
    return ((struct net_namespace *)ns.object)->owner;
  case NS_IPC:
    return ((struct ipc_namespace *)ns.object)->owner;
  default:
    return NULL;
  }
}

int cell_setns(int fd, unsigned flags) {
  static const unsigned types[NS_COUNT] = {
    [NS_MOUNT] = CLONE_NEWNS, [NS_USER] = CLONE_NEWUSER, [NS_PID] = CLONE_NEWPID,
    [NS_NET] = CLONE_NEWNET,  [NS_IPC] = CLONE_NEWIPC,   [NS_UTS] = CLONE_NEWUTS};
  struct open_file *file = cell_fd_file(fd);
  if (!file) { return -9; }
  struct domain *d = cell_current_domain_internal();
  struct domain *target = NULL;
  if (file->type == OPEN_PIDFD) {
    if (!flags || flags & ~(CLONE_NEWNS | CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWIPC | CLONE_NEWUTS)) {
      return -22;
    }
    struct thread *task = cell_find_thread(file->pidfd.id);
    if (!task || file->pidfd.exited) { return -3; }
    target = task->domain;
    if (!vfs_proc_may_inspect(target)) { return -1; }
  } else {
    if (file->type != OPEN_VFS || file->node.backend != VFS_NSFS) { return -22; }
    unsigned type = types[file->node.ns.kind];
    if (flags && flags != type) { return -22; }
    flags = type;
  }
  // Namespace memberships live on the domain. Do not switch siblings
  // behind their backs. Check a pidfd's entire request before committing.
  if (d->refcount != 1) { return -22; }
  struct namespace_ref selected[NS_COUNT];
  for (unsigned k = 0; k < NS_COUNT; ++k) {
    if (!(flags & types[k])) { continue; }
    struct namespace_ref ns = target ? namespace_of(target, k) : file->node.ns;
    if (k == NS_USER && ns.object == d->user_ns) { return -22; }
    if (k == NS_PID && !pidns_can_join(pidns_active(d), ns.object)) { return -22; }
    if (!cell_ns_capable(owner_of(ns), CAP_SYS_ADMIN) || !cell_ns_capable(d->user_ns, CAP_SYS_ADMIN)) { return -1; }
    if (k == NS_MOUNT && (!cell_ns_capable(d->user_ns, CAP_SYS_CHROOT) || d->cwd_covered_mount || d->chroot[1])) {
      return -1;
    }
    selected[k] = ns;
  }
  for (unsigned k = 0; k < NS_COUNT; ++k) {
    if (!(flags & types[k])) { continue; }
    struct namespace_ref old = namespace_of(d, k);
    struct namespace_ref ns = selected[k];
    namespace_retain(ns);
    switch (k) {
    case NS_USER:
      d->user_ns = ns.object;
      cell_current_thread_internal()->capabilities = cell_initial_caps();
      break;
    case NS_MOUNT:
      d->mount_ns = ns.object;
      break;
    case NS_UTS:
      d->uts = ns.object;
      break;
    case NS_PID:
      old.object = d->child_pid_ns;
      d->child_pid_ns = ns.object;
      break;
    case NS_NET:
      d->net_ns = ns.object;
      break;
    case NS_IPC:
      d->ipc_ns = ns.object;
      break;
    }
    namespace_release(old);
  }
  return 0;
}
