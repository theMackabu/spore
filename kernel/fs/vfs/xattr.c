#include "internal.h"
#include "lib/mem.h"
#include "mm/table.h"

// Both backends use ext2's single-block layout. Entries grow up, padded
// values grow down. Leave a zero word after the last entry.
struct header {
  uint32_t magic, refs, blocks, hash, reserved[4];
};
struct entry {
  uint8_t length, index;
  uint16_t offset;
  uint32_t inode, size, hash;
  uint8_t name[];
};
struct builder {
  uint8_t *data;
  unsigned next, end;
};
static unsigned padded(unsigned n) {
  return (n + 3) & ~3u;
}

static int insert(struct builder *b, uint8_t index, const void *key, unsigned len, const void *value, unsigned size) {
  unsigned next = b->next + sizeof(struct entry) + padded(len);
  if (next + 4 + padded(size) > b->end) return -28;
  b->end -= padded(size);
  struct entry *e = (void *)(b->data + b->next);
  *e = (struct entry){.length = len, .index = index, .offset = size ? b->end : 0, .size = size};
  kmemcpy(e->name, key, len);
  if (size) kmemcpy(b->data + b->end, value, size);
  for (unsigned i = 0; i < len; ++i)
    e->hash = (e->hash << 5) ^ (e->hash >> 27) ^ e->name[i];
  for (unsigned i = 0; i < size; i += 4) {
    uint32_t word;
    kmemcpy(&word, b->data + b->end + i, 4);
    e->hash = (e->hash << 16) ^ (e->hash >> 16) ^ word;
  }
  b->next = next;
  return 0;
}

static int xblock(const struct vfs_node *node, void *block, bool write) {
  if (node->backend == VFS_EXT2) return ext2_xattr_block(vfs_root_ext2, node->ext2.ino, block, write);
  return ramfs_xattr_block(node->ramfs.fs, node->ramfs.index, block, write);
}

static int update(const struct vfs_node *node, enum xattr_op op, const char *name, uint8_t *value, size_t size,
                  unsigned flags, uint8_t *data, unsigned bytes) {
  struct header init = {.magic = 0xea020000, .refs = 1, .blocks = 1};
  struct header *h = (void *)data;
  *h = init;
  int rc = xblock(node, data, false);
  if (rc) return rc;
  if (h->magic != init.magic || !h->refs || h->blocks != 1) return -5;
  struct builder b = {data + bytes, sizeof(init), bytes};
  kmemcpy(b.data, &init, sizeof(init));
  unsigned len = kstrlen(name), used = 0, end = bytes;
  bool found = false, pending = op == XATTR_SET;
  for (unsigned pos = sizeof(init);;) {
    if (pos + 4 > end) return -5;
    uint32_t first;
    kmemcpy(&first, data + pos, 4);
    if (!first) break;
    struct entry *e = (void *)(data + pos);
    if (pos + sizeof(*e) > end || e->inode || e->size > bytes || e->offset > bytes - padded(e->size) || (e->offset & 3))
      return -5;
    if (e->size && e->offset < end) end = e->offset;
    pos += sizeof(*e) + padded(e->length);
    if (pos + 4 > end) return -5;
    if (op == XATTR_LIST) {
      if (e->index != 1) continue;
      unsigned total = used + 6 + e->length;
      if (size) {
        if (total > size) return -34;
        kmemcpy(value + used, "user.", 5);
        kmemcpy(value + used + 5, e->name, e->length);
        value[total - 1] = 0;
      }
      used = total;
      continue;
    }
    int cmp = e->index != 1      ? (int)e->index - 1
              : e->length != len ? (int)e->length - (int)len
                                 : kmemcmp(e->name, name, len);
    if (!cmp) {
      found = true;
      if (op == XATTR_GET) {
        if (size && size < e->size) return -34;
        if (size) kmemcpy(value, data + e->offset, e->size);
        return e->size;
      }
      if (flags & 1) return -17;
    }
    if (op == XATTR_GET) continue;
    if (pending && cmp >= 0) {
      if ((rc = insert(&b, 1, name, len, value, size))) return rc;
      pending = false;
    }
    if (cmp && (rc = insert(&b, e->index, e->name, e->length, data + e->offset, e->size))) return rc;
  }
  if (op == XATTR_LIST) return used;
  if (!found && (op != XATTR_SET || (flags & 2))) return -61;
  if (pending && (rc = insert(&b, 1, name, len, value, size))) return rc;
  vfs_update_time_sources();
  rc = xblock(node, b.next == sizeof(init) ? NULL : b.data, true);
  vfs_lookup_cache_changed(node);
  return rc;
}

int vfs_xattr(const struct vfs_node *node, enum xattr_op op, const char *name, void *value, size_t size,
              unsigned flags) {
  if (node->backend != VFS_EXT2 && node->backend != VFS_RAMFS) return -95;
  unsigned bytes = node->backend == VFS_EXT2 ? vfs_root_ext2->block_size : 4096;
  if (bytes > 4096 || size > 4096) return -7;
  uint8_t *data = table_alloc(2, bytes);
  if (!data) return -12;
  kmemset(data, 0, 2 * bytes);
  int rc = update(node, op, name, value, size, flags, data, bytes);
  table_free(data, 2, bytes);
  return rc;
}
