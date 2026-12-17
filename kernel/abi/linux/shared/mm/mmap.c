#include "../usercopy.h"
#include "abi/linux/shared/open.h"
#include "fs/ramfs.h"
#include "handlers.h"
#include "mm/pmm.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/memory.h"
#include "proc/policy.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  MAP_PRIVATE = 0x02,
  MAP_SHARED = 0x01,
  MAP_FIXED = 0x10,
  MAP_ANONYMOUS = 0x20,
  MAP_GROWSDOWN = 0x0100,
  MAP_LOCKED = 0x2000,
  MAP_FIXED_NOREPLACE = 0x100000,
  MS_ASYNC = 1,
  MS_INVALIDATE = 2,
  MS_SYNC = 4,
  MREMAP_MAYMOVE = 1,
  MREMAP_FIXED = 2,
  PROT_READ = 0x1,
  PROT_WRITE = 0x2,
  PROT_EXEC = 0x4,
  MADV_DONTNEED = 4,
  MADV_FREE = 8,
  ENOMEM = 12,
  EFAULT = 14,
  EEXIST = 17,
  EINVAL = 22,
  EPERM = 1,
  EBADF = 9,
  EACCES = 13,
  ENODEV = 19,
};

static uint64_t align_down(uint64_t value, uint64_t align) {
  return value & ~(align - 1);
}

static uint64_t align_up(uint64_t value, uint64_t align) {
  return (value + align - 1) & ~(align - 1);
}

static bool checked_add(uint64_t a, uint64_t b, uint64_t *out) {
  *out = a + b;
  return *out >= a;
}

static uint32_t prot_to_vmm(uint64_t prot) {
  uint32_t out = 0;
  if ((prot & PROT_READ) != 0) { out |= VMM_USER_READ; }
  if ((prot & PROT_WRITE) != 0) { out |= VMM_USER_WRITE; }
  if ((prot & PROT_EXEC) != 0) { out |= VMM_USER_EXEC; }
  return out;
}

static bool find_free_mmap_range(uint64_t len, uint64_t *base_out) {
  const struct vma_list *vmas = cell_domain_vmas_const(cell_current_domain_internal());
  uint64_t start = syscall_active_as()->mmap_base;
  if (vma_find_gap(vmas, start, USER_VA_LIMIT, len, base_out)) { return true; }
  return start > USER_MMAP_BASE && vma_find_gap(vmas, USER_MMAP_BASE, USER_VA_LIMIT, len, base_out);
}

// Mapped pages are never swapped out. Prefaulting and preventing discard
// keeps them resident without pinning the physical frames across COW.
static int lock_pages(uint64_t start, uint64_t end, unsigned mode, bool all) {
  struct domain *d = cell_current_domain_internal();
  struct vma_list *list = cell_domain_vmas(d);
  uint64_t covered = start, total = vma_locked_bytes(list);
  size_t first = vma_first_ending_after(list, start);
  for (size_t i = first; i < list->count; ++i) {
    const struct vma *v = vma_at(list, i);
    if (v->start >= end) { break; }
    if (mode && v->uffd) return -22;
    if (!all && covered < v->start) { return -ENOMEM; }
    uint64_t lo = v->start > start ? v->start : start;
    covered = v->end < end ? v->end : end;
    if (!v->lock) { total += covered - lo; }
  }
  if (!all && covered != end) { return -ENOMEM; }
  if (mode && total > d->memlock_soft) { return d->memlock_soft ? -ENOMEM : -EPERM; }
  if (mode == 1) {
    for (size_t i = first; i < list->count; ++i) {
      const struct vma *v = vma_at(list, i);
      if (v->start >= end) { break; }
      if (!v->prot || v->type == VMA_RING) { continue; }
      uint64_t lo = v->start > start ? v->start : start;
      uint64_t hi = v->end < end ? v->end : end;
      enum vmm_access access = v->prot & VMM_USER_READ    ? VMM_ACCESS_READ
                               : v->prot & VMM_USER_WRITE ? VMM_ACCESS_WRITE
                                                          : VMM_ACCESS_EXEC;
      for (uint64_t page = lo; page < hi; page += PAGE_SIZE) {
        if (!vmm_is_mapped(cell_current_as(), page) && !cell_handle_translation_fault(page, access)) { return -11; }
      }
    }
  }
  return vma_set_lock(list, start, end, mode) ? 0 : -ENOMEM;
}

int sys_mlock(uint64_t addr, uint64_t len, unsigned flags, bool unlock) {
  if (flags & ~1u) { return -EINVAL; }
  if (!len) { return 0; }
  if (addr >= USER_VA_LIMIT || len > USER_VA_LIMIT - addr) { return -ENOMEM; }
  return lock_pages(align_down(addr, PAGE_SIZE), align_up(addr + len, PAGE_SIZE), unlock ? 0 : (flags ? 2 : 1), false);
}

int sys_mlockall(unsigned flags, bool unlock) {
  if (!unlock && (!(flags & 3) || (flags & ~7u))) { return -EINVAL; }
  unsigned mode = flags & 4 ? 2 : 1;
  struct domain *d = cell_current_domain_internal();
  if (!unlock && !d->memlock_soft) { return -EPERM; }
  int rc = 0;
  if (unlock || (flags & 1)) { rc = lock_pages(0, USER_VA_LIMIT, unlock ? 0 : mode, true); }
  if (!rc) { d->mm->future_lock = (flags & 2) ? mode : 0; }
  return rc;
}

int64_t sys_brk(uint64_t requested) {
  struct user_address_space *as = syscall_active_as();
  if (requested < as->brk_base || requested > USER_VA_LIMIT || requested == 0) { return (int64_t)as->brk_current; }
  uint64_t old_end = align_up(as->brk_current, PAGE_SIZE);
  uint64_t new_end = align_up(requested, PAGE_SIZE);
  if (new_end < requested) { return (int64_t)as->brk_current; }
  if (new_end < old_end) {
    if (!cell_remove_vma(new_end, old_end)) { return (int64_t)as->brk_current; }
    as->brk_current = requested;
    return (int64_t)requested;
  }
  if (new_end > old_end) {
    if (!cell_map_add_allowed(old_end, new_end, false)) { return (int64_t)as->brk_current; }
    if (!cell_add_vma(old_end, new_end, VMM_USER_READ | VMM_USER_WRITE, 0)) { return (int64_t)as->brk_current; }
    unsigned mode = cell_current_domain_internal()->mm->future_lock;
    if (mode && lock_pages(old_end, new_end, mode, false)) {
      cell_remove_vma(old_end, new_end);
      return (int64_t)as->brk_current;
    }
  }
  as->brk_current = requested;
  return (int64_t)requested;
}

static int64_t map_region(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, uint64_t fd, uint64_t off,
                          const struct vfs_node *segment) {
  struct user_address_space *as = syscall_active_as();
  bool anon = (flags & MAP_ANONYMOUS) != 0;
  bool private = (flags & MAP_PRIVATE) != 0;
  bool shared = (flags & MAP_SHARED) != 0;
  if (!len || private == shared || (off & (PAGE_SIZE - 1))) { return -EINVAL; }
  bool fixed = (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) != 0;
  if (fixed && (addr & (PAGE_SIZE - 1))) { return -EINVAL; }
  if (vmm_mdwe_denies(as, prot_to_vmm(prot), NULL)) { return -EACCES; }
  if (len > USER_VA_LIMIT) { return -ENOMEM; }
  uint64_t size = align_up(len, PAGE_SIZE);
  uint64_t base = align_down(addr, PAGE_SIZE);
  bool fits = base <= USER_VA_LIMIT - size;
  if (fixed && !fits) { return -ENOMEM; }
  uint64_t end = fits ? base + size : 0;
  bool automatic = !fixed && (addr == 0 || !fits || cell_vma_overlaps(base, end));
  if (automatic) {
    if (!find_free_mmap_range(size, &base)) { return -(int64_t)ENOMEM; }
    end = base + size;
  }
  if ((flags & MAP_FIXED_NOREPLACE) != 0 && cell_vma_overlaps(base, end)) { return -(int64_t)EEXIST; }
  struct vfs_node node;
  bool shared_may_write = false;
  if (segment) {
    node = *segment;
    shared_may_write = (prot & PROT_WRITE) != 0;
  } else if (!anon) {
    struct open_file *file = cell_fd_file(fd);
    if (!file || (file->flags & LINUX_O_PATH)) { return -EBADF; }
    if (file->type == OPEN_URING) {
      if (!shared || fixed || (flags & MAP_GROWSDOWN)) { return -EINVAL; }
      if (!cell_map_add_allowed(base, end, false)) { return -ENOMEM; }
      int64_t result = uring_map(&file->ring, base, size, off, prot_to_vmm(prot), flags);
      if (result >= 0 && end > as->mmap_base) { as->mmap_base = end; }
      return result;
    }
    if (!linux_open_readable(file->flags)) { return -EACCES; }
    if (shared && (prot & PROT_WRITE) && !linux_open_writable(file->flags)) { return -EACCES; }
    if (file->type != OPEN_VFS || file->node.device != RAMFS_DEV_NONE || file->node.is_dir ||
        (file->node.backend != VFS_EXT2 && file->node.backend != VFS_RAMFS)) {
      return -ENODEV;
    }
    if (!vfs_refresh(&file->node, &node)) { return -ENODEV; }
    if ((prot & PROT_EXEC) && vfs_mount_flag(node.access, MOUNT_NOEXEC)) { return -EPERM; }
    if (off > UINT64_MAX - size) { return -EINVAL; }
    shared_may_write =
      shared && linux_open_writable(file->flags) && !vfs_readonly_node(&node) && !vfs_write_sealed(&node);
    if (shared && (prot & PROT_WRITE) && !shared_may_write) { return -EPERM; }
  }
  if (!cell_map_add_allowed(base, end, (flags & MAP_FIXED) != 0)) { return -(int64_t)ENOMEM; }
  if ((flags & MAP_FIXED) != 0 && !cell_remove_vma(base, end)) { return -(int64_t)ENOMEM; }
  if (anon) {
    enum vma_type type = (flags & MAP_GROWSDOWN) != 0 ? VMA_STACK : VMA_ANON;
    if (!cell_add_vma_typed(base, end, prot_to_vmm(prot), (uint32_t)flags, type)) { return -(int64_t)ENOMEM; }
    if (shared && type == VMA_ANON && !cell_prefault_anon_vma(base, end)) {
      (void)cell_remove_vma(base, end);
      return -(int64_t)ENOMEM;
    }
  } else {
    if (!cell_add_file_vma(base, end, prot_to_vmm(prot), (uint32_t)flags, &node, base, off, len, shared_may_write)) {
      return -(int64_t)ENOMEM;
    }
    if (segment) vma_mark_sysv(cell_domain_vmas(cell_current_domain_internal()), base);
    vma_name_file(cell_domain_vmas(cell_current_domain_internal()), base,
                  segment ? "/SYSV (deleted)" : cell_fd_file(fd)->path);
  }
  unsigned mode = (flags & MAP_LOCKED) ? 1 : cell_current_domain_internal()->mm->future_lock;
  if (mode) {
    int rc = lock_pages(base, end, mode, false);
    if (rc) {
      cell_remove_vma(base, end);
      return rc == -ENOMEM ? -11 : rc;
    }
  }
  if (automatic || (!fixed && end > as->mmap_base)) { as->mmap_base = end; }
  return (int64_t)base;
}

int64_t sys_munmap(uint64_t addr, uint64_t len) {
  if (!len || (addr & (PAGE_SIZE - 1)) || addr >= USER_VA_LIMIT || len > USER_VA_LIMIT - addr) { return -EINVAL; }
  return cell_remove_vma(addr, align_up(addr + len, PAGE_SIZE)) ? 0 : -ENOMEM;
}

int64_t sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot) {
  if ((addr & (PAGE_SIZE - 1)) || (prot & ~(uint64_t)(PROT_READ | PROT_WRITE | PROT_EXEC))) { return -EINVAL; }
  if (!len) { return 0; }
  if (addr >= USER_VA_LIMIT || len > USER_VA_LIMIT - addr) { return -ENOMEM; }
  return cell_protect_vma(addr, align_up(addr + len, PAGE_SIZE), prot_to_vmm(prot));
}

int64_t sys_msync(uint64_t addr, uint64_t len, uint64_t flags) {
  if ((addr & (PAGE_SIZE - 1)) != 0 || (flags & ~(uint64_t)(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) != 0 ||
      ((flags & MS_ASYNC) != 0 && (flags & MS_SYNC) != 0)) {
    return -(int64_t)EINVAL;
  }
  if (!len) { return 0; }
  if (addr >= USER_VA_LIMIT || len > USER_VA_LIMIT - addr) { return -ENOMEM; }
  return cell_sync_shared_vmas(addr, align_up(addr + len, PAGE_SIZE), (flags & MS_SYNC) != 0);
}

int64_t sys_mincore(uint64_t addr, uint64_t len, uint64_t vec) {
  if (addr % PAGE_SIZE) { return -EINVAL; }
  if (addr >= USER_VA_LIMIT || len > USER_VA_LIMIT - addr) { return -ENOMEM; }
  uint64_t end = addr + align_up(len, PAGE_SIZE);
  const struct vma_list *list = cell_domain_vmas_const(cell_current_domain_internal());
  struct user_address_space *as = syscall_active_as();
  uint8_t bits[256];
  while (addr < end) {
    const struct vma *v = vma_lookup(list, addr);
    if (!v) { return -ENOMEM; }
    uint64_t limit = v->end < end ? v->end : end;
    // Do not disclose cache state for files belonging to other users.
    bool hide = v->type == VMA_FILE && v->file_node.uid != cell_current_fsuid();
    size_t n = 0;
    while (addr < limit && n < sizeof(bits)) {
      bool present = hide || vmm_is_mapped(as, addr);
      if (!present && v->type == VMA_FILE && addr >= v->file_start && addr - v->file_start < v->file_size) {
        uint64_t off = v->file_offset + (addr - v->file_start);
        present = vfs_page_cached(&v->file_node, align_down(off, PAGE_SIZE));
      }
      bits[n++] = present;
      addr += PAGE_SIZE;
    }
    if (!syscall_user_writable(vec, n) || !vmm_copy_to_user(as, vec, bits, n)) { return -EFAULT; }
    vec += n;
  }
  return 0;
}

int64_t sys_madvise(uint64_t addr, uint64_t len, uint64_t advice) {
  if (addr & (PAGE_SIZE - 1)) { return -EINVAL; }
  if (!len) { return 0; }
  if (addr >= USER_VA_LIMIT || len > USER_VA_LIMIT - addr) { return -EINVAL; }
  if (advice != MADV_DONTNEED && advice != MADV_FREE) { return 0; }
  return cell_discard_vma_pages(addr, align_up(addr + len, PAGE_SIZE), advice == MADV_FREE);
}

static bool ranges_overlap(uint64_t a_start, uint64_t a_end, uint64_t b_start, uint64_t b_end) {
  return a_start < b_end && b_start < a_end;
}

static bool add_mremap_vma(uint64_t start, uint64_t end, const struct vma *old_vma, uint64_t file_start,
                           uint64_t file_size) {
  if (old_vma->type == VMA_FILE) {
    bool added = cell_add_file_vma(start, end, old_vma->prot, old_vma->flags, &old_vma->file_node, file_start,
                                   old_vma->file_offset, file_size, old_vma->shared_may_write);
    if (added && old_vma->sysv) vma_mark_sysv(cell_domain_vmas(cell_current_domain_internal()), start);
    if (added) { vma_name_file(cell_domain_vmas(cell_current_domain_internal()), start, old_vma->path); }
    return added;
  }
  return cell_add_vma_typed(start, end, old_vma->prot, old_vma->flags, old_vma->type);
}

int64_t sys_mremap(uint64_t old_addr, uint64_t old_len, uint64_t new_len, uint64_t flags, uint64_t new_addr) {
  if ((old_addr & (PAGE_SIZE - 1)) != 0 || (flags & ~(uint64_t)(MREMAP_MAYMOVE | MREMAP_FIXED)) != 0 || new_len == 0 ||
      ((flags & MREMAP_FIXED) != 0 && (flags & MREMAP_MAYMOVE) == 0)) {
    return -(int64_t)EINVAL;
  }

  uint64_t old_size = align_up(old_len, PAGE_SIZE);
  uint64_t new_size = align_up(new_len, PAGE_SIZE);
  uint64_t old_end;
  if (old_len == 0 || old_size < old_len || new_size < new_len || !checked_add(old_addr, old_size, &old_end) ||
      old_end > USER_VA_LIMIT) {
    return -(int64_t)EINVAL;
  }

  struct vma old_vma;
  if (!cell_vma_lookup_range(old_addr, old_end, &old_vma)) { return -(int64_t)EFAULT; }

  if (old_vma.uffd) return -22;
  if (old_vma.lock && new_size > old_size) { return -11; }
  if (old_vma.type == VMA_RING && new_size > old_size) { return -EINVAL; }
  if (old_vma.type == VMA_STACK && new_size > old_size && (flags & (MREMAP_MAYMOVE | MREMAP_FIXED)) == 0) {
    return -(int64_t)ENOMEM;
  }

  if (new_size == old_size && (flags & MREMAP_FIXED) == 0) { return (int64_t)old_addr; }

  if (new_size < old_size && (flags & MREMAP_FIXED) == 0) {
    uint64_t tail = old_addr + new_size;
    return cell_remove_vma(tail, old_end) ? (int64_t)old_addr : -(int64_t)ENOMEM;
  }

  if (new_size > old_size && vmm_mdwe_denies(syscall_active_as(), old_vma.prot, NULL)) { return -EACCES; }
  bool shared_anon = old_vma.type == VMA_ANON && (old_vma.flags & MAP_SHARED);
  if ((flags & MREMAP_FIXED) == 0) {
    uint64_t in_place_end;
    if (checked_add(old_addr, new_size, &in_place_end) && in_place_end <= USER_VA_LIMIT &&
        !cell_vma_overlaps(old_end, in_place_end)) {
      if (!cell_map_add_allowed(old_end, in_place_end, false)) { return -(int64_t)ENOMEM; }
      struct vma_list *vmas = cell_domain_vmas(cell_current_domain_internal());
      bool extend_file = (old_vma.flags & (MAP_PRIVATE | MAP_SHARED)) != 0;
      if (!vma_extend(vmas, old_end, in_place_end, extend_file)) { return -ENOMEM; }
      if (shared_anon && !cell_prefault_anon_vma(old_end, in_place_end)) {
        (void)cell_remove_vma(old_end, in_place_end);
        return -ENOMEM;
      }
      return (int64_t)old_addr;
    }
    if ((flags & MREMAP_MAYMOVE) == 0) { return -(int64_t)ENOMEM; }
  }

  uint64_t new_start;
  if ((flags & MREMAP_FIXED) != 0) {
    if ((new_addr & (PAGE_SIZE - 1)) != 0) { return -(int64_t)EINVAL; }
    new_start = new_addr;
  } else if (!find_free_mmap_range(new_size, &new_start)) {
    return -(int64_t)ENOMEM;
  }
  uint64_t new_end;
  if (!checked_add(new_start, new_size, &new_end) || new_end > USER_VA_LIMIT) { return -(int64_t)EINVAL; }
  if (ranges_overlap(old_addr, old_end, new_start, new_end)) { return -(int64_t)EINVAL; }

  if (!cell_map_resize_allowed(old_addr, old_end, new_start, new_end, (flags & MREMAP_FIXED) != 0)) {
    return -(int64_t)ENOMEM;
  }
  uint64_t file_start = new_start;
  uint64_t file_size = new_size;
  if (old_vma.type == VMA_FILE) {
    if (old_addr >= old_vma.file_start) {
      uint64_t delta = old_addr - old_vma.file_start;
      if (!checked_add(old_vma.file_offset, delta, &old_vma.file_offset)) { return -EINVAL; }
      if (!(old_vma.flags & (MAP_PRIVATE | MAP_SHARED))) {
        uint64_t left = delta < old_vma.file_size ? old_vma.file_size - delta : 0;
        if (left < file_size) { file_size = left; }
      }
    } else {
      uint64_t prefix = old_vma.file_start - old_addr;
      if (prefix > new_size) { prefix = new_size; }
      file_start += prefix;
      file_size = old_vma.file_size < new_size - prefix ? old_vma.file_size : new_size - prefix;
    }
  }
  if ((flags & MREMAP_FIXED) && !cell_remove_vma(new_start, new_end)) { return -ENOMEM; }
  if (cell_vma_overlaps(new_start, new_end)) { return -(int64_t)ENOMEM; }
  if (!add_mremap_vma(new_start, new_end, &old_vma, file_start, file_size)) { return -ENOMEM; }
  if (old_vma.uffd) return -22;
  if (old_vma.lock &&
      !vma_set_lock(cell_domain_vmas(cell_current_domain_internal()), new_start, new_end, old_vma.lock)) {
    cell_remove_vma(new_start, new_end);
    return -ENOMEM;
  }
  if (shared_anon && new_size > old_size && !cell_prefault_anon_vma(new_start + old_size, new_end)) {
    (void)cell_remove_vma(new_start, new_end);
    return -ENOMEM;
  }
  uint64_t bytes = old_size < new_size ? old_size : new_size;
  struct user_address_space *as = syscall_active_as();
  if (!vmm_move_range(as, old_addr, new_start, bytes)) {
    (void)cell_remove_vma(new_start, new_end);
    return -ENOMEM;
  }
  if (!cell_remove_vma(old_addr, old_end)) {
    (void)vmm_move_range(as, new_start, old_addr, bytes);
    (void)cell_remove_vma(new_start, new_end);
    return -ENOMEM;
  }
  if ((flags & MREMAP_FIXED) == 0) { syscall_active_as()->mmap_base = new_end; }
  return (int64_t)new_start;
}

int64_t sys_mmap(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, uint64_t fd, uint64_t off) {
  return map_region(addr, len, prot, flags, fd, off, NULL);
}

int64_t linux_map_segment(uint64_t addr, uint64_t size, bool writable, bool replace, const struct vfs_node *node) {
  uint64_t flags = MAP_SHARED | (addr ? (replace ? MAP_FIXED : MAP_FIXED_NOREPLACE) : 0);
  int64_t rc = map_region(addr, size, PROT_READ | (writable ? PROT_WRITE : 0), flags, 0, 0, node);
  return rc == -EEXIST ? -EINVAL : rc;
}
