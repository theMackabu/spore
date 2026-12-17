#pragma once

#include <stdbool.h>
#include <stddef.h>

size_t proc_meminfo_text(char *dst, size_t cap);
size_t proc_uptime_text(char *dst, size_t cap);
size_t proc_loadavg_text(char *dst, size_t cap);
struct vfs_mount;
size_t proc_mount_line(char *dst, size_t cap, const struct vfs_mount *mount, bool info);
size_t proc_interrupts_text(char *dst, size_t cap);
size_t proc_diskstats_text(char *dst, size_t cap);
size_t proc_vmstat_text(char *dst, size_t cap);
size_t proc_stat_text(char *dst, size_t cap);
size_t proc_net_dev_text(char *dst, size_t cap);
size_t proc_filesystems_text(char *dst, size_t cap);
size_t proc_partitions_text(char *dst, size_t cap);
size_t proc_devices_text(char *dst, size_t cap);
size_t proc_fsstats_text(char *dst, size_t cap);
size_t proc_fs_root_text(char *dst, size_t cap);
size_t proc_fs_boot_text(char *dst, size_t cap);
size_t proc_fs_ram0_text(char *dst, size_t cap);
size_t proc_fs_tmp_text(char *dst, size_t cap);
