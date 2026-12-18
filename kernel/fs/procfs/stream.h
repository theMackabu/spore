#pragma once

#include "fs/ramfs.h"
struct vfs_node;
struct domain;

struct proc_read {
  struct domain *domain;
  struct proc_capture *capture;
  uint64_t buf, len, offset;
  int64_t copied;
};

int64_t read_text_device(const struct proc_read *out, const char *text, size_t text_len);
void proc_emit(struct proc_read *cursor, const char *data, size_t size);
int64_t read_maps(const struct proc_read *out, const struct domain *d, enum ramfs_device kind);
int64_t read_sockets(struct proc_read cursor, enum ramfs_device kind);
int64_t read_interface(const struct proc_read *out, const struct vfs_node *node);
