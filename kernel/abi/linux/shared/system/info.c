#include "proc/info.h"
#include "../usercopy.h"
#include "handlers.h"
#include "lib/kprintf.h"
#include "lib/mem.h"
#include "mm/pmm.h"
#include "proc/accounting.h"
#include "proc/capabilities.h"
#include "proc/domain.h"
#include "proc/pid_namespace.h"
#include "proc/uts.h"

enum { EPERM = 1, EFAULT = 14, EINVAL = 22 };

struct utsname64 {
  char sysname[65];
  char nodename[65];
  char release[65];
  char version[65];
  char machine[65];
  char domainname[65];
};

struct sysinfo64 {
  int64_t uptime;
  uint64_t loads[3];
  uint64_t totalram;
  uint64_t freeram;
  uint64_t sharedram;
  uint64_t bufferram;
  uint64_t totalswap;
  uint64_t freeswap;
  uint16_t procs;
  uint16_t pad;
  uint64_t totalhigh;
  uint64_t freehigh;
  uint32_t mem_unit;
};

static void uts_copy(char dst[65], const char *src) {
  size_t i = 0;
  while (i < 64 && src[i] != '\0') {
    dst[i] = src[i];
    ++i;
  }
  dst[i] = '\0';
}

int64_t sys_uname(uint64_t buf, const char *machine) {
  struct utsname64 u;
  kmemset(&u, 0, sizeof(u));
  uts_copy(u.sysname, "Spore");
  uts_copy(u.nodename, uts_name(cell_current_domain_internal(), true));
  uts_copy(u.release, SPORE_VERSION);
  uts_copy(u.version, "Spore Kernel Version " SPORE_VERSION " (" __DATE__ " " __TIME__ " UTC)");
  uts_copy(u.machine, machine);
  uts_copy(u.domainname, uts_name(cell_current_domain_internal(), false));
  return syscall_user_writable(buf, sizeof(u)) && vmm_copy_to_user(syscall_active_as(), buf, &u, sizeof(u))
           ? 0
           : -(int64_t)EFAULT;
}

int64_t sys_set_uts_name(bool hostname, uint64_t name_addr, uint64_t len) {
  if (!uts_may_set(cell_current_domain_internal())) { return -(int64_t)EPERM; }
  char name[UTS_NAME_SIZE];
  if (len >= sizeof(name)) { return -EINVAL; }
  if (len &&
      (!syscall_user_readable(name_addr, len) || !vmm_copy_from_user(syscall_active_as(), name, name_addr, len))) {
    return -EFAULT;
  }
  char *target = uts_name(cell_current_domain_internal(), hostname);
  kmemcpy(target, name, len);
  target[len] = '\0';
  return 0;
}

int64_t sys_sysinfo(uint64_t info_addr) {
  if (info_addr == 0 || !syscall_user_writable(info_addr, sizeof(struct sysinfo64))) { return -(int64_t)EFAULT; }
  struct sysinfo64 info;
  kmemset(&info, 0, sizeof(info));
  uint64_t total_pages = pmm_total_pages();
  uint64_t free_pages = pmm_free_pages();
  info.uptime = (int64_t)(cell_uptime_ticks() / 100);
  info.totalram = total_pages;
  info.freeram = free_pages;
  info.procs = (uint16_t)cell_proc_info(NULL, 0);
  info.mem_unit = PAGE_SIZE;
  return vmm_copy_to_user(syscall_active_as(), info_addr, &info, sizeof(info)) ? 0 : -(int64_t)EFAULT;
}

int64_t sys_syslog(int action, uint64_t buf, int len) {
  const struct domain *d = cell_current_domain_internal();
  if (d->user_ns || pidns_active(d)) { return -EPERM; }
  if (action == 10) { return KLOG_CAPACITY; } // SIZE_BUFFER
  if (action != 3 && !cell_capable(CAP_SYS_ADMIN)) { return -EPERM; }
  if (action == 0 || action == 1) { return 0; }
  if (action == 5) {
    klog_clear();
    return 0;
  }
  if (action != 3 && action != 4) { return -EINVAL; } // READ_ALL, READ_CLEAR
  if (len < 0) { return -EINVAL; }
  uint64_t size = klog_size(), n = (uint64_t)len < size ? (uint64_t)len : size;
  if (n && !syscall_user_writable(buf, n)) { return -EFAULT; }
  char chunk[512];
  for (uint64_t done = 0; done < n;) {
    uint64_t part = klog_read(chunk, sizeof(chunk), size - n + done);
    if (!part || !vmm_copy_to_user(syscall_active_as(), buf + done, chunk, part)) { return -EFAULT; }
    done += part;
  }
  if (action == 4) { klog_clear(); }
  return n;
}
