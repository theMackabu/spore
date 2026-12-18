#include "integration.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <linux/if_packet.h>
#include <linux/inet_diag.h>
#include <linux/landlock.h>
#include <linux/perf_event.h>
#include <linux/rtnetlink.h>
#include <linux/sock_diag.h>
#include <linux/sockios.h>
#include <linux/userfaultfd.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int contents(const char *path, char *buf, size_t cap, size_t chunk) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) { return -1; }
  size_t used = 0;
  while (used + 1 < cap) {
    size_t left = cap - used - 1;
    ssize_t n = read(fd, buf + used, left < chunk ? left : chunk);
    if (n < 0) {
      close(fd);
      return -1;
    }
    if (!n) { break; }
    used += n;
  }
  close(fd);
  buf[used] = 0;
  return used;
}

static int clocks(void) {
  struct timespec t, resolution;
  struct sysinfo info;
  for (int i = 0; i <= CLOCK_BOOTTIME; ++i) {
    if (clock_gettime(i, &t) || clock_getres(i, &resolution) || resolution.tv_nsec <= 0 || t.tv_nsec < 0 ||
        t.tv_nsec >= 1000000000 || ((i == 2 || i == 3) && !t.tv_sec && !t.tv_nsec)) {
      return 0;
    }
  }
  char buf[128];
  long seconds;
  if (sysinfo(&info) || contents("/proc/uptime", buf, sizeof(buf), 32) <= 0 || sscanf(buf, "%ld.", &seconds) != 1) {
    return 0;
  }
  return info.uptime >= t.tv_sec && info.uptime <= t.tv_sec + 1 && seconds >= info.uptime && seconds <= info.uptime + 1;
}

static int credentials(void) {
  pid_t child = fork();
  if (!child) {
    const char *name = "/tmp/fsid-check";
    if (syscall(SYS_setfsgid, 1001) || syscall(SYS_setfsuid, 1002)) { _exit(1); }
    int fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0600);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || st.st_uid != 1002 || st.st_gid != 1001 || geteuid() || getegid()) { _exit(2); }
    close(fd);
    unlink(name);
    if (syscall(SYS_setfsuid, 0) != 1002 || syscall(SYS_setfsgid, 0) != 1001 || setgid(1000) || setuid(1000)) {
      _exit(3);
    }
    if (syscall(SYS_setfsgid, 0) != 1000 || syscall(SYS_setfsgid, -1) != 1000) { _exit(4); }
    if (open("/dev/plant", O_CREAT | O_WRONLY, 0600) != -1 || errno != EACCES) { _exit(5); }
    char path[80], buf[80];
    snprintf(path, sizeof(path), "/proc/%d/fd/1", getppid());
    if (readlink(path, buf, sizeof(buf)) >= 0) { _exit(6); }
    snprintf(path, sizeof(path), "/proc/%d/environ", getppid());
    _exit(contents(path, buf, sizeof(buf), 16) >= 0);
  }
  int status;
  return child > 0 && waitpid(child, &status, 0) == child && !status;
}

static int files(void) {
  static char buf[32768];
  struct stat st;
  if (stat("/dev", &st) || (st.st_mode & 0022) || !st.st_mtime || stat("/dev/ttyS0", &st) || !S_ISCHR(st.st_mode)) {
    return 0;
  }
  int p[2];
  if (pipe(p)) { return 0; }
  char path[80];
  snprintf(path, sizeof(path), "/dev/fd/%d", p[0]);
  int alias = open(path, O_RDONLY);
  int ok = alias >= 0 && !stat(path, &st) && S_ISFIFO(st.st_mode) && !lstat(path, &st) && S_ISLNK(st.st_mode) &&
           write(p[1], "q", 1) == 1 && read(alias, buf, 1) == 1 && buf[0] == 'q';
  if (alias >= 0) { close(alias); }
  close(p[0]);
  close(p[1]);
  if (!ok) { return 0; }
  struct statfs before, after, other, other_after;
  int fd = open("/tmp/positioned", O_CREAT | O_RDWR | O_TRUNC, 0600);
  if (fd < 0 || fstatfs(fd, &before) || statfs("/run", &other)) { return 0; }
  struct iovec vec[] = {{buf, 2}, {buf + 2, 2}};
  ok = write(fd, "abcdef", 6) == 6 && syscall(SYS_preadv2, fd, vec, 2, 1L, 0L, 0L) == 4 && !memcmp(buf, "bcde", 4) &&
       lseek(fd, 0, SEEK_CUR) == 6 && !fstatfs(fd, &after) && !statfs("/run", &other_after) &&
       before.f_bfree == after.f_bfree + 1 && other.f_bfree == other_after.f_bfree;
  snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
  ok = ok && contents(path, buf, sizeof(buf), 11) > 0 && strstr(buf, "pos:\t6\n");
  pid_t child = fork();
  if (!child) {
    snprintf(path, sizeof(path), "/proc/%d/fd/%d", getppid(), fd);
    close(fd);
    _exit(readlink(path, buf, sizeof(buf)) != 15 || memcmp(buf, "/tmp/positioned", 15));
  }
  int status;
  ok = ok && child > 0 && waitpid(child, &status, 0) == child && !status;
  close(fd);
  unlink("/tmp/positioned");
  if (!ok || syscall(SYS_setfsgid, -1) != getegid() || syscall(SYS_syslog, 10, 0, 0) <= 0 ||
      syscall(SYS_syslog, 3, buf, sizeof(buf)) <= 0) {
    return 0;
  }
  const char *paths[] = {"/proc/self/auxv",
                         "/proc/self/limits",
                         "/proc/self/cgroup",
                         "/proc/self/io",
                         "/proc/self/oom_score_adj",
                         "/proc/version",
                         "/proc/cmdline",
                         "/proc/interrupts",
                         "/proc/diskstats",
                         "/proc/vmstat",
                         "/proc/swaps",
                         "/proc/sys/kernel/hostname",
                         "/proc/sys/kernel/osrelease",
                         "/proc/sys/kernel/pid_max",
                         "/proc/sys/vm/overcommit_memory",
                         "/sys/fs/cgroup/cgroup.procs",
                         "/sys/class/net/lo/ifindex"};
  for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
    if (contents(paths[i], buf, sizeof(buf), 64) <= 0) {
      printf("[spore] unreadable %s\n", paths[i]);
      return 0;
    }
  }
  FILE *symbols = fopen("/proc/kallsyms", "r");
  if (!symbols) { return 0; }
  int found = 0;
  while (fgets(buf, sizeof(buf), symbols)) {
    if (!strcmp(buf, "0000000000000000 T linux_dispatch\n")) {
      found = 1;
      break;
    }
  }
  fclose(symbols);
  if (!found) { return 0; }
  unsigned limit;
  if (contents("/proc/sys/fs/file-max", buf, sizeof(buf), 2) <= 0 || sscanf(buf, "%u", &limit) != 1 || !limit) {
    return 0;
  }
  if (contents("/proc/version", buf, sizeof(buf), 9) <= 0 || strncmp(buf, "Linux version ", 14) ||
      !strstr(buf, "(Spore)") || strstr(buf, " )")) {
    return 0;
  }
  if (contents("/proc/cmdline", buf, sizeof(buf), 5) <= 0 || !strstr(buf, "init=/sbin/init")) { return 0; }
  if (contents("/proc/sys/kernel/random/uuid", buf, sizeof(buf), 3) != 37 || buf[14] != '4' || buf[36] != '\n') {
    return 0;
  }
  if (contents("/proc/self/status", buf, sizeof(buf), 512) <= 0 || !strstr(buf, "\nGroups:\t") ||
      !strstr(buf, "\nVmRSS:\t")) {
    return 0;
  }
  char *area = mmap(NULL, 128 * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (area == MAP_FAILED) { return 0; }
  for (int i = 0; i < 128; i += 2) {
    if (mprotect(area + i * 4096, 4096, PROT_READ)) { return 0; }
  }
  ok = contents("/proc/self/maps", buf, sizeof(buf), 157) > 4096 && strstr(buf, "[stack]") &&
       contents("/proc/self/smaps", buf, sizeof(buf), 1024) > 4096 && strstr(buf, "Rss:") &&
       contents("/proc/self/smaps_rollup", buf, sizeof(buf), 512) > 0 && strstr(buf, "[rollup]");
  munmap(area, 128 * 4096);
  return ok;
}

static int dump(int fd, unsigned type) {
  struct {
    struct nlmsghdr h;
    struct rtgenmsg g;
  } request = {.h = {.nlmsg_len = sizeof(request),
                     .nlmsg_type = type,
                     .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP,
                     .nlmsg_seq = type},
               .g = {.rtgen_family = AF_INET}};
  struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
  if (sendto(fd, &request, sizeof(request), 0, (void *)&kernel, sizeof(kernel)) != sizeof(request)) { return 0; }
  int found = 0;
  for (;;) {
    uint32_t data[512];
    ssize_t n = recv(fd, data, sizeof(data), MSG_DONTWAIT);
    if (n <= 0) { return 0; }
    for (struct nlmsghdr *h = (void *)data; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
      if (h->nlmsg_seq != type || !(h->nlmsg_flags & NLM_F_MULTI)) { return 0; }
      if (h->nlmsg_type == NLMSG_DONE) { return found || type == RTM_GETROUTE; }
      if (h->nlmsg_type != type - 2) { return 0; }
      found = 1;
    }
  }
}

static int tcp_diagnostics(uint64_t expected, int family) {
  int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_SOCK_DIAG);
  if (fd < 0) { return 0; }
  struct {
    struct nlmsghdr header;
    struct inet_diag_req_v2 request;
  } req = {.header = {.nlmsg_len = sizeof(req),
                      .nlmsg_type = SOCK_DIAG_BY_FAMILY,
                      .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP,
                      .nlmsg_seq = 42},
           .request = {.sdiag_family = family, .sdiag_protocol = IPPROTO_TCP, .idiag_states = 1u << 10}};
  struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
  int ok = sendto(fd, &req, sizeof(req), 0, (void *)&kernel, sizeof(kernel)) == sizeof(req);
  int found = 0, done = 0;
  while (ok && !done) {
    uint32_t bytes[512];
    ssize_t n = recv(fd, bytes, sizeof(bytes), MSG_DONTWAIT);
    if (n <= 0) { break; }
    for (struct nlmsghdr *h = (void *)bytes; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
      if (h->nlmsg_seq != 42) {
        ok = 0;
        break;
      }
      if (h->nlmsg_type == NLMSG_DONE) {
        done = 1;
        break;
      }
      if (h->nlmsg_type != SOCK_DIAG_BY_FAMILY || h->nlmsg_len < NLMSG_LENGTH(sizeof(struct inet_diag_msg))) {
        ok = 0;
        break;
      }
      struct inet_diag_msg *msg = NLMSG_DATA(h);
      if (msg->idiag_family == family && msg->idiag_state == 10 && msg->idiag_inode == expected &&
          msg->idiag_wqueue == 2) {
        ++found;
      }
    }
  }
  close(fd);
  return ok && found == 1 && done;
}

static int sockets(void) {
  int route = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
  int tcp = socket(AF_INET, SOCK_STREAM, 0);
  int alias = dup(tcp);
  struct stat a = {0}, b = {0}, c = {0};
  int ext = 1;
  socklen_t ext_len = sizeof(ext);
  if (setsockopt(route, SOL_NETLINK, NETLINK_EXT_ACK, &ext, sizeof(ext))) { return 0; }
  ext = 0;
  if (getsockopt(route, SOL_NETLINK, NETLINK_EXT_ACK, &ext, &ext_len) || ext != 1) { return 0; }
  struct nlmsghdr unsupported = {
    .nlmsg_len = sizeof(unsupported), .nlmsg_type = 0xffff, .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK};
  struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
  uint32_t reply[32];
  if (sendto(route, &unsupported, sizeof(unsupported), 0, (void *)&kernel, sizeof(kernel)) != sizeof(unsupported) ||
      recv(route, reply, sizeof(reply), MSG_DONTWAIT) <= (ssize_t)NLMSG_LENGTH(sizeof(struct nlmsgerr))) {
    return 0;
  }
  struct nlmsghdr *header = (void *)reply;
  if (header->nlmsg_type != NLMSG_ERROR || !(header->nlmsg_flags & NLM_F_ACK_TLVS)) { return 0; }
  int queued = -1;
  int ok = route >= 0 && tcp >= 0 && alias >= 0 && !fstat(route, &a) && !fstat(tcp, &b) && !fstat(alias, &c) &&
           a.st_ino && b.st_ino && a.st_ino != b.st_ino && b.st_ino == c.st_ino && !ioctl(tcp, SIOCOUTQNSD, &queued) &&
           !queued && dump(route, RTM_GETLINK) && dump(route, RTM_GETADDR) && dump(route, RTM_GETROUTE);
  char buf[2048], expected[64];
  char path[64];
  snprintf(path, sizeof(path), "/proc/self/fd/%d", tcp);
  int length = snprintf(expected, sizeof(expected), "socket:[%lu]", (unsigned long)b.st_ino);
  ok = ok && readlink(path, buf, sizeof(buf)) == length && !memcmp(buf, expected, length);
  snprintf(expected, sizeof(expected), " %lu\n", (unsigned long)b.st_ino);
  ok = ok && !listen(tcp, 2) && tcp_diagnostics(b.st_ino, AF_INET) &&
       contents("/proc/net/tcp", buf, sizeof(buf), 127) > 0 && strstr(buf, expected);
  struct tcp_info info = {0};
  socklen_t size = sizeof(info);
  ok = ok && !getsockopt(alias, IPPROTO_TCP, TCP_INFO, &info, &size) && size >= 104 && info.tcpi_state == TCP_LISTEN &&
       info.tcpi_sacked == 2;
  unsigned char prefix[2] = {0, 77};
  size = 1;
  ok = ok && !getsockopt(tcp, IPPROTO_TCP, TCP_INFO, prefix, &size) && size == 1 && prefix[0] == TCP_LISTEN &&
       prefix[1] == 77;
  close(alias);
  close(tcp);
  close(route);
  return ok;
}

static int pidfd_lifetime(int by_signal) {
  int gate[2];
  if (pipe(gate)) { return 0; }
  pid_t child = fork();
  if (!child) {
    close(gate[1]);
    char c;
    read(gate[0], &c, 1);
    _exit(17);
  }
  close(gate[0]);
  if (child < 0) {
    close(gate[1]);
    return 0;
  }
  int fd = syscall(SYS_pidfd_open, child, O_NONBLOCK);
  int ep = epoll_create1(EPOLL_CLOEXEC);
  struct epoll_event ev = {.events = EPOLLIN | EPOLLET, .data.u64 = 77};
  struct pollfd watch = {.fd = dup(fd), .events = POLLIN};
  char buf[256], path[64], expected[64];
  snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", watch.fd);
  snprintf(expected, sizeof(expected), "Pid:\t%d\n", child);
  int ok = fd >= 0 && watch.fd >= 0 && ep >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC &&
           (fcntl(fd, F_GETFL) & O_NONBLOCK) && read(fd, buf, 1) == -1 && errno == EINVAL && !poll(&watch, 1, 0) &&
           !epoll_ctl(ep, EPOLL_CTL_ADD, watch.fd, &ev) && contents(path, buf, sizeof(buf), 32) > 0 &&
           strstr(buf, expected);
  struct timespec timeout = {.tv_nsec = 1000000000};
  ok = ok && syscall(SYS_epoll_pwait2, ep, &ev, 1, &timeout, NULL, 8) == -1 && errno == EINVAL;
  timeout.tv_nsec = 0;
  ok = ok && syscall(SYS_epoll_pwait2, ep, &ev, 1, &timeout, NULL, 8) == 0;
  siginfo_t info = {.si_pid = -1};
  ok = ok && !waitid(P_PID, child, &info, WEXITED | WNOHANG) && !info.si_pid &&
       syscall(SYS_waitid, 3, fd, &info, WEXITED, NULL) == -1 && errno == EAGAIN;
  close(fd);
  ok = ok && syscall(SYS_pidfd_send_signal, watch.fd, 0, NULL, 0) == 0 &&
       syscall(SYS_pidfd_send_signal, watch.fd, SIGTERM, NULL, 3) == -1 && errno == EINVAL;
  if (by_signal) { ok &= syscall(SYS_pidfd_send_signal, watch.fd, SIGKILL, NULL, 0) == 0; }
  close(gate[1]);
  timeout.tv_sec = 2;
  ok = ok && syscall(SYS_epoll_pwait2, ep, &ev, 1, &timeout, NULL, 8) == 1 && ev.data.u64 == 77 &&
       ev.events == EPOLLIN && poll(&watch, 1, 0) == 1 && watch.revents == POLLIN;
  ok = ok && syscall(SYS_waitid, 3, watch.fd, &info, WEXITED | WNOWAIT, NULL) == 0 && info.si_pid == child &&
       info.si_signo == SIGCHLD && info.si_code == (by_signal ? CLD_KILLED : CLD_EXITED) &&
       info.si_status == (by_signal ? SIGKILL : 17);
  int zombie = syscall(SYS_pidfd_open, child, 0);
  int status;
  int waited = waitpid(child, &status, 0);
  ok = ok && zombie >= 0 && waited == child &&
       (by_signal ? (WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)
                  : (WIFEXITED(status) && WEXITSTATUS(status) == 17)) &&
       poll(&watch, 1, 0) == 1 && watch.revents == (POLLIN | POLLHUP) && epoll_wait(ep, &ev, 1, 0) == 1 &&
       (ev.events & EPOLLHUP) && contents(path, buf, sizeof(buf), 32) > 0 && strstr(buf, "Pid:\t-1\n") &&
       syscall(SYS_pidfd_open, child, 0) == -1 && errno == ESRCH &&
       syscall(SYS_pidfd_send_signal, watch.fd, 0, NULL, 0) == -1 && errno == ESRCH;
  close(zombie);
  close(watch.fd);
  close(ep);
  return ok;
}

static int pidfds(void) {
  int ok = syscall(SYS_pidfd_open, 0, 0) == -1 && errno == EINVAL && syscall(SYS_pidfd_open, getpid(), 1) == -1 &&
           errno == EINVAL && pidfd_lifetime(0) && pidfd_lifetime(1);
  pid_t child = fork();
  if (!child) {
    usleep(10000);
    _exit(23);
  }
  siginfo_t info;
  ok = ok && child > 0 && !waitid(P_PID, child, &info, WEXITED) && info.si_pid == child && info.si_status == 23 &&
       waitpid(child, NULL, WNOHANG) == -1 && errno == ECHILD;
  printf("[spore] pidfd exit and reaping: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

static int link_sockets(void) {
  uint16_t protocol = htons(0x88b5);
  int cooked = socket(AF_PACKET, SOCK_DGRAM | SOCK_NONBLOCK, protocol);
  int raw = socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK, protocol);
  struct sockaddr_ll lo = {.sll_family = AF_PACKET, .sll_ifindex = 1, .sll_protocol = protocol, .sll_halen = 6},
                     src = {0};
  socklen_t len = sizeof(src);
  struct pollfd p = {.fd = raw, .events = POLLIN};
  unsigned char frame[32];
  int ok = cooked >= 0 && raw >= 0 && !bind(raw, (void *)&lo, sizeof(lo)) && !bind(cooked, (void *)&lo, sizeof(lo)) &&
           !getsockname(raw, (void *)&src, &len) && src.sll_ifindex == 1 && src.sll_protocol == protocol &&
           sendto(cooked, "packet", 6, 0, (void *)&lo, sizeof(lo)) == 6 && poll(&p, 1, 0) == 1 &&
           recvfrom(raw, frame, sizeof(frame), 0, (void *)&src, &len) == 20 && len == sizeof(src) &&
           src.sll_hatype == 772 && frame[12] == 0x88 && frame[13] == 0xb5 && !memcmp(frame + 14, "packet", 6) &&
           recv(cooked, frame, sizeof(frame), 0) == 6 && !memcmp(frame, "packet", 6);
  if (cooked >= 0) close(cooked);
  if (raw >= 0) close(raw);
  pid_t child = fork();
  if (!child) _exit(setuid(1000) || socket(AF_PACKET, SOCK_DGRAM, protocol) != -1 || errno != EPERM);
  int status;
  ok = ok && child > 0 && waitpid(child, &status, 0) == child && !status;
  printf("[spore] link socket framing and permissions: %s (%d)\n", ok ? "PASS" : "FAIL", errno);
  return ok;
}

static int inet6_loopback(void) {
  struct sockaddr_in6 sa = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT}, name = {0};
  int udp = socket(AF_INET6, SOCK_DGRAM, 0), sender = socket(AF_INET6, SOCK_DGRAM, 0), one = 1;
  socklen_t len = sizeof(sa);
  char data[4];
  int ok = udp >= 0 && sender >= 0 && !bind(udp, (void *)&sa, len) && !getsockname(udp, (void *)&sa, &len) &&
           len == sizeof(sa) && sa.sin6_port && IN6_IS_ADDR_LOOPBACK(&sa.sin6_addr) &&
           sendto(sender, "abc", 3, 0, (void *)&sa, len) == 3 &&
           recvfrom(udp, data, 4, MSG_DONTWAIT, (void *)&name, &len) == 3 && !memcmp(data, "abc", 3) &&
           len == sizeof(name) && IN6_IS_ADDR_LOOPBACK(&name.sin6_addr);
  close(udp);
  close(sender);
  struct stat st;
  char text[512];
  int listener = socket(AF_INET6, SOCK_STREAM, 0);
  sa = (struct sockaddr_in6){.sin6_family = AF_INET6};
  len = sizeof(sa);
  ok = ok && listener >= 0 && !bind(listener, (void *)&sa, len) && !listen(listener, 2) && !fstat(listener, &st) &&
       tcp_diagnostics(st.st_ino, AF_INET6) && contents("/proc/net/tcp6", text, sizeof(text), 127) > 0 &&
       strstr(text, "00000000000000000000000000000000:") && !getsockname(listener, (void *)&sa, &len) && sa.sin6_port;
  for (int v6 = 1; ok && v6 >= 0; --v6) {
    int client = socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in v4 = {
      .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = sa.sin6_port};
    sa.sin6_addr = in6addr_loopback;
    ok = client >= 0 && !connect(client, v6 ? (void *)&sa : (void *)&v4, v6 ? sizeof(sa) : sizeof(v4));
    int peer = ok ? accept(listener, (void *)&name, &len) : -1;
    int family = 0;
    socklen_t size = sizeof(family);
    ok = ok && peer >= 0 && len == sizeof(sa) && name.sin6_family == AF_INET6 &&
         (v6 ? IN6_IS_ADDR_LOOPBACK(&name.sin6_addr) : IN6_IS_ADDR_V4MAPPED(&name.sin6_addr)) &&
         !getsockopt(peer, SOL_SOCKET, SO_DOMAIN, &family, &size) && family == AF_INET6 &&
         write(client, "hi", 2) == 2 && read(peer, data, 2) == 2 && !memcmp(data, "hi", 2);
    close(client);
    if (peer >= 0) close(peer);
  }
  close(listener);
  int v6 = socket(AF_INET6, SOCK_DGRAM, 0), v4 = socket(AF_INET, SOCK_DGRAM, 0);
  sa = (struct sockaddr_in6){.sin6_family = AF_INET6};
  len = sizeof(sa);
  ok = ok && !setsockopt(v6, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one)) && !bind(v6, (void *)&sa, len) &&
       !getsockname(v6, (void *)&sa, &len);
  struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = sa.sin6_port};
  ok = ok && !bind(v4, (void *)&local, sizeof(local));
  printf("[spore] IPv6 loopback, dual stack and v6-only binds: %s (%d)\n", ok ? "PASS" : "FAIL", errno);
  close(v4);
  close(v6);
  return ok;
}

static int restrict_files(void) {
  const char *dir = "/tmp/inside", *good = "/tmp/inside/good", *bad = "/tmp/outside";
  if (mkdir(dir, 0700)) return 0;
  int a = open(good, O_CREAT | O_RDWR, 0600), b = open(bad, O_CREAT | O_RDWR, 0600);
  if (a < 0 || b < 0 || symlink(bad, "/tmp/inside/link")) return 0;
  pid_t pid = fork();
  if (!pid) {
    int d = open(dir, O_PATH | O_DIRECTORY);
    struct landlock_ruleset_attr attr = {.handled_access_fs =
                                           LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE |
                                           LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_REMOVE_FILE};
    int rules = syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0);
    struct landlock_path_beneath_attr rule = {.allowed_access = LANDLOCK_ACCESS_FS_READ_FILE, .parent_fd = d};
    if (syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION) != 1 || d < 0 || rules < 0 ||
        syscall(SYS_landlock_add_rule, rules, LANDLOCK_RULE_PATH_BENEATH, &rule, 0) ||
        prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || syscall(SYS_landlock_restrict_self, rules, 0))
      _exit(1);
    close(d);
    close(rules);
    if (open(good, O_RDONLY) < 0 || write(b, "x", 1) != 1) _exit(2);
    if (open(bad, O_RDONLY) >= 0 || errno != EACCES || open("/tmp/inside/link", O_RDONLY) >= 0 || errno != EACCES)
      _exit(3);
    if (open(good, O_WRONLY | O_TRUNC) >= 0 || errno != EACCES ||
        open("/tmp/inside/new", O_CREAT | O_RDWR, 0600) >= 0 || errno != EACCES)
      _exit(4);
    if (unlink(bad) == 0 || errno != EACCES || rename(good, "/tmp/outside2") == 0 || errno != EXDEV) _exit(5);
    pid_t child = fork();
    if (!child) _exit(open(bad, O_RDONLY) >= 0 || errno != EACCES);
    int st;
    _exit(child < 0 || waitpid(child, &st, 0) != child || st ? 6 : 0);
  }
  int status = -1;
  int ok = pid > 0 && waitpid(pid, &status, 0) == pid && !status;
  close(a);
  close(b);
  unlink(bad);
  unlink(good);
  unlink("/tmp/inside/link");
  rmdir(dir);
  printf("[spore] Landlock path rules and inheritance: %s (%d)\n", ok ? "PASS" : "FAIL", status);
  return ok;
}

static void *fault_worker(void *arg) {
  volatile unsigned char *p = arg;
  if (p[23] != 97) return (void *)1;
  p[4096] = 76;
  return NULL;
}
static int user_faults(void) {
  int fd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
  unsigned char *base = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (fd < 0 || base == MAP_FAILED) return 0;
  struct uffdio_api api = {.api = UFFD_API};
  struct uffdio_register reg = {.range = {(uintptr_t)base, 8192}, .mode = UFFDIO_REGISTER_MODE_MISSING};
  static char source[4096];
  source[23] = 97;
  struct uffdio_copy cp = {.dst = (uintptr_t)base, .src = (uintptr_t)source, .len = 4096};
  struct uffdio_zeropage zero = {.range = {(uintptr_t)(base + 4096), 4096}};
  struct uffd_msg msg;
  struct pollfd p = {.fd = fd, .events = POLLIN};
  pthread_t t;
  int ok = !ioctl(fd, UFFDIO_API, &api) && !ioctl(fd, UFFDIO_REGISTER, &reg) && read(fd, &msg, sizeof(msg)) < 0 &&
           errno == EAGAIN && !pthread_create(&t, NULL, fault_worker, base);
  int started = ok;
  ok = ok && poll(&p, 1, 2000) == 1 && read(fd, &msg, sizeof(msg)) == sizeof(msg) &&
       msg.event == UFFD_EVENT_PAGEFAULT && msg.arg.pagefault.address == (uintptr_t)base && !msg.arg.pagefault.flags &&
       !ioctl(fd, UFFDIO_COPY, &cp) && cp.copy == 4096 && poll(&p, 1, 2000) == 1 &&
       read(fd, &msg, sizeof(msg)) == sizeof(msg) && msg.arg.pagefault.address == (uintptr_t)(base + 4096) &&
       (msg.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_WRITE) && !ioctl(fd, UFFDIO_ZEROPAGE, &zero) &&
       zero.zeropage == 4096;
  if (ioctl(fd, UFFDIO_UNREGISTER, &reg.range)) ok = 0;
  close(fd);
  void *result = NULL;
  if (started) pthread_join(t, &result);
  ok = ok && !result && base[4096] == 76 && base[4097] == 0;
  printf("[spore] userfaultfd copy and zero on missing pages: %s (%d)\n", ok ? "PASS" : "FAIL", errno);
  munmap(base, 8192);
  return ok;
}

static int data_maps(void) {
  int ok = 1;
  for (unsigned type = BPF_MAP_TYPE_HASH; type <= BPF_MAP_TYPE_ARRAY; type++) {
    union bpf_attr attr = {.map_type = type, .key_size = 4, .value_size = 8, .max_entries = 3};
    int fd = syscall(SYS_bpf, BPF_MAP_CREATE, &attr, sizeof(attr));
    unsigned key = 1;
    uint64_t value = 12345;
    attr = (union bpf_attr){.map_fd = fd, .key = (uintptr_t)&key, .value = (uintptr_t)&value};
    ok = ok && fd >= 0 && !syscall(SYS_bpf, BPF_MAP_UPDATE_ELEM, &attr, sizeof(attr));
    value = 0;
    ok = ok && !syscall(SYS_bpf, BPF_MAP_LOOKUP_ELEM, &attr, sizeof(attr)) && value == 12345;
    attr.flags = BPF_NOEXIST;
    ok = ok && syscall(SYS_bpf, BPF_MAP_UPDATE_ELEM, &attr, sizeof(attr)) == -1 && errno == EEXIST;
    attr.flags = 0;
    if (type == BPF_MAP_TYPE_HASH) {
      attr.value = 0;
      ok = ok && !syscall(SYS_bpf, BPF_MAP_DELETE_ELEM, &attr, sizeof(attr)) &&
           syscall(SYS_bpf, BPF_MAP_LOOKUP_ELEM, &attr, sizeof(attr)) == -1 && errno == ENOENT;
    }
    union bpf_attr freeze = {.map_fd = fd};
    ok = ok && !syscall(SYS_bpf, BPF_MAP_FREEZE, &freeze, sizeof(freeze)) &&
         syscall(SYS_bpf, BPF_MAP_UPDATE_ELEM, &attr, sizeof(attr)) == -1 && errno == EPERM;
    if (fd >= 0) close(fd);
  }
  printf("[spore] BPF array and hash maps: %s (%d)\n", ok ? "PASS" : "FAIL", errno);
  return ok;
}

static int software_events(void) {
  struct perf_event_attr a = {.size = sizeof(a),
                              .type = PERF_TYPE_SOFTWARE,
                              .config = PERF_COUNT_SW_TASK_CLOCK,
                              .disabled = 1,
                              .read_format = PERF_FORMAT_ID};
  int fd = syscall(SYS_perf_event_open, &a, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
  uint64_t id = 0, v[2] = {0}, after[2] = {0};
  int ok = fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC && !ioctl(fd, PERF_EVENT_IOC_ID, &id) && id &&
           read(fd, v, sizeof(v)) == sizeof(v) && !v[0] && v[1] == id && !ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
  for (int i = 0; i < 100; i++)
    syscall(SYS_getpid);
  ok = ok && !ioctl(fd, PERF_EVENT_IOC_DISABLE, 0) && read(fd, v, sizeof(v)) == sizeof(v) && v[0] > 0 &&
       read(fd, after, sizeof(after)) == sizeof(after) && after[0] == v[0] && !ioctl(fd, PERF_EVENT_IOC_RESET, 0) &&
       read(fd, v, sizeof(v)) == sizeof(v) && !v[0];
  if (fd >= 0) close(fd);
  printf("[spore] software task clock: %s (%d)\n", ok ? "PASS" : "FAIL", errno);
  return ok;
}

static int process_vectors(void) {
  char source[] = "abcdefgh", dest[8] = {0};
  struct iovec local[] = {{dest, 3}, {dest + 3, 5}}, remote[] = {{source + 4, 4}, {source, 4}};
  int ok = process_vm_readv(getpid(), local, 2, remote, 2, 0) == 8 && !memcmp(dest, "efghabcd", 8);
  if (!ok) printf("readv split failed errno=%d dest=%.8s\n", errno, dest);
  remote[1].iov_base = NULL;
  ok = ok && process_vm_readv(getpid(), local, 2, remote, 2, 0) == 4 &&
       process_vm_readv(getpid(), local, 2, remote, 2, 1) == -1 && errno == EINVAL;
  if (!ok) printf("readv partial failed errno=%d\n", errno);
  pid_t child = fork();
  if (!child) {
    pause();
    _exit(0);
  }
  int status;
  if (child > 0) {
    ok = ok && process_vm_readv(child, local, 2, remote, 1, 0) == -1 && errno == EPERM;
    kill(child, SIGKILL);
    waitpid(child, &status, 0);
  } else ok = 0;
  printf("[spore] process vector reads and trace consent: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

static int stable_record(const char *path) {
  char original[32] = {0}, text[4096];
  if (prctl(PR_GET_NAME, original) || prctl(PR_SET_NAME, "x")) return 0;
  int fd = open(path, O_RDONLY), alias = dup(fd);
  ssize_t n = read(fd, text, sizeof(text) - 1);
  int ok = n > 0 && text[n - 1] == '\n' && !prctl(PR_SET_NAME, "longer-record") && read(alias, text, sizeof(text)) == 0;
  if (lseek(alias, 0, SEEK_SET) || read(fd, text, 1) != 1 || prctl(PR_SET_NAME, "short")) ok = 0;
  n = read(alias, text + 1, sizeof(text) - 2);
  if (n > 0) text[n + 1] = 0;
  ok = ok && n > 0 && strstr(text, "longer-record") && read(fd, text, 1) == 0;
  if (lseek(fd, 0, SEEK_SET)) ok = 0;
  n = read(fd, text, sizeof(text) - 1);
  if (n > 0) text[n] = 0;
  ok = ok && n > 0 && strstr(text, "short");
  close(fd);
  close(alias);
  prctl(PR_SET_NAME, original);
  printf("[spore] stable reads and rewind %s: %s\n", path, ok ? "PASS" : "FAIL");
  return ok;
}

static int kernel_log(void) {
  char a[4096], b[4096];
  int reader = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
  int other = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
  int writer = open("/dev/kmsg", O_WRONLY);
  struct stat st;
  struct pollfd p = {.fd = reader, .events = POLLIN};
  int ok =
    reader >= 0 && other >= 0 && writer >= 0 && !fstat(reader, &st) && S_ISCHR(st.st_mode) && st.st_rdev == 0x10b;
  ssize_t n = read(reader, a, sizeof(a));
  ok = ok && n > 0 && read(other, b, sizeof(b)) == n && !memcmp(a, b, n) && a[n - 1] == '\n';
  ok = ok && lseek(reader, 0, SEEK_END) == 0 && read(reader, a, sizeof(a)) == -1 && errno == EAGAIN && !poll(&p, 1, 0);
  static const char message[] = "<5>spore kmsg test\n";
  ok = ok && write(writer, message, sizeof(message) - 1) == sizeof(message) - 1 && poll(&p, 1, 1000) == 1 &&
       p.revents == POLLIN;
  n = read(reader, a, sizeof(a) - 1);
  if (n > 0) { a[n] = 0; }
  ok = ok && n > 0 && !strncmp(a, "13,", 3) && strstr(a, ",-;spore kmsg test\n") && !poll(&p, 1, 0);
  close(reader);
  close(other);
  close(writer);
  // PID tests just forked and reaped children. Their ordinary exits should
  // leave the initial boot messages intact.
  n = syscall(SYS_syslog, 3, b, sizeof(b) - 1);
  if (n > 0) { b[n] = 0; }
  ok = ok && n > 0 && strstr(b, "spore kmsg test") && !strstr(b, "[kernel] exit") && !strstr(b, "[kernel] execve ");
  printf("[spore] kernel log records and cursors: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

int integration_linux_interfaces(void) {
  int records = stable_record("/proc/self/stat");
  records &= stable_record("/proc/self/status");
  int a = clocks(), b = files(), c = sockets(), d = credentials();
  printf("[spore] Linux clocks, procfs and socket tables: %s (%d %d %d %d)\n", a && b && c && d ? "PASS" : "FAIL", a, b,
         c, d);
  return records && link_sockets() && inet6_loopback() && restrict_files() && user_faults() && data_maps() &&
         software_events() && process_vectors() && pidfds() && kernel_log() && a && b && c && d;
}
