#include "exec/stack.h"
#include "fs/procfs.h"
#include "fs/procfs_format.h"
#include "mm/pmm.h"
#include "proc/domain.h"
#include "proc/memory.h"
#include "stream.h"

static void map_hex(char *buf, size_t cap, size_t *n, uint64_t x, size_t width) {
  while (width < 16 && (x >> (width * 4))) {
    ++width;
  }
  proc_append_hex_digits(buf, cap, n, x, width);
}

static size_t map_line(char *buf, size_t cap, const struct domain *d, const struct vma *v, uint64_t end,
                       const struct vmm_rss *rss, bool rollup) {
  size_t n = 0;
  bool file = !rollup && v->type == VMA_FILE;
  const char *path = "";
  if (rollup) {
    path = "[rollup]";
  } else if (file) {
    path = v->path[0] ? v->path : d->exec_path;
  } else if (v->type == VMA_STACK) {
    path = "[stack]";
  } else if (v->start == USER_STACK_TOP) {
    path = "[sigpage]";
  } else if (v->start < d->mm->as.brk_current && v->end > d->mm->as.brk_base) {
    path = "[heap]";
  }
  map_hex(buf, cap, &n, v->start, 8);
  proc_append_char(buf, cap, &n, '-');
  map_hex(buf, cap, &n, end, 8);
  proc_append_char(buf, cap, &n, ' ');
  uint32_t prot = rollup ? 0 : v->prot;
  proc_append_char(buf, cap, &n, prot & VMM_USER_READ ? 'r' : '-');
  proc_append_char(buf, cap, &n, prot & VMM_USER_WRITE ? 'w' : '-');
  proc_append_char(buf, cap, &n, prot & VMM_USER_EXEC ? 'x' : '-');
  proc_append_char(buf, cap, &n, !rollup && (v->flags & 1) ? 's' : 'p');
  proc_append_char(buf, cap, &n, ' ');
  map_hex(buf, cap, &n, file ? v->file_offset + v->start - v->file_start : 0, 8);
  proc_append_char(buf, cap, &n, ' ');
  uint64_t dev = file ? v->file_node.dev_id : 0;
  map_hex(buf, cap, &n, dev >> 8, 2);
  proc_append_char(buf, cap, &n, ':');
  map_hex(buf, cap, &n, dev & 255, 2);
  proc_append_char(buf, cap, &n, ' ');
  proc_append_u64(buf, cap, &n, file ? v->file_node.ino : 0);
  if (*path) {
    proc_append_char(buf, cap, &n, ' ');
    while (*path) {
      if (*path == '\n') {
        proc_append_str(buf, cap, &n, "\\012");
      } else {
        proc_append_char(buf, cap, &n, *path);
      }
      ++path;
    }
  }
  proc_append_char(buf, cap, &n, '\n');
  if (rss) {
    if (!rollup) {
      proc_append_str(buf, cap, &n, "Size: ");
      proc_append_u64(buf, cap, &n, (end - v->start) / 1024);
      proc_append_str(buf, cap, &n, " kB\nKernelPageSize: 4 kB\nMMUPageSize: 4 kB\n");
    }
    proc_append_str(buf, cap, &n, "Rss: ");
    proc_append_u64(buf, cap, &n, rss->resident * (PAGE_SIZE / 1024));
    proc_append_str(buf, cap, &n, " kB\nPss: ");
    proc_append_u64(buf, cap, &n, rss->proportional_bytes / 1024);
    proc_append_str(buf, cap, &n, " kB\nAnonymous: ");
    proc_append_u64(buf, cap, &n, rss->anonymous * (PAGE_SIZE / 1024));
    proc_append_str(buf, cap, &n, " kB\nSwap: 0 kB\nSwapPss: 0 kB\n");
  }
  return n;
}

int64_t read_maps(const struct proc_read *out, const struct domain *d, enum ramfs_device kind) {
  if (!vfs_proc_may_inspect(d)) { return -13; }
  if (!d->mm || d->zombie) { return 0; }
  const struct vma_list *list = &d->mm->vmas;
  bool rollup = kind == RAMFS_DEV_PROC_PID_ROLLUP;
  bool detail = kind != RAMFS_DEV_PROC_PID_MAPS;
  struct vmm_rss rss = {0};
  struct proc_read cursor = *out;
  for (size_t i = 0; i < list->count && cursor.len; ++i) {
    const struct vma *v = vma_at(list, i);
    if (detail) {
      if (!rollup) { rss = (struct vmm_rss){0}; }
      vmm_count_rss(&d->mm->as, v->start, v->end, &rss);
      if (rollup && i + 1 < list->count) { continue; }
    }
    char line[4 * CELL_PATH_MAX + 384];
    size_t n = map_line(line, sizeof(line), d, rollup ? vma_at(list, 0) : v, v->end, detail ? &rss : NULL, rollup);
    proc_emit(&cursor, line, n);
  }
  return cursor.copied;
}
