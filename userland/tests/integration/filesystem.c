#include "integration.h"

#include "dirent64.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static int inotify_shared_watch(void) {
  int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (fd < 0) { return 0; }
  int wd = inotify_add_watch(fd, "/tmp", IN_MODIFY);
  int alias = dup(fd);
  close(fd);
  if (alias < 0) { return 0; }
  char events[32];
  int ok = wd > 0 && read(alias, events, sizeof(events)) == -1 && errno == EAGAIN;
  pid_t child = fork();
  if (child == 0) { _exit(inotify_rm_watch(alias, wd) == 0 ? 0 : 1); }
  int status;
  ok = child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0 && ok;
  ok = ok && inotify_rm_watch(alias, wd) == -1 && errno == EINVAL && inotify_add_watch(alias, "/tmp", IN_MODIFY) > 0;
  close(alias);
  return ok;
}

static int getdents_proc_batches(void) {
  int fd = open("/proc/self", O_RDONLY | O_DIRECTORY);
  if (fd < 0) { return 0; }
  unsigned seen = 0;
  // One record at a time, including smaps_rollup and oom_score_adj.
  char dents[40];
  for (;;) {
    long bytes = syscall(SYS_getdents64, fd, dents, sizeof(dents));
    if (bytes < 0) {
      close(fd);
      return 0;
    }
    if (bytes == 0) { break; }
    for (long off = 0; off < bytes;) {
      struct linux_dirent64 *ent = (struct linux_dirent64 *)(dents + off);
      if (ent->d_reclen == 0 || off + ent->d_reclen > bytes) {
        close(fd);
        return 0;
      }
      unsigned bit = 0;
      if (strcmp(ent->d_name, "stat") == 0) {
        bit = 1;
      } else if (strcmp(ent->d_name, "cwd") == 0) {
        if (ent->d_type != DT_LNK) {
          close(fd);
          return 0;
        }
        bit = 2;
      } else if (strcmp(ent->d_name, "exe") == 0) {
        if (ent->d_type != DT_LNK) {
          close(fd);
          return 0;
        }
        bit = 4;
      }
      if (bit != 0 && (seen & bit) != 0) {
        close(fd);
        return 0;
      }
      seen |= bit;
      off += ent->d_reclen;
    }
  }
  close(fd);
  return seen == 7;
}

static int getdents_fault_resume(void) {
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  char *buf = mmap(NULL, page * 2, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
  if (buf == MAP_FAILED) { return 0; }
  int reference = open("/proc/self", O_RDONLY | O_DIRECTORY);
  int fd = open("/proc/self", O_RDONLY | O_DIRECTORY);
  char expected[1024], resumed[1024];
  long size = reference < 0 ? -1 : syscall(SYS_getdents64, reference, expected, sizeof(expected));
  int ok = size > 0 && fd >= 0 && munmap(buf + page, page) == 0;
  if (ok) {
    struct linux_dirent64 *first = (struct linux_dirent64 *)expected;
    size_t len = first->d_reclen;
    char *split = buf + page - len;
    ok = len < (size_t)size && syscall(SYS_getdents64, fd, split, sizeof(expected)) == (long)len &&
         strcmp(((struct linux_dirent64 *)split)->d_name, first->d_name) == 0;
    ok = ok && syscall(SYS_getdents64, fd, buf + page - 1, sizeof(resumed)) == -1 && errno == EFAULT;
    long bytes = syscall(SYS_getdents64, fd, resumed, size - (long)len);
    ok = ok && bytes == size - (long)len &&
         strcmp(((struct linux_dirent64 *)resumed)->d_name, ((struct linux_dirent64 *)(expected + len))->d_name) == 0;
  }
  if (fd >= 0) { close(fd); }
  if (reference >= 0) { close(reference); }
  munmap(buf, page * 2);
  return ok;
}

static int eventfd_counter(void) {
  int fd = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
  if (fd < 0) { return 0; }
  eventfd_t value;
  struct pollfd pfd = {.fd = fd, .events = POLLIN | POLLOUT};
  int ok = eventfd_read(fd, &value) == -1 && errno == EAGAIN && eventfd_write(fd, UINT64_MAX) == -1 &&
           errno == EINVAL && eventfd_write(fd, UINT64_MAX - 1) == 0 && poll(&pfd, 1, 0) == 1 &&
           pfd.revents == POLLIN && eventfd_write(fd, 1) == -1 && errno == EAGAIN && eventfd_read(fd, &value) == 0 &&
           value == 1 && poll(&pfd, 1, 0) == 1 && pfd.revents == (POLLIN | POLLOUT);
  close(fd);

  fd = eventfd(0, 0);
  if (fd < 0) { return 0; }
  pid_t child = fork();
  if (child == 0) {
    integration_sleep_ms(25);
    _exit(eventfd_write(fd, UINT64_MAX - 1) != 0);
  }
  int status;
  ok = child > 0 && eventfd_read(fd, &value) == 0 && value == UINT64_MAX - 1 && ok;
  if (child > 0) { ok = waitpid(child, &status, 0) == child && status == 0 && ok; }
  if (!ok || eventfd_write(fd, UINT64_MAX - 1) != 0) {
    close(fd);
    return 0;
  }
  child = fork();
  if (child == 0) {
    integration_sleep_ms(25);
    _exit(eventfd_read(fd, &value) != 0 || value != UINT64_MAX - 1);
  }
  ok = child > 0 && eventfd_write(fd, 3) == 0 && eventfd_read(fd, &value) == 0 && value == 3;
  if (child > 0) { ok = waitpid(child, &status, 0) == child && status == 0 && ok; }
  close(fd);
  printf("[spore] eventfd capacity, semaphore and blocked transfers: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

static int high_fd_limit(void) {
  int counter = eventfd(1, EFD_NONBLOCK), fd = fcntl(counter, F_DUPFD_CLOEXEC, 900);
  if (fd < 0) { return 0; }
  struct rlimit limit;
  if (getrlimit(RLIMIT_NOFILE, &limit) != 0) { return 0; }
  limit.rlim_cur = 16;
  if (setrlimit(RLIMIT_NOFILE, &limit) != 0) { return 0; }
  fd_set reads, writes;
  FD_ZERO(&reads);
  FD_SET(fd, &reads);
  FD_ZERO(&writes);
  FD_SET(fd, &writes);
  struct timeval now = {0};
  if (select(fd + 1, &reads, &writes, NULL, &now) != 2 || !FD_ISSET(fd, &reads) || !FD_ISSET(fd, &writes) ||
      fcntl(fd, F_GETFD) != FD_CLOEXEC || dup2(counter, fd + 1) != -1 || errno != EBADF) {
    return 0;
  }
  pid_t child = fork();
  if (!child) {
    struct rlimit inherited;
    eventfd_t value;
    _exit(getrlimit(RLIMIT_NOFILE, &inherited) || inherited.rlim_cur != 16 || eventfd_read(fd, &value) || value != 1);
  }
  int status;
  if (child < 0 || waitpid(child, &status, 0) != child || status != 0) { return 0; }
  close(fd);
  FD_ZERO(&reads);
  FD_SET(fd, &reads);
  return select(fd + 1, &reads, NULL, NULL, &now) == -1 && errno == EBADF;
}

static int fd_limit_regression(void) {
  pid_t child = fork();
  if (!child) { _exit(!high_fd_limit()); }
  int status;
  int ok = child > 0 && waitpid(child, &status, 0) == child && status == 0;
  printf("[spore] sparse descriptors and inherited limits: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

static int epoll_watch_lifetime(void) {
  int ep = epoll_create1(0), counter = eventfd(0, EFD_NONBLOCK), alias = dup(counter);
  struct epoll_event watch = {.events = EPOLLIN, .data.u64 = 42}, event;
  int ok = ep >= 0 && alias >= 0 && epoll_ctl(ep, EPOLL_CTL_MOD, counter, &watch) == -1 && errno == ENOENT &&
           epoll_ctl(ep, EPOLL_CTL_ADD, counter, &watch) == 0 && epoll_ctl(ep, EPOLL_CTL_ADD, counter, &watch) == -1 &&
           errno == EEXIST;
  close(counter);
  int replacement = eventfd(0, EFD_NONBLOCK);
  ok = ok && replacement == counter && eventfd_write(replacement, 1) == 0 && epoll_wait(ep, &event, 1, 0) == 0 &&
       eventfd_write(alias, 1) == 0 && epoll_wait(ep, &event, 1, 0) == 1 && event.data.u64 == 42;
  close(alias);
  ok =
    ok && epoll_wait(ep, &event, 1, 0) == 0 && epoll_ctl(ep, EPOLL_CTL_DEL, replacement, NULL) == -1 && errno == ENOENT;
  close(replacement);
  close(ep);
  return ok;
}

static int epoll_ready_queue(void) {
  int ep = epoll_create1(0), outer = epoll_create1(0), p[2];
  if (ep < 0 || outer < 0 || pipe(p)) { return 0; }
  struct epoll_event w = {.events = EPOLLIN, .data.u64 = 42}, e;
  int ok = epoll_ctl(outer, EPOLL_CTL_ADD, ep, &w) == 0;
  w.events |= EPOLLET;
  char byte;
  ok = ok && epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &w) == 0 && write(p[1], "ab", 2) == 2 &&
       epoll_wait(outer, &e, 1, 0) == 1 && epoll_wait(ep, &e, 1, 0) == 1 && read(p[0], &byte, 1) == 1 &&
       epoll_wait(ep, &e, 1, 0) == 0 && epoll_wait(outer, &e, 1, 0) == 0 && read(p[0], &byte, 1) == 1 &&
       write(p[1], "c", 1) == 1 && epoll_wait(ep, &e, 1, 0) == 1;
  w.events = EPOLLIN | EPOLLONESHOT;
  ok = ok && epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &w) == 0 && epoll_wait(ep, &e, 1, 0) == 1 &&
       epoll_wait(ep, &e, 1, 0) == 0 && epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &w) == 0 && epoll_wait(ep, &e, 1, 0) == 1;
  int counter = eventfd(0, EFD_NONBLOCK);
  w.events = EPOLLIN | EPOLLET;
  ok = ok && counter >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, counter, &w) == 0 && eventfd_write(counter, 1) == 0 &&
       epoll_wait(ep, &e, 1, 0) == 1 && epoll_wait(ep, &e, 1, 0) == 0 && eventfd_write(counter, 1) == 0 &&
       epoll_wait(ep, &e, 1, 0) == 1;
  if (counter >= 0) { close(counter); }
  close(p[0]);
  close(p[1]);
  close(outer);
  close(ep);
  printf("[spore] nested epoll, edge transitions and one-shot rearm: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

static int pathname_page_boundary(void) {
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  char *buf = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (buf == MAP_FAILED) { return 0; }
  const char name[] = "/etc/motd";
  struct stat st;
  char *split = buf + page - 3;
  memcpy(split, name, sizeof(name));
  int ok = stat(split, &st) == 0;
  if (munmap(buf + page, page) != 0) { ok = 0; }
  char *last = buf + page - sizeof(name);
  memcpy(last, name, sizeof(name));
  ok = ok && stat(last, &st) == 0;
  buf[page - 1] = 'x';
  ok = ok && stat(last, &st) == -1 && errno == EFAULT;
  munmap(buf, page);
  return ok;
}

static bool check_record_locks(int fd, bool locked) {
  pid_t owner = getpid(), child = fork();
  if (child == 0) {
    struct flock left = {.l_type = F_WRLCK, .l_start = 20, .l_len = 1};
    struct flock right = {.l_type = F_RDLCK, .l_start = 60, .l_len = 1};
    if (fcntl(fd, F_GETLK, &left) || fcntl(fd, F_GETLK, &right)) { _exit(1); }
    if (locked) {
      if (left.l_pid != owner || left.l_type != F_WRLCK || left.l_start != 10 || left.l_len != 20 ||
          right.l_pid != owner || right.l_type != F_WRLCK || right.l_start != 50 || right.l_len != 50) {
        _exit(1);
      }
      if (fcntl(fd, F_SETLK, &left) != -1 || errno != EAGAIN) { _exit(1); }
    } else if (left.l_type != F_UNLCK || right.l_type != F_UNLCK) {
      _exit(1);
    }
    struct flock hole = {.l_type = F_WRLCK, .l_start = 30, .l_len = 20};
    _exit(fcntl(fd, F_SETLK, &hole) ? 1 : 0);
  }
  int status;
  return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool check_xattrs(const char *path, const char *alias) {
  int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
  char buf[64];
  const char data[] = "a\0bc";
  bool ok = fd >= 0 && !setxattr(path, "user.key", data, sizeof(data), XATTR_CREATE) &&
            fsetxattr(fd, "user.key", "", 0, XATTR_CREATE) < 0 && errno == EEXIST && !link(path, alias) &&
            getxattr(alias, "user.key", NULL, 0) == sizeof(data) && fgetxattr(fd, "user.key", buf, 1) < 0 &&
            errno == ERANGE && !lsetxattr(alias, "user.b", "", 0, 0) && listxattr(path, NULL, 0) == 16 &&
            flistxattr(fd, buf, sizeof(buf)) == 16 && !memcmp(buf, "user.b\0user.key", 16) &&
            lgetxattr(path, "user.key", buf, sizeof(buf)) == sizeof(data) && !memcmp(buf, data, sizeof(data)) &&
            !lremovexattr(alias, "user.b") && !unlink(alias) && !unlink(path) &&
            !fsetxattr(fd, "user.key", "xy", 2, XATTR_REPLACE) && fgetxattr(fd, "user.key", buf, sizeof(buf)) == 2 &&
            !memcmp(buf, "xy", 2) && !fremovexattr(fd, "user.key") && fgetxattr(fd, "user.key", buf, sizeof(buf)) < 0 &&
            errno == ENODATA;
  if (fd >= 0) close(fd);
  printf("[spore] extended attributes %s: %s (%d)\n", path, ok ? "PASS" : "FAIL", errno);
  return ok;
}

static bool allocate_and_punch(const char *path) {
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) { return false; }
  unlink(path);
  struct stat before, after;
  const size_t page = 4096, bytes = 18 * page;
  bool ok = !fallocate(fd, 0, 0, bytes) && !fstat(fd, &before) && before.st_size == (off_t)bytes &&
            before.st_blocks >= (blkcnt_t)(bytes / 512);
  unsigned char *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED) {
    close(fd);
    return false;
  }
  memset(map, 'A', bytes);
  ok = ok && !fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 10 * page + 1, 6 * page - 2) &&
       !fstat(fd, &after) && after.st_size == before.st_size && after.st_blocks < before.st_blocks &&
       map[10 * page] == 'A' && !map[10 * page + 1] && !map[12 * page] && !map[16 * page - 2] &&
       map[16 * page - 1] == 'A' && map[17 * page] == 'A';
  munmap(map, bytes);
  unsigned char buf[2];
  ok = ok && pread(fd, buf, 2, 10 * page) == 2 && buf[0] == 'A' && !buf[1] &&
       lseek(fd, 11 * page, SEEK_HOLE) == (off_t)(11 * page) && !fallocate(fd, 0, 11 * page, 4 * page) &&
       lseek(fd, 11 * page, SEEK_DATA) == (off_t)(11 * page) && pread(fd, buf, 2, 11 * page) == 2 && !buf[0] && !buf[1];
  close(fd);
  printf("[spore] fallocate and hole punch %s: %s\n", path, ok ? "PASS" : "FAIL");
  return ok;
}

static bool file_transfers(void) {
  int in = open("/tmp/xfer-in", O_CREAT | O_TRUNC | O_RDWR, 0600);
  int out = open("/tmp/xfer-out", O_CREAT | O_TRUNC | O_RDWR, 0600);
  int p[2], q[2], pair[2];
  if (in < 0 || out < 0 || pipe(p) || pipe(q) || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair)) {
    return false;
  }
  unlink("/tmp/xfer-in");
  unlink("/tmp/xfer-out");
  char b[16];
  off_t x = 1, y = 3;
  bool ok = posix_fadvise(in, 0, 0, POSIX_FADV_SEQUENTIAL) == 0 &&
            posix_fadvise(p[0], 0, 0, POSIX_FADV_NORMAL) == ESPIPE && posix_fadvise(in, 0, 0, 99) == EINVAL &&
            write(in, "0123456789", 10) == 10 && syscall(SYS_copy_file_range, in, &x, out, &y, 5, 0) == 5 && x == 6 &&
            y == 8 && lseek(in, 0, SEEK_CUR) == 10 && lseek(out, 0, SEEK_CUR) == 0 && pread(out, b, 5, 3) == 5 &&
            !memcmp(b, "12345", 5) && sendfile(pair[0], in, &x, 20) == 4 && x == 10 && read(pair[1], b, 4) == 4 &&
            !memcmp(b, "6789", 4) && tee(p[0], q[1], 3, SPLICE_F_NONBLOCK) == -1 && errno == EAGAIN &&
            lseek(in, 0, SEEK_SET) == 0 && splice(in, NULL, p[1], NULL, 6, 0) == 6 && tee(p[0], q[1], 4, 0) == 4 &&
            read(q[0], b, 4) == 4 && !memcmp(b, "0123", 4) && splice(p[0], NULL, out, NULL, 6, 0) == 6 &&
            pread(out, b, 6, 0) == 6 && !memcmp(b, "012345", 6);
  pid_t child = fork();
  if (!child) {
    usleep(10000);
    _exit(write(p[1], "xyz", 3) != 3);
  }
  int status;
  ok = ok && child > 0 && splice(p[0], NULL, q[1], NULL, 3, 0) == 3 && read(q[0], b, 3) == 3 && !memcmp(b, "xyz", 3);
  if (child > 0) { ok &= waitpid(child, &status, 0) == child && !status; }
  close(in);
  close(out);
  for (int i = 0; i < 2; ++i) {
    close(pair[i]);
    close(p[i]);
    close(q[i]);
  }
  printf("[spore] file, socket and pipe transfers: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

static bool pipe_resizing(void) {
  int p[2];
  if (pipe2(p, O_NONBLOCK)) { return false; }
  static char bytes[8192];
  memset(bytes, 'a', sizeof(bytes));
  bool ok = fcntl(p[0], F_SETPIPE_SZ, 4097) == 8192 && fcntl(p[1], F_GETPIPE_SZ) == 8192 &&
            write(p[1], bytes, sizeof(bytes)) == sizeof(bytes) && read(p[0], bytes, 3000) == 3000;
  memset(bytes, 'b', 3000);
  ok = ok && write(p[1], bytes, 3000) == 3000 && fcntl(p[0], F_SETPIPE_SZ, 4096) == -1 && errno == EBUSY &&
       fcntl(p[1], F_SETPIPE_SZ, 524288) == 524288 && read(p[0], bytes, sizeof(bytes)) == sizeof(bytes) &&
       bytes[0] == 'a' && bytes[5191] == 'a' && bytes[5192] == 'b' && bytes[8191] == 'b' &&
       fcntl(p[0], F_SETPIPE_SZ, 1) == 4096;
  close(p[0]);
  close(p[1]);
  return ok;
}

static bool record_lock_regression(void) {
  char path[] = "/tmp/record-lock-test";
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) { return false; }
  int alias = open(path, O_RDWR);
  int other = open(path, O_RDWR);
  unlink(path);
  struct flock lock = {.l_type = F_WRLCK, .l_start = 10, .l_len = 90};
  bool ok = alias >= 0 && fcntl(fd, F_SETLK, &lock) == 0;
  lock = (struct flock){.l_type = F_UNLCK, .l_start = 50, .l_len = -20};
  ok = ok && fcntl(alias, F_SETLK, &lock) == 0 && check_record_locks(fd, true);
  if (alias >= 0) { close(alias); }
  ok = ok && check_record_locks(fd, false);
  int copy = dup(fd);
  lock = (struct flock){.l_type = F_WRLCK, .l_len = 10};
  ok = ok && other >= 0 && copy >= 0 && syscall(SYS_kcmp, getpid(), getpid(), 0, fd, copy) == 0 &&
       syscall(SYS_kcmp, getpid(), getpid(), 0, fd, other) > 0 &&
       syscall(SYS_kcmp, getpid(), getpid(), 0, fd, -1) == -1 && errno == EBADF && !fcntl(fd, F_OFD_SETLK, &lock) &&
       !fcntl(copy, F_OFD_SETLK, &lock) && fcntl(other, F_OFD_SETLK, &lock) == -1 && errno == EAGAIN &&
       !fcntl(other, F_OFD_GETLK, &lock) && lock.l_pid == -1;
  close(fd);
  lock.l_pid = 0;
  ok = ok && fcntl(other, F_SETLK, &lock) == -1 && errno == EAGAIN;
  close(copy);
  ok = ok && !fcntl(other, F_OFD_SETLK, &lock);
  close(other);
  return ok;
}

static void flock_alarm(int signal) {
  (void)signal;
}

static int flock_regression(void) {
  const char *path = "/flock-test";
  const char *link_path = "/flock-test-link";
  int a = open(path, O_CREAT | O_RDWR | O_EXCL, 0600);
  if (a < 0) { return 0; }
  int b = link(path, link_path) == 0 ? open(link_path, O_RDWR) : -1;
  unlink(link_path);
  unlink(path);
  int ready[2];
  if (b < 0 || pipe(ready) < 0) {
    close(a);
    if (b >= 0) { close(b); }
    return 0;
  }

  int alias = dup(a);
  int ok = alias >= 0 && flock(a, LOCK_SH) == 0 && flock(b, LOCK_SH) == 0 && flock(alias, LOCK_EX | LOCK_NB) == -1 &&
           errno == EWOULDBLOCK && flock(b, LOCK_EX | LOCK_NB) == 0 && flock(b, LOCK_UN) == 0 &&
           flock(alias, LOCK_EX) == 0;
  close(a);
  pid_t child = ok ? fork() : -1;
  if (child == 0) {
    close(alias);
    close(ready[0]);
    struct sigaction sa = {.sa_handler = flock_alarm};
    struct itimerval timer = {.it_value.tv_usec = 20000};
    int interrupted = sigaction(SIGALRM, &sa, NULL) == 0 && setitimer(ITIMER_REAL, &timer, NULL) == 0 &&
                      flock(b, LOCK_SH) == -1 && errno == EINTR;
    if (!interrupted || write(ready[1], "r", 1) != 1) { _exit(1); }
    if (flock(b, LOCK_SH) != 0 || write(ready[1], "s", 1) != 1) { _exit(1); }
    _exit(flock(b, LOCK_EX) == 0 ? 0 : 1);
  }
  close(ready[1]);
  char byte;
  ok = child > 0 && read(ready[0], &byte, 1) == 1 && byte == 'r' && flock(alias, LOCK_SH) == 0 &&
       read(ready[0], &byte, 1) == 1 && byte == 's';
  if (alias >= 0) { close(alias); }
  int status = 0;
  if (child > 0) { ok = waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0 && ok; }
  ok = ok && flock(b, LOCK_EX | LOCK_NB) == 0;
  close(b);
  close(ready[0]);
  printf("[spore] flock alias, conversion and interrupted wait: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

static int removal_errors(const char *base, int test_symlink) {
  if (mkdir(base, 0700) != 0) { return 0; }
  int dir = open(base, O_RDONLY | O_DIRECTORY);
  if (dir < 0) { return 0; }
  int fd = openat(dir, ".keep", O_CREAT | O_RDWR, 0600);
  int ok = fd >= 0 && write(fd, "X", 1) == 1 && unlinkat(dir, ".keep", AT_REMOVEDIR) < 0 && errno == ENOTDIR &&
           unlinkat(dir, ".keep", 1) < 0 && errno == EINVAL && unlinkat(dir, ".keep/", 0) < 0 && errno == ENOTDIR &&
           unlinkat(dir, ".", AT_REMOVEDIR) < 0 && errno == EINVAL && unlinkat(dir, "..", AT_REMOVEDIR) < 0 &&
           errno == ENOTEMPTY && unlinkat(dir, "", AT_REMOVEDIR) < 0 && errno == ENOENT && unlink(base) < 0 &&
           errno == EISDIR && rmdir(base) < 0 && errno == ENOTEMPTY;
  if (fd >= 0) { close(fd); }
  if (test_symlink) {
    ok = ok && symlinkat(".keep", dir, "link") == 0 && unlinkat(dir, "link", AT_REMOVEDIR) < 0 && errno == ENOTDIR &&
         unlinkat(dir, "link/", 0) < 0 && errno == ENOTDIR && unlinkat(dir, "link", 0) == 0;
  }
  fd = openat(dir, ".keep", O_RDONLY);
  char marker = 0;
  ok = ok && fd >= 0 && read(fd, &marker, 1) == 1 && marker == 'X';
  if (fd >= 0) { close(fd); }
  ok = ok && unlinkat(dir, ".keep", 0) == 0 && rmdir(base) == 0;
  close(dir);
  printf("[spore] removal semantics %s: %s\n", base, ok ? "PASS" : "FAIL");
  return ok;
}

static int rename_entries(const char *base) {
  if (mkdir(base, 0700) != 0) { return 0; }
  int dir = open(base, O_RDONLY | O_DIRECTORY);
  if (dir < 0) { return 0; }
  int old = openat(dir, "old", O_CREAT | O_EXCL | O_RDWR, 0600);
  int target = openat(dir, "target", O_CREAT | O_EXCL | O_RDWR, 0600);
  char byte;
  struct stat st;
  int ok = old >= 0 && target >= 0 && write(old, "A", 1) == 1 && write(target, "B", 1) == 1;
  ok = ok && syscall(SYS_renameat2, dir, "old", dir, "target", 1) == -1 && errno == EEXIST &&
       renameat(dir, "old", dir, "target") == 0 && pread(target, &byte, 1, 0) == 1 && byte == 'B' &&
       fstat(target, &st) == 0 && st.st_nlink == 0;
  int moved = openat(dir, "target", O_RDONLY);
  ok = ok && moved >= 0 && read(moved, &byte, 1) == 1 && byte == 'A' && mkdirat(dir, "tree", 0700) == 0 &&
       mkdirat(dir, "tree/child", 0700) == 0 && renameat(dir, "tree", dir, "tree/child/loop") == -1 &&
       errno == EINVAL && renameat(dir, "target", dir, "tree") == -1 && errno == EISDIR &&
       renameat(dir, "tree", dir, "target") == -1 && errno == ENOTDIR &&
       syscall(SYS_renameat2, dir, "tree", dir, "renamed", 1) == 0;
  if (moved >= 0) { close(moved); }
  if (old >= 0) { close(old); }
  if (target >= 0) { close(target); }
  unlinkat(dir, "renamed/child", AT_REMOVEDIR);
  unlinkat(dir, "renamed", AT_REMOVEDIR);
  unlinkat(dir, "target", 0);
  close(dir);
  rmdir(base);
  printf("[spore] rename replacement and ancestry %s: %s\n", base, ok ? "PASS" : "FAIL");
  return ok;
}

static int open_unlinked_ext2(void) {
  const char *path = "/open-unlinked";
  int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
  if (fd < 0) { return 0; }
  int second = open(path, O_RDONLY);
  char byte = 0;
  struct stat original, replacement;
  int ok = second >= 0 && write(fd, "A", 1) == 1 && pread(second, &byte, 1, 0) == 1 && byte == 'A';
  char *mapping = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
  ok = ok && mapping != MAP_FAILED && unlink(path) == 0 && fstat(fd, &original) == 0 && !original.st_nlink;
  int other = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
  ok = ok && other >= 0 && write(other, "B", 1) == 1 && fstat(other, &replacement) == 0 &&
       replacement.st_ino != original.st_ino && pread(fd, &byte, 1, 0) == 1 && byte == 'A';
  close(fd);
  if (second >= 0) { close(second); }
  if (mapping != MAP_FAILED) {
    char *target = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (target != MAP_FAILED) {
      char *moved = mremap(mapping, 4096, 4096, MREMAP_MAYMOVE | MREMAP_FIXED, target);
      if (moved != MAP_FAILED) {
        mapping = moved;
      } else {
        munmap(target, 4096);
      }
      ok = ok && moved == target;
    } else {
      ok = 0;
    }
    ok = ok && mapping[0] == 'A';
    munmap(mapping, 4096);
  }
  if (other >= 0) { close(other); }
  unlink(path);
  printf("[spore] unlinked ext2 file and mapping: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

int integration_fs_demo(void) {
  int ok = 1;
  errno = 0;
  if (mkdir("/", 0777) == 0 || errno != EEXIST) { ok = 0; }
  if (mkdir("/tmp/spore-demo-d", 0777) != 0) { ok = 0; }
  int fd = open("/tmp/spore-demo-d/a", O_CREAT | O_RDWR | O_TRUNC, 0666);
  if (fd < 0) {
    ok = 0;
  } else {
    const char msg[] = "phase-d";
    const char iov_msg[] = "+iov";
    struct iovec iov[2] = {
      {.iov_base = (void *)0x1, .iov_len = 0},
      {.iov_base = (void *)iov_msg, .iov_len = sizeof(iov_msg) - 1},
    };
    if (write(fd, "", 0) != 0) { ok = 0; }
    if (write(fd, msg, sizeof(msg) - 1) != (ssize_t)(sizeof(msg) - 1)) { ok = 0; }
    if (writev(fd, iov, 2) != (ssize_t)(sizeof(iov_msg) - 1)) { ok = 0; }
    close(fd);
  }
  if (chdir("/tmp/spore-demo-d") != 0) { ok = 0; }
  char cwd[64];
  if (getcwd(cwd, sizeof(cwd)) == NULL || strcmp(cwd, "/tmp/spore-demo-d") != 0) { ok = 0; }
  fd = open("a", O_RDONLY);
  char buf[32] = {0};
  if (fd < 0 || read(fd, buf, sizeof(buf) - 1) != 11 || strcmp(buf, "phase-d+iov") != 0) { ok = 0; }
  if (fd >= 0) { close(fd); }
  if (rename("a", "b") != 0) { ok = 0; }
  int dfd = open(".", O_RDONLY);
  char dents[256];
  errno = 0;
  if (syscall(SYS_getdents64, dfd, dents, 1) != -1 || errno != EINVAL) { ok = 0; }
  long dent_bytes = syscall(SYS_getdents64, dfd, dents, sizeof(dents));
  int saw_b = 0;
  for (long off = 0; off < dent_bytes;) {
    struct linux_dirent64 *d = (struct linux_dirent64 *)(dents + off);
    if (strcmp(d->d_name, "b") == 0 && d->d_type == DT_REG) { saw_b = 1; }
    off += d->d_reclen;
  }
  if (dfd >= 0) { close(dfd); }
  if (!saw_b) { ok = 0; }
  if (!rename_entries("/rename-check") || !rename_entries("/tmp/rename-check") || !open_unlinked_ext2() ||
      !removal_errors("/unlink-test", 1) || !removal_errors("/tmp/unlink-test", 0) || !flock_regression() ||
      !check_xattrs("/tmp/attr", "/tmp/attr2") || !check_xattrs("/attr", "/attr2") ||
      !allocate_and_punch("/tmp/alloc") || !allocate_and_punch("/alloc") || !file_transfers() || !pipe_resizing() ||
      !record_lock_regression() || !inotify_shared_watch() || !integration_notify_suite() || !fd_limit_regression() ||
      !eventfd_counter() || !epoll_watch_lifetime() || !epoll_ready_queue() || !integration_fifo_suite() ||
      !integration_open_suite() || !pathname_page_boundary() || !getdents_proc_batches() || !getdents_fault_resume()) {
    ok = 0;
  }
  if (unlink("b") != 0) { ok = 0; }
  if (chdir("/") != 0) { ok = 0; }
  (void)syscall(35, AT_FDCWD, "/tmp/spore-demo-d", 0x200);
  printf("[spore] v2d fs/cwd demo: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}
