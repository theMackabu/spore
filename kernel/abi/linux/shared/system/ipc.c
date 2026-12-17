#include "ipc.h"

static struct ipc_object *objects;
static unsigned next_id, live;

struct ipc_object *ipc_next(enum ipc_kind kind, struct ipc_object *after) {
  struct ipc_namespace *ns = cell_current_domain_internal()->ipc_ns;
  for (struct ipc_object *p = after ? after->next : objects; p; p = p->next)
    if (p->ns == ns && p->kind == kind) return p;
  return NULL;
}
struct ipc_object *ipc_lookup(enum ipc_kind kind, int id) {
  for (struct ipc_object *p = ipc_next(kind, NULL); p; p = ipc_next(kind, p))
    if (p->id == id) return p;
  return NULL;
}
static bool admin(const struct ipc_object *p) {
  return cell_ns_capable(p->ns ? p->ns->owner : NULL, CAP_SYS_ADMIN);
}
bool ipc_owner(const struct ipc_object *p) {
  unsigned uid = cell_current_euid();
  return uid == p->perm.uid || uid == p->perm.cuid || admin(p);
}
bool ipc_allowed(const struct ipc_object *p, unsigned access) {
  unsigned shift = cell_current_euid() == p->perm.uid ? 6 : cell_in_group(p->perm.gid) ? 3 : 0;
  return ((p->perm.mode >> shift) & access) == access || admin(p);
}
int ipc_change(struct ipc_object *p, uint64_t addr) {
  if (!ipc_owner(p)) return -1;
  struct ipc_perm perm;
  if (ipc_read(&perm, addr, sizeof(perm))) return -14;
  if (!admin(p) && ((perm.uid != p->perm.uid && perm.uid != cell_current_euid()) ||
                    (perm.gid != p->perm.gid && !cell_in_group(perm.gid))))
    return -1;
  p->perm.uid = perm.uid;
  p->perm.gid = perm.gid;
  p->perm.mode = perm.mode & 0777;
  p->changed = cell_realtime_seconds();
  return 0;
}
int ipc_get(enum ipc_kind kind, int key, unsigned flags, struct ipc_object **out) {
  *out = NULL;
  if (!key) return 0;
  for (struct ipc_object *p = ipc_next(kind, NULL); p; p = ipc_next(kind, p)) {
    if (p->perm.key != key) continue;
    if ((flags & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL)) return -17;
    if (!ipc_allowed(p, (flags | (flags >> 3) | (flags >> 6)) & 7)) return -13;
    *out = p;
    return 0;
  }
  return flags & IPC_CREAT ? 0 : -2;
}
int ipc_publish(struct ipc_object *p, enum ipc_kind kind, int key, unsigned flags,
                void (*destroy)(struct ipc_object *)) {
  if (live >= 1024 || next_id >= INT32_MAX) {
    destroy(p);
    return -28;
  }
  p->id = ++next_id;
  p->kind = kind;
  p->destroy = destroy;
  p->ns = cell_current_domain_internal()->ipc_ns;
  p->changed = cell_realtime_seconds();
  p->perm.key = key;
  p->perm.mode = flags & 0777;
  p->perm.uid = p->perm.cuid = cell_current_euid();
  p->perm.gid = p->perm.cgid = cell_current_egid();
  p->next = objects;
  objects = p;
  live++;
  return p->id;
}
void ipc_remove(struct ipc_object *p) {
  struct ipc_object **link = &objects;
  while (*link && *link != p)
    link = &(*link)->next;
  if (!*link) return;
  *link = p->next;
  live--;
  p->destroy(p);
}
void ipc_destroy_namespace(struct ipc_namespace *ns) {
  for (struct ipc_object *p = objects, *next; p; p = next) {
    next = p->next;
    if (p->ns == ns) ipc_remove(p);
  }
}
