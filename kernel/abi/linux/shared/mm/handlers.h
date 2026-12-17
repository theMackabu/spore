#pragma once
#include <stdbool.h>
#include <stdint.h>

int64_t sys_brk(uint64_t requested);
int64_t sys_mmap(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, uint64_t fd, uint64_t off);
int64_t sys_munmap(uint64_t addr, uint64_t len);
int64_t sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot);
int64_t sys_msync(uint64_t addr, uint64_t len, uint64_t flags);
int64_t sys_mincore(uint64_t addr, uint64_t len, uint64_t vec);
int64_t sys_madvise(uint64_t addr, uint64_t len, uint64_t advice);
int64_t sys_mremap(uint64_t old_addr, uint64_t old_len, uint64_t new_len, uint64_t flags, uint64_t new_addr);
int sys_mlock(uint64_t addr, uint64_t len, unsigned flags, bool unlock);
int sys_mlockall(unsigned flags, bool unlock);

struct vfs_node;
int64_t linux_map_segment(uint64_t addr, uint64_t size, bool writable, bool replace, const struct vfs_node *node);
int sys_userfaultfd(unsigned flags);
