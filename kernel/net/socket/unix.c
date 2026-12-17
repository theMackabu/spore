#include "internal.h"
#include "proc/landlock.h"

#include "fs/vfs.h"
#include "lib/mem.h"
#include "net/unix.h"
#include "proc/domain.h"
#include "proc/epoll.h"
#include "proc/memory.h"
#include "proc/pipe.h"
#include "proc/poll.h"
#include "proc/thread.h"

enum {
  EBADF = 9,
  EMFILE = 24,
};

static struct open_file *listeners[32];

// Abstract names are counted bytes, including the initial NUL. Only the
// original bound socket owns the name, never an accepted connection.
struct open_file *unix_abstract_find(const struct open_file *file, const struct unix_name *name) {
  bool datagram = file->type == OPEN_SOCKET;
  for (struct open_file *it = socket_first(); it; it = it->proc_next) {
    if (it->net_ns != file->net_ns || it->unix_local.len != name->len) { continue; }
    if (datagram ? (it->type != OPEN_SOCKET || it->socket_proto != UNIX_DGRAM_PROTOCOL)
                 : (it->type == OPEN_SOCKET || !it->unix_bound)) {
      continue;
    }
    if (!kmemcmp(it->unix_local.bytes, name->bytes, name->len)) { return it; }
  }
  return NULL;
}

int unix_abstract_bind(struct open_file *file, struct unix_name name) {
  bool datagram = file->type == OPEN_SOCKET && file->socket_proto == UNIX_DGRAM_PROTOCOL;
  if ((!datagram && file->type != OPEN_UNIX_STREAM) || file->unix_local.len) { return -EINVAL; }
  if (!name.len) {
    static uint32_t next;
    name.len = 6;
    do {
      uint32_t id = next++;
      for (unsigned i = 0; i < 5; ++i) {
        name.bytes[5 - i] = "0123456789abcdef"[(id >> (4 * i)) & 15];
      }
    } while (unix_abstract_find(file, &name));
  } else if (unix_abstract_find(file, &name)) {
    return -EADDRINUSE;
  }
  file->unix_local = name;
  if (!datagram) { file->unix_bound = true; }
  return 0;
}

bool unix_copy_name(struct domain *domain, const struct unix_name *name, uint64_t addr, uint64_t addrlen) {
  struct {
    uint16_t family;
    char bytes[109];
  } out = {.family = 1};
  uint32_t size, actual = 2 + name->len;
  kmemcpy(out.bytes, name->bytes, name->len);
  struct user_address_space *as = cell_domain_as(domain);
  if (!cell_domain_ensure_user_range(domain, addrlen, sizeof(size), VMM_ACCESS_WRITE) ||
      !vmm_copy_from_user(as, &size, addrlen, sizeof(size)) || (int32_t)size < 0) {
    return false;
  }
  if (size > actual) { size = actual; }
  return (!size || (cell_domain_ensure_user_range(domain, addr, size, VMM_ACCESS_WRITE) &&
                    vmm_copy_to_user(as, addr, &out, size))) &&
         vmm_copy_to_user(as, addrlen, &actual, sizeof(actual));
}

static struct open_file **listener_bucket(const struct vfs_node *node) {
  return &listeners[node->ino % (sizeof(listeners) / sizeof(*listeners))];
}

static struct open_file *unix_socket(struct net_namespace *ns, int pid, uint32_t uid, uint32_t gid) {
  struct open_file *file = cell_alloc_open_file();
  if (file) {
    file->type = OPEN_UNIX_STREAM;
    socket_register(file, uid);
    file->net_ns = netns_retain(ns);
    file->unix_owner_pid = pid;
    file->unix_owner_uid = uid;
    file->unix_owner_gid = gid;
    unix_track_socket(file);
  }
  return file;
}

int cell_fd_socket_unix(void) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL) { return -12; }
  struct open_file *file = unix_socket(domain->net_ns, domain->id, domain->euid, domain->egid);
  if (file == NULL) { return -12; }
  return cell_install_fd(domain, file, false);
}

int cell_fd_socketpair_unix(uint64_t sv_addr, int flags, bool packet) {
  enum {
    CELL_O_NONBLOCK = 04000,
    CELL_O_CLOEXEC = 02000000,
  };
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL) { return -12; }
  struct pipe_obj *a2b = cell_pipe_create_mode(packet);
  struct pipe_obj *b2a = cell_pipe_create_mode(packet);
  if (!a2b || !b2a) {
    cell_pipe_discard(a2b);
    cell_pipe_discard(b2a);
    return -23;
  }

  struct open_file *a = unix_socket(domain->net_ns, domain->id, domain->euid, domain->egid);
  struct open_file *b = unix_socket(domain->net_ns, domain->id, domain->euid, domain->egid);
  if (a == NULL || b == NULL) {
    cell_release_open_file(a);
    cell_release_open_file(b);
    cell_pipe_discard(a2b);
    cell_pipe_discard(b2a);
    return -12;
  }

  cell_pipe_add_reader(a2b);
  cell_pipe_add_writer(a2b);
  cell_pipe_add_reader(b2a);
  cell_pipe_add_writer(b2a);

  a->flags = (uint32_t)(flags & CELL_O_NONBLOCK);
  a->unix_connected = true;
  a->unix_rx_pipe = b2a;
  a->unix_tx_pipe = a2b;
  a->unix_peer_pid = domain->id;
  a->unix_peer_uid = domain->euid;
  a->unix_peer_gid = domain->egid;

  b->flags = (uint32_t)(flags & CELL_O_NONBLOCK);
  b->unix_connected = true;
  b->unix_rx_pipe = a2b;
  b->unix_tx_pipe = b2a;
  b->unix_peer_pid = domain->id;
  b->unix_peer_uid = domain->euid;
  b->unix_peer_gid = domain->egid;

  return cell_install_fd_pair(domain, a, b, flags & CELL_O_CLOEXEC, sv_addr);
}

static struct open_file *unix_file_for_fd(struct domain *domain, int fd) {
  struct open_file *file = cell_file_at(domain, fd);
  if (file == NULL) { return NULL; }
  return file->type == OPEN_UNIX_STREAM || file->type == OPEN_UNIX_LISTENER ? file : NULL;
}

static struct open_file *unix_listener_for_node(const struct vfs_node *node) {
  for (struct open_file *file = *listener_bucket(node); file; file = file->socket_index_next) {
    if (file->node.dev_id == node->dev_id && file->node.ino == node->ino) { return file; }
  }
  return NULL;
}

int unix_poll_events(const struct open_file *file, int events) {
  if (file->type == OPEN_UNIX_LISTENER) { return (events & CELL_POLLIN) && file->unix_pending_head ? CELL_POLLIN : 0; }
  if (!file->unix_connected) { return 0; }
  int ready = cell_pipe_hup(file->unix_rx_pipe) ? CELL_POLLHUP : 0;
  if ((events & CELL_POLLIN) && cell_pipe_readable(file->unix_rx_pipe)) { ready |= CELL_POLLIN; }
  if ((events & CELL_POLLOUT) && cell_pipe_writable(file->unix_tx_pipe)) { ready |= CELL_POLLOUT; }
  return ready;
}

static struct open_file *take_head(struct open_file *listener) {
  struct open_file *server = listener->unix_pending_head;
  listener->unix_pending_head = server->unix_pending_next;
  if (!listener->unix_pending_head) { listener->unix_pending_tail = NULL; }
  server->unix_pending_next = NULL;
  server->unix_pending_owned = false;
  --listener->unix_pending_count;
  cell_epoll_file_changed(listener);
  return server;
}

void cell_unix_release_file(struct open_file *file) {
  unix_untrack_socket(file);
  netns_release(file->net_ns);
  if (file->type == OPEN_UNIX_LISTENER) {
    if (file->node.ino) { socket_index_remove(listener_bucket(&file->node), file); }
    while (file->unix_pending_head) {
      cell_release_open_file(take_head(file));
    }
  }
  if (file->unix_connected) {
    cell_pipe_drop_reader(file->unix_rx_pipe);
    cell_pipe_drop_writer(file->unix_tx_pipe);
    cell_pipe_notify();
  }
  if (file->unix_bound && file->node.ino) { vfs_release_node(&file->node); }
}

int cell_fd_unix_bind(int fd, const char *path) {
  struct open_file *file = unix_file_for_fd(cell_current_domain_internal(), fd);
  if (file == NULL || file->type != OPEN_UNIX_STREAM || path == NULL || path[0] == '\0') { return -EINVAL; }
  struct vfs_node node;
  if (file->unix_bound) { return -EINVAL; }
  if (!landlock_entry(path, LL_SOCK)) return -13;
  int rc = vfs_mkspecial(path, 0140000 | cell_creation_mode(0777), &node);
  if (rc) { return rc == -17 ? -EADDRINUSE : rc; }
  (void)vfs_chown_node(&node, cell_current_fsuid(), cell_current_fsgid());
  if (!vfs_retain_node(&node)) {
    (void)vfs_remove(path);
    return -12;
  }
  file->unix_bound = true;
  cell_copy_open_path(file, path);
  file->node = node;
  return 0;
}

int cell_fd_unix_listen(int fd, int backlog) {
  struct open_file *file = unix_file_for_fd(cell_current_domain_internal(), fd);
  if (!file || !file->unix_bound || file->unix_connected) { return -EINVAL; }
  if (file->type != OPEN_UNIX_LISTENER) {
    file->type = OPEN_UNIX_LISTENER;
    if (file->node.ino) { socket_index_insert(listener_bucket(&file->node), file); }
  }
  file->unix_backlog = backlog <= 0 ? 1 : (uint16_t)(backlog > MAX_OPEN_FILES ? MAX_OPEN_FILES : backlog);
  return 0;
}

int take_pending_unix(struct domain *domain, struct open_file *listener, int flags, uint64_t addr, uint64_t addrlen) {
  if (!listener->unix_pending_head) { return -EAGAIN; }
  int fd = cell_find_free_fd(domain, 0);
  if (fd < 0) { return fd; }
  if (addr && !unix_copy_name(domain, &listener->unix_pending_head->unix_peer, addr, addrlen)) { return -EFAULT; }
  struct open_file *server = take_head(listener);
  server->flags |= flags & CELL_O_NONBLOCK;
  cell_assign_fd(domain, fd, server, flags & CELL_O_CLOEXEC);
  return fd;
}

int cell_fd_unix_accept(int fd, uint64_t addr, uint64_t addrlen, int flags, struct trap_frame *frame) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *listener = unix_file_for_fd(domain, fd);
  if (listener == NULL || listener->type != OPEN_UNIX_LISTENER) { return -9; }
  int accepted = take_pending_unix(domain, listener, flags, addr, addrlen);
  if (accepted != -EAGAIN) { return accepted; }
  if ((listener->flags & CELL_O_NONBLOCK) != 0 || frame == NULL) { return -EAGAIN; }
  return cell_block_current_on_socket_accept(fd, addr, addrlen, flags, frame);
}

int cell_fd_unix_connect(int fd, const char *path, struct open_file *listener) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *client = unix_file_for_fd(domain, fd);
  if (client == NULL || client->type != OPEN_UNIX_STREAM) { return -9; }
  if (client->unix_connected) { return -106; }
  if (path) {
    struct vfs_node node;
    if (!vfs_lookup(path, &node)) { return -2; }
    listener = unix_listener_for_node(&node);
  }
  if (!listener || listener->type != OPEN_UNIX_LISTENER) { return -ECONNREFUSED; }
  if (listener->unix_pending_count >= listener->unix_backlog) { return -EAGAIN; }
  struct pipe_obj *c2s = cell_pipe_create();
  struct pipe_obj *s2c = cell_pipe_create();
  if (!c2s || !s2c) {
    cell_pipe_discard(c2s);
    cell_pipe_discard(s2c);
    return -23;
  }
  struct open_file *server =
    unix_socket(listener->net_ns, listener->unix_owner_pid, listener->unix_owner_uid, listener->unix_owner_gid);
  if (server == NULL) {
    cell_pipe_discard(c2s);
    cell_pipe_discard(s2c);
    return -12;
  }
  cell_pipe_add_reader(c2s);
  cell_pipe_add_writer(c2s);
  cell_pipe_add_reader(s2c);
  cell_pipe_add_writer(s2c);
  client->unix_rx_pipe = s2c;
  client->unix_tx_pipe = c2s;
  client->unix_connected = true;
  client->unix_peer_pid = listener->unix_owner_pid;
  client->unix_peer_uid = listener->unix_owner_uid;
  client->unix_peer_gid = listener->unix_owner_gid;
  server->unix_connected = true;
  server->unix_rx_pipe = c2s;
  server->unix_tx_pipe = s2c;
  server->unix_peer_pid = domain->id;
  server->unix_peer_uid = domain->euid;
  server->unix_peer_gid = domain->egid;
  client->unix_peer = listener->unix_local;
  server->unix_peer = client->unix_local;
  server->unix_local = listener->unix_local;
  server->node = listener->node;
  server->unix_pending_owned = true;
  if (listener->unix_pending_tail) {
    listener->unix_pending_tail->unix_pending_next = server;
  } else {
    listener->unix_pending_head = server;
  }
  listener->unix_pending_tail = server;
  ++listener->unix_pending_count;
  cell_epoll_sources_changed(client);
  cell_epoll_file_activity(listener, CELL_POLLIN);
  cell_socket_wake_file(listener);
  return 0;
}

bool cell_fd_unix_peer_cred(int fd, struct cell_peer_cred *out) {
  struct open_file *file = unix_file_for_fd(cell_current_domain_internal(), fd);
  if (file == NULL || out == NULL || file->type != OPEN_UNIX_STREAM || file->unix_peer_pid <= 0) { return false; }
  out->pid = file->unix_peer_pid;
  out->uid = file->unix_peer_uid;
  out->gid = file->unix_peer_gid;
  return true;
}
