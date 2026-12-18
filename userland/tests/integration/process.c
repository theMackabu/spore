#include "integration.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

constexpr int SYS_SPORE_SNAPSHOT = 0x4000;
constexpr int SYS_SPORE_SPAWN = 0x4001;
constexpr int SYS_SPORE_REAP = 0x4002;
constexpr int SYS_SPORE_SET_BUDGET = 0x4004;
constexpr int SYS_EXIT = 93;
constexpr int SYS_EXIT_GROUP = 94;
constexpr int SYS_FUTEX = 98;
constexpr int SYS_GETTID = 178;
constexpr int FUTEX_WAIT_PRIVATE = 128;
constexpr int FUTEX_WAKE_PRIVATE = 129;

long integration_raw_syscall3(long nr, long a0, long a1, long a2) {
  register long x0 __asm__("x0") = a0;
  register long x1 __asm__("x1") = a1;
  register long x2 __asm__("x2") = a2;
  register long x8 __asm__("x8") = nr;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
  return x0;
}

long integration_raw_syscall4(long nr, long a0, long a1, long a2, long a3) {
  register long x0 __asm__("x0") = a0;
  register long x1 __asm__("x1") = a1;
  register long x2 __asm__("x2") = a2;
  register long x3 __asm__("x3") = a3;
  register long x8 __asm__("x8") = nr;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
  return x0;
}

long integration_raw_syscall5(long nr, long a0, long a1, long a2, long a3, long a4) {
  register long x0 __asm__("x0") = a0;
  register long x1 __asm__("x1") = a1;
  register long x2 __asm__("x2") = a2;
  register long x3 __asm__("x3") = a3;
  register long x4 __asm__("x4") = a4;
  register long x8 __asm__("x8") = nr;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8) : "memory");
  return x0;
}

long integration_raw_syscall6(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  register long x0 __asm__("x0") = a0;
  register long x1 __asm__("x1") = a1;
  register long x2 __asm__("x2") = a2;
  register long x3 __asm__("x3") = a3;
  register long x4 __asm__("x4") = a4;
  register long x5 __asm__("x5") = a5;
  register long x8 __asm__("x8") = nr;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
  return x0;
}

long spore_clone_start(long flags, void *stack_top, int *parent_tid, void *tls, int *child_tid, void (*fn)(void *),
                       void *arg);

__asm__(".text\n"
        ".global spore_clone_start\n"
        "spore_clone_start:\n"
        "    mov x8, #220\n"
        "    svc #0\n"
        "    cbnz x0, 1f\n"
        "    mov x0, x6\n"
        "    blr x5\n"
        "    mov x8, #93\n"
        "    mov x0, #0\n"
        "    svc #0\n"
        "0:  b 0b\n"
        "1:  ret\n");

void integration_exit_group(int code) {
  integration_raw_syscall3(SYS_EXIT_GROUP, code, 0, 0);
  for (;;) {}
}

static void regression_child(uint64_t code) {
  integration_exit_group((int)code);
}

static void compute_child(uint64_t branch) {
  volatile uint64_t acc = branch + 0x1234;
  for (uint64_t i = 0; i < 30000000ull; ++i) {
    acc = (acc * 1103515245ull + 12345ull + branch) & 0xffffffffull;
  }
  printf("[spore] compute domain %lu finished acc=0x%lx\n", (unsigned long)branch, (unsigned long)acc);
  integration_exit_group((int)(10 + branch));
}

static void spinner_child(uint64_t unused) {
  (void)unused;
  volatile uint64_t spin = 0;
  for (;;) {
    ++spin;
  }
}

int integration_snapshot_regression(void) {
  int snap = (int)integration_raw_syscall3(SYS_SPORE_SNAPSHOT, 0, 0, 0);
  if (snap < 0) { return 0; }
  int child = (int)integration_raw_syscall3(SYS_SPORE_SPAWN, snap, (long)regression_child, 7);
  if (child < 0) { return 0; }
  int status = 0;
  int got = (int)integration_raw_syscall3(SYS_SPORE_REAP, child, (long)&status, 0);
  return got == child && ((status >> 8) & 0xff) == 7;
}

int integration_timer_budget_demo(void) {
  int snap = (int)integration_raw_syscall3(SYS_SPORE_SNAPSHOT, 0, 0, 0);
  if (snap < 0) { return 0; }

  int a = (int)integration_raw_syscall3(SYS_SPORE_SPAWN, snap, (long)compute_child, 1);
  int b = (int)integration_raw_syscall3(SYS_SPORE_SPAWN, snap, (long)compute_child, 2);
  if (a < 0 || b < 0) { return 0; }
  int status_a = 0;
  int status_b = 0;
  int got_a = (int)integration_raw_syscall3(SYS_SPORE_REAP, a, (long)&status_a, 0);
  int got_b = (int)integration_raw_syscall3(SYS_SPORE_REAP, b, (long)&status_b, 0);
  int ok_compute = got_a == a && got_b == b && ((status_a >> 8) & 0xff) == 11 && ((status_b >> 8) & 0xff) == 12;
  printf("[spore] timer demo: compute domains %d/%d both finished: %s\n", a, b, ok_compute ? "PASS" : "FAIL");

  int spin = (int)integration_raw_syscall3(SYS_SPORE_SPAWN, snap, (long)spinner_child, 0);
  if (spin < 0) { return 0; }
  integration_raw_syscall3(SYS_SPORE_SET_BUDGET, spin, 5, 0);
  int spin_status = 0;
  int got_spin = (int)integration_raw_syscall3(SYS_SPORE_REAP, spin, (long)&spin_status, 0);
  int ok_budget = got_spin == spin && ((spin_status >> 8) & 0xff) == 137;
  printf("[spore] timer demo: runaway domain %d budget kill: %s\n", spin, ok_budget ? "PASS" : "FAIL");
  return ok_compute && ok_budget;
}

static int exec_unlinked_alias(void) {
  pid_t child = fork();
  if (child == 0) {
    char alias[64], procfd[32];
    snprintf(alias, sizeof(alias), "/exec-alias-%d", getpid());
    if (symlink("/bin/exec_child", alias) < 0) {
      perror("symlink exec alias");
      _exit(98);
    }
    int fd = open(alias, O_PATH | O_CLOEXEC);
    if (fd < 0) {
      perror("open exec alias");
      unlink(alias);
      _exit(98);
    }
    if (unlink(alias) < 0) {
      perror("unlink exec alias");
      _exit(98);
    }
    snprintf(procfd, sizeof(procfd), "/proc/self/fd/%d", fd);
    execl(procfd, "exec_child", "ok", (char *)NULL);
    perror("exec procfd");
    _exit(99);
  }
  int status;
  return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 42;
}

static int cpu_affinity(void) {
  cpu_set_t saved, one, check;
  if (sched_getaffinity(0, sizeof(saved), &saved)) { return 0; }
  CPU_ZERO(&one);
  if (sched_setaffinity(0, sizeof(one), &one) != -1 || errno != EINVAL) { return 0; }
  unsigned int current;
  if (syscall(SYS_getcpu, &current, NULL, NULL)) { return 0; }
  int cpu = current;
  for (int i = 0; i < 64; ++i) {
    if (i != (int)current && CPU_ISSET(i, &saved)) {
      cpu = i;
      break;
    }
  }
  CPU_SET(cpu, &one);
  if (sched_setaffinity(0, sizeof(one), &one)) { return 0; }
  int ok = !syscall(SYS_getcpu, &current, NULL, NULL) && (int)current == cpu;
  alignas(32) volatile uint32_t area[8] = {0};
  ok = ok && !syscall(SYS_rseq, area, sizeof(area), 0, 123u) && area[0] == current && area[1] == current &&
       syscall(SYS_rseq, area, sizeof(area), 0, 123u) == -1 && errno == EBUSY;
  pid_t child = fork();
  if (!child) {
    _exit(syscall(SYS_rseq, area, sizeof(area), 1, 123u) || area[1] != UINT32_MAX ||
          sched_getaffinity(0, sizeof(check), &check) || CPU_COUNT(&check) != 1 || !CPU_ISSET(cpu, &check));
  }
  int status;
  ok = ok && child > 0 && waitpid(child, &status, 0) == child && !status;
  if (syscall(SYS_rseq, area, sizeof(area), 1, 123u) || area[1] != UINT32_MAX) { ok = 0; }
  return !sched_setaffinity(0, sizeof(saved), &saved) && ok;
}

static int nice_levels(void) {
  pid_t child = fork();
  if (!child) {
    if (setpriority(PRIO_PROCESS, 0, 5) || getpriority(PRIO_PROCESS, 0) != 5 ||
        syscall(SYS_getpriority, PRIO_PROCESS, getpid()) != 15 || setuid(1000)) {
      _exit(1);
    }
    if (setpriority(PRIO_PROCESS, 0, -1) != -1 || errno != EACCES) { _exit(2); }
    pid_t grandchild = fork();
    if (!grandchild) { _exit(getpriority(PRIO_PROCESS, 0) != 5); }
    int status;
    _exit(grandchild < 0 || waitpid(grandchild, &status, 0) != grandchild || status);
  }
  int status;
  return child > 0 && waitpid(child, &status, 0) == child && !status;
}

static int scheduling_queries(void) {
  struct sched_param param = {.sched_priority = 12};
  if (syscall(SYS_personality, 0xffffffffUL) != 0 || syscall(SYS_personality, 0x40000) != 0 ||
      syscall(SYS_personality, 0xffffffffUL) != 0x40000 || syscall(SYS_personality, 0) != 0x40000) {
    return 0;
  }
  return nice_levels() && cpu_affinity() && sched_getscheduler(0) == SCHED_OTHER && !sched_getparam(getpid(), &param) &&
         !param.sched_priority && sched_getscheduler(-1) == -1 && errno == EINVAL;
}

static int clone3_pidfd(void) {
  int pidfd = -1, reported = 0;
  struct {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup;
    uint64_t extra;
  } args = {.flags = 0x1000 | CLONE_PARENT_SETTID,
            .pidfd = (uintptr_t)&pidfd,
            .parent_tid = (uintptr_t)&reported,
            .exit_signal = SIGCHLD,
            .extra = 1};
  if (syscall(SYS_clone3, &args, 63) != -1 || errno != EINVAL || syscall(SYS_clone3, &args, sizeof(args)) != -1 ||
      errno != E2BIG) {
    return 0;
  }
  args.extra = 0;
  pid_t child = syscall(SYS_clone3, &args, sizeof(args));
  if (!child) { _exit(pidfd == -1 && !reported ? 47 : 1); }
  if (child < 0) { return 0; }
  siginfo_t info;
  int ok = reported == child && pidfd >= 0 && fcntl(pidfd, F_GETFD) == FD_CLOEXEC &&
           !syscall(SYS_waitid, 3, pidfd, &info, WEXITED, NULL) && info.si_pid == child && info.si_status == 47;
  if (!ok) { waitpid(child, NULL, 0); }
  if (pidfd >= 0) { close(pidfd); }
  return ok;
}

static int trace_child(void) {
  pid_t pid = fork();
  if (pid < 0) { return 0; }
  if (!pid) {
    if (ptrace(PTRACE_TRACEME, 0, NULL, NULL) || raise(SIGSTOP)) { _exit(1); }
    _exit(42);
  }
  int status;
  struct rusage usage;
  memset(&usage, 0xff, sizeof(usage));
  if (wait4(pid, &status, 0, &usage) != pid || !WIFSTOPPED(status) || WSTOPSIG(status) != SIGSTOP) { return 0; }
  int ok = usage.ru_stime.tv_sec >= 0 && usage.ru_stime.tv_usec >= 0 && usage.ru_stime.tv_usec < 1000000 &&
           usage.ru_utime.tv_sec >= 0 && usage.ru_maxrss > 0 && ptrace(PTRACE_ATTACH, pid, NULL, NULL) < 0 &&
           ptrace(PTRACE_DETACH, pid, NULL, NULL) == 0;
  if (!ok) { kill(pid, SIGKILL); }
  return waitpid(pid, &status, 0) == pid && ok && WIFEXITED(status) && WEXITSTATUS(status) == 42;
}

static int trace_creation(int event) {
  pid_t pid = fork();
  if (pid < 0) { return 0; }
  if (pid == 0) {
    if (ptrace(PTRACE_TRACEME, 0, NULL, NULL) || raise(SIGSTOP)) { _exit(1); }
    pid_t child = event == PTRACE_EVENT_VFORK ? vfork() : fork();
    if (child == 0) { _exit(7); }
    int status;
    _exit(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 7 ? 0 : 2);
  }
  int status;
  unsigned long child = 0;
  if (waitpid(pid, &status, 0) != pid || !WIFSTOPPED(status) ||
      ptrace(PTRACE_SETOPTIONS, pid, NULL, PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK) ||
      ptrace(PTRACE_CONT, pid, NULL, NULL) || waitpid(pid, &status, 0) != pid || !WIFSTOPPED(status) ||
      WSTOPSIG(status) != SIGTRAP || (status >> 16) != event || ptrace(PTRACE_GETEVENTMSG, pid, NULL, &child) ||
      !child || child == (unsigned long)pid || ptrace(PTRACE_CONT, pid, NULL, NULL) ||
      waitpid(child, &status, 0) != (pid_t)child || !WIFSTOPPED(status) || WSTOPSIG(status) != SIGSTOP ||
      ptrace(PTRACE_CONT, child, NULL, NULL)) {
    if (child) { kill(child, SIGKILL); }
    kill(pid, SIGKILL);
    return 0;
  }
  // Wait for the real parent first. It must be able to reap its child even
  // before the tracer consumes the separate notification.
  return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status) &&
         waitpid(child, &status, 0) == (pid_t)child && WIFEXITED(status) && WEXITSTATUS(status) == 7;
}

int integration_exec_demo(void) {
  pid_t pid = fork();
  if (pid < 0) { return 0; }
  if (pid == 0) {
    char *const argv[] = {"/bin/exec_child", "ok", NULL};
    char *const envp[] = {NULL};
    execve("/bin/exec_child", argv, envp);
    integration_exit_group(99);
  }
  int status = 0;
  pid_t got = waitpid(pid, &status, 0);
  int ok = got == pid && WIFEXITED(status) && WEXITSTATUS(status) == 42 && exec_unlinked_alias() &&
           scheduling_queries() && clone3_pidfd() && trace_child() && trace_creation(PTRACE_EVENT_FORK) &&
           trace_creation(PTRACE_EVENT_VFORK);
  printf("[spore] execve demo: child exit 42: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

static int exec_child_status(const char *arg, int expected) {
  pid_t pid = fork();
  if (pid < 0) { return 0; }
  if (pid == 0) {
    char *const argv[] = {"/bin/exec_child", (char *)arg, NULL};
    char *const envp[] = {NULL};
    execve("/bin/exec_child", argv, envp);
    integration_exit_group(99);
  }
  int status = 0;
  return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == expected;
}

static int exec_cmdline(void) {
  pid_t child = fork();
  if (child == 0) {
    execl("/bin/exec_child", "child", "check-cmdline", "two words", "", "-c1-160", (char *)NULL);
    _exit(99);
  }
  int status;
  return child > 0 && waitpid(child, &status, 0) == child && status == 0;
}

int integration_exec_private_data(void) {
  int ok = exec_cmdline() && exec_child_status("poison-data", 0) && exec_child_status("check-data", 0);
  printf("[spore] exec private data COW: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

static void *check_proc_thread(void *fd_out) {
  int tid = (int)syscall(SYS_GETTID);
  int pid = getpid();
  char expected[64], target[64];
  int len = snprintf(expected, sizeof(expected), "%d/task/%d", pid, tid);
  int ok =
    tid != pid && readlink("/proc/thread-self", target, sizeof(target)) == len && memcmp(target, expected, len) == 0;
  if (syscall(SYS_pidfd_open, tid, 0) != -1 || errno != ENOENT) { return NULL; }
  int thread_fd = syscall(SYS_pidfd_open, tid, O_EXCL); // PIDFD_THREAD
  if (thread_fd < 0) { return NULL; }
  *(int *)fd_out = thread_fd;
  char comm[16] = {0};
  ok = ok && !prctl(PR_SET_NAME, "worker") && !prctl(PR_GET_NAME, comm) && !strcmp(comm, "worker");
  int fd = open("/proc/thread-self/comm", O_RDONLY);
  ok = ok && fd >= 0 && read(fd, comm, sizeof(comm)) == 7 && !memcmp(comm, "worker\n", 7);
  if (fd >= 0) { close(fd); }
  DIR *tasks = opendir("/proc/self/task");
  int seen = 0;
  if (tasks == NULL) { return NULL; }
  for (struct dirent *entry; (entry = readdir(tasks)) != NULL;) {
    int id = atoi(entry->d_name);
    if (id != tid && id != pid) { continue; }
    struct stat st;
    ok = ok && fstatat(dirfd(tasks), entry->d_name, &st, 0) == 0 && entry->d_ino == st.st_ino && S_ISDIR(st.st_mode);
    seen |= id == tid ? 1 : 2;
  }
  closedir(tasks);
  FILE *f = fopen("/proc/thread-self/status", "r");
  if (f == NULL) { return NULL; }
  char line[256];
  int reported_tid = -1, tgid = -1, threads = -1;
  while (fgets(line, sizeof(line), f)) {
    sscanf(line, "Pid: %d", &reported_tid);
    sscanf(line, "Tgid: %d", &tgid);
    sscanf(line, "Threads: %d", &threads);
  }
  fclose(f);
  return ok && seen == 3 && reported_tid == tid && tgid == pid && threads >= 2 ? (void *)1 : NULL;
}

int integration_proc_self_links(void) {
  char before[16], after[16];
  if (prctl(PR_GET_NAME, before)) { return 0; }
  pthread_t worker;
  void *result = NULL;
  int thread_fd = -1;
  if (pthread_create(&worker, NULL, check_proc_thread, &thread_fd) != 0 || pthread_join(worker, &result) != 0 ||
      !result) {
    return 0;
  }
  struct pollfd p = {.fd = thread_fd, .events = POLLIN};
  int ready = poll(&p, 1, 1000);
  close(thread_fd);
  if (ready != 1 || !(p.revents & POLLIN)) { return 0; }
  if (prctl(PR_GET_NAME, after) || strcmp(before, after)) { return 0; }
  char exe[128];
  char cwd[128];
  ssize_t exe_len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  ssize_t cwd_len = readlink("/proc/self/cwd", cwd, sizeof(cwd) - 1);
  if (exe_len >= 0) { exe[exe_len] = '\0'; }
  if (cwd_len >= 0) { cwd[cwd_len] = '\0'; }
  int fd = open("/proc/self/exe", O_RDONLY);
  char magic[4];
  int elf = fd >= 0 && read(fd, magic, sizeof(magic)) == sizeof(magic) && !memcmp(magic, "\177ELF", 4);
  if (fd >= 0) { close(fd); }
  int ok = elf && exe_len > 0 && cwd_len > 0 && strcmp(exe, "/sbin/init") == 0 && cwd[0] == '/';
  printf("[spore] proc self links: %s exe=%s cwd=%s errno=%d\n", ok ? "PASS" : "FAIL", exe_len >= 0 ? exe : "-",
         cwd_len >= 0 ? cwd : "-", errno);
  return ok;
}

int integration_stdin_demo(void) {
  pid_t pid = fork();
  if (pid < 0) { return 0; }
  if (pid == 0) {
    char c = 0;
    printf("[spore] stdin demo: child blocking on read(0)\n");
    ssize_t n = read(0, &c, 1);
    int pending;
    if (n == 1 && c == 'z' && ioctl(0, FIONREAD, &pending) == 0 && pending == 1 && tcflush(0, TCIFLUSH) == 0 &&
        ioctl(0, FIONREAD, &pending) == 0 && pending == 0) {
      printf("[spore] stdin demo: read 'z'\n");
      integration_exit_group(0);
    }
    integration_exit_group(4);
  }

  int status = 0;
  pid_t waited = 0;
  for (int i = 0; i < 100 && waited == 0; ++i) {
    waited = waitpid(pid, &status, WNOHANG);
    if (waited == 0) { usleep(10000); }
  }
  if (waited == 0) {
    kill(pid, SIGKILL);
    waited = waitpid(pid, &status, 0);
  }
  int ok = waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
  printf("[spore] stdin demo: blocking read resume: %s\n", ok ? "PASS" : "SKIP");
  return ok;
}

static volatile int thread_slots[2];
static int thread_demo_pid;
static int thread_demo_tid;

static unsigned char thread_stack_a[16384] __attribute__((aligned(16)));
static unsigned char thread_stack_b[16384] __attribute__((aligned(16)));
static unsigned char futex_stack_a[16384] __attribute__((aligned(16)));
static unsigned char futex_stack_b[16384] __attribute__((aligned(16)));

static void phase_a_thread_entry(void *arg) {
  long slot = (long)arg;
  int pid = getpid();
  int tid = (int)syscall(SYS_GETTID);
  if (slot >= 0 && slot < 2 && pid == thread_demo_pid && tid != thread_demo_tid) { thread_slots[slot] = tid; }
  printf("[spore] v3a thread %ld: domain=%d tid=%d\n", slot, pid, tid);
  integration_raw_syscall3(SYS_EXIT, 0, 0, 0);
  for (;;) {}
}

int integration_thread_demo(void) {
  thread_slots[0] = 0;
  thread_slots[1] = 0;
  thread_demo_pid = getpid();
  thread_demo_tid = (int)syscall(SYS_GETTID);
  long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM;
  long a = spore_clone_start(flags, thread_stack_a + sizeof(thread_stack_a), NULL, NULL, NULL, phase_a_thread_entry,
                             (void *)0);
  long b = spore_clone_start(flags, thread_stack_b + sizeof(thread_stack_b), NULL, NULL, NULL, phase_a_thread_entry,
                             (void *)1);
  if (a < 0 || b < 0) {
    printf("[spore] v3a raw clone threads: FAIL clone=%ld/%ld\n", a, b);
    return 0;
  }
  for (int i = 0; i < 100000 && (thread_slots[0] == 0 || thread_slots[1] == 0); ++i) {
    sched_yield();
  }
  int ok = thread_slots[0] != 0 && thread_slots[1] != 0 && thread_slots[0] != thread_slots[1];
  printf("[spore] v3a raw clone threads: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

static volatile int futex_word;
static volatile int futex_started[2];
static volatile int futex_finished[2];
static const struct timespec futex_wake_timeout = {.tv_sec = 1, .tv_nsec = 0};

static void phase_b_futex_entry(void *arg) {
  long slot = (long)arg;
  if (slot >= 0 && slot < 2) { futex_started[slot] = 1; }
  long rc = integration_raw_syscall4(SYS_FUTEX, (long)&futex_word, FUTEX_WAIT_PRIVATE, 0, (long)&futex_wake_timeout);
  if ((rc == 0 || rc == -11) && slot >= 0 && slot < 2) { futex_finished[slot] = 1; }
  printf("[spore] v3b futex thread %ld resumed rc=%ld\n", slot, rc);
  integration_raw_syscall3(SYS_EXIT, 0, 0, 0);
  for (;;) {}
}

static int requeue_source, requeue_destination;
constexpr int FUTEX_REQUEUE_PRIVATE = 131;
constexpr int FUTEX_WAIT_BITSET_PRIVATE = 137;
constexpr int FUTEX_WAKE_BITSET_PRIVATE = 138;
constexpr int FUTEX_CLOCK_REALTIME = 256;

static void *bitset_waiter(void *arg) {
  struct timespec deadline;
  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec++;
  long rc = integration_raw_syscall6(SYS_FUTEX, (long)&requeue_source, FUTEX_WAIT_BITSET_PRIVATE | FUTEX_CLOCK_REALTIME,
                                     0, (long)&deadline, 0, 1);
  return (void *)rc;
}

static bool futex_requeue_regression(void) {
  pthread_t thread;
  if (pthread_create(&thread, NULL, bitset_waiter, NULL) != 0) { return false; }
  long moved = 0;
  for (int i = 0; i < 10000 && !moved; ++i) {
    moved = integration_raw_syscall6(SYS_FUTEX, (long)&requeue_source, FUTEX_REQUEUE_PRIVATE, 0, 1,
                                     (long)&requeue_destination, 0);
    if (!moved) { sched_yield(); }
  }
  long missed = integration_raw_syscall6(SYS_FUTEX, (long)&requeue_destination, FUTEX_WAKE_BITSET_PRIVATE, 1, 0, 0, 2);
  long woke = integration_raw_syscall6(SYS_FUTEX, (long)&requeue_destination, FUTEX_WAKE_BITSET_PRIVATE, 1, 0, 0, 1);
  void *result;
  return pthread_join(thread, &result) == 0 && result == NULL && moved == 1 && missed == 0 && woke == 1;
}

static void *wake_second(void *word) {
  for (int i = 0; i < 100; ++i) {
    if (syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0) == 1) { return NULL; }
    usleep(1000);
  }
  return word;
}

static bool vector_wait(void) {
  uint32_t words[] = {0, 1};
  struct {
    uint64_t value, addr;
    uint32_t flags, reserved;
  } vec[] = {{0, (uintptr_t)&words[0], 130, 0}, {0, (uintptr_t)&words[1], 130, 0}};
  struct timespec ts = {0};
  if (syscall(SYS_futex_waitv, vec, 2, 0, &ts, CLOCK_MONOTONIC) != -1 || errno != EAGAIN) { return false; }
  vec[1].value = 1;
  if (syscall(SYS_futex_waitv, vec, 2, 0, &ts, CLOCK_MONOTONIC) != -1 || errno != ETIMEDOUT) { return false; }
  pthread_t t;
  if (pthread_create(&t, NULL, wake_second, &words[1])) { return false; }
  clock_gettime(CLOCK_MONOTONIC, &ts);
  ts.tv_sec += 1;
  int rc = syscall(SYS_futex_waitv, vec, 2, 0, &ts, CLOCK_MONOTONIC);
  void *result;
  return !pthread_join(t, &result) && !result && rc == 1 &&
         syscall(SYS_futex, &words[0], FUTEX_WAKE_PRIVATE, 1, 0, 0, 0) == 0;
}

int integration_futex_demo(void) {
  futex_word = 0;
  futex_started[0] = futex_started[1] = 0;
  futex_finished[0] = futex_finished[1] = 0;
  long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM;
  long a =
    spore_clone_start(flags, futex_stack_a + sizeof(futex_stack_a), NULL, NULL, NULL, phase_b_futex_entry, (void *)0);
  long b =
    spore_clone_start(flags, futex_stack_b + sizeof(futex_stack_b), NULL, NULL, NULL, phase_b_futex_entry, (void *)1);
  if (a < 0 || b < 0) {
    printf("[spore] v3b futex wait/wake: FAIL clone=%ld/%ld\n", a, b);
    return 0;
  }
  for (int i = 0; i < 100000 && (futex_started[0] == 0 || futex_started[1] == 0); ++i) {
    sched_yield();
  }
  futex_word = 1;
  long woke = integration_raw_syscall4(SYS_FUTEX, (long)&futex_word, FUTEX_WAKE_PRIVATE, 2, 0);
  for (int i = 0; i < 100000 && (futex_finished[0] == 0 || futex_finished[1] == 0); ++i) {
    sched_yield();
  }
  int ok = futex_finished[0] != 0 && futex_finished[1] != 0 && woke >= 0;
  struct timespec invalid_timeout = {.tv_sec = 0, .tv_nsec = 1000000000};
  struct timespec zero_timeout = {0};
  struct timespec timeout = {.tv_sec = 0, .tv_nsec = 20000000};
  futex_word = 1;
  long eagain = integration_raw_syscall4(SYS_FUTEX, (long)&futex_word, FUTEX_WAIT_PRIVATE, 0, (long)&timeout);
  futex_word = 0;
  long einval = integration_raw_syscall4(SYS_FUTEX, (long)&futex_word, FUTEX_WAIT_PRIVATE, 0, (long)&invalid_timeout);
  long efault = integration_raw_syscall4(SYS_FUTEX, (long)&futex_word, FUTEX_WAIT_PRIVATE, 0, 1);
  long immediate = integration_raw_syscall4(SYS_FUTEX, (long)&futex_word, FUTEX_WAIT_PRIVATE, 0, (long)&zero_timeout);
  uint64_t start = integration_usec_now();
  long timedout = integration_raw_syscall4(SYS_FUTEX, (long)&futex_word, FUTEX_WAIT_PRIVATE, 0, (long)&timeout);
  uint64_t elapsed = integration_usec_now() - start;
  int timeout_ok = eagain == -EAGAIN && einval == -EINVAL && efault == -EFAULT && immediate == -ETIMEDOUT &&
                   timedout == -ETIMEDOUT && elapsed >= 20000;
  ok = ok && timeout_ok && futex_requeue_regression() && vector_wait();
  printf("[spore] v3b futex timed wait: %s (rc=%ld elapsed=%luus)\n", timeout_ok ? "PASS" : "FAIL", timedout,
         (unsigned long)elapsed);
  printf("[spore] v3b futex wait/wake: %s (woke=%ld)\n", ok ? "PASS" : "FAIL", woke);
  return ok;
}

int integration_pty_demo(void) {
  enum { PTY_BYTES = 8192 };
  static char initial[PTY_BYTES];
  static char extra[PTY_BYTES / 2];
  static char received[PTY_BYTES];
  for (size_t i = 0; i < sizeof(initial); ++i) {
    initial[i] = (char)(i * 17u + 3u);
  }
  for (size_t i = 0; i < sizeof(extra); ++i) {
    extra[i] = (char)(i * 29u + 7u);
  }

  int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  int ok = master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0;
  struct pollfd unwired = {.fd = master, .events = POLLIN};
  ok = ok && poll(&unwired, 1, 0) == 0 && read(master, received, 1) == -1 && errno == EAGAIN;
  char *path = ok ? ptsname(master) : NULL;
  int slave = path != NULL ? open(path, O_RDWR | O_NOCTTY | O_NONBLOCK) : -1;
  ok = ok && slave >= 0;
  if (ok) {
    ok = write(master, initial, sizeof(initial)) == (ssize_t)sizeof(initial);
    errno = 0;
    ok = ok && write(master, "x", 1) == -1 && errno == EAGAIN;
    ok = ok && read(slave, received, sizeof(extra)) == (ssize_t)sizeof(extra);
    ok = ok && memcmp(received, initial, sizeof(extra)) == 0;
    ok = ok && write(master, extra, sizeof(extra)) == (ssize_t)sizeof(extra);
    ok = ok && read(slave, received, sizeof(received)) == (ssize_t)sizeof(received);
    ok = ok && memcmp(received, initial + sizeof(extra), sizeof(extra)) == 0 &&
         memcmp(received + sizeof(extra), extra, sizeof(extra)) == 0;
    ok = ok && write(slave, "\n", 1) == 1;
    char crlf[2] = {0};
    ok = ok && read(master, crlf, sizeof(crlf)) == (ssize_t)sizeof(crlf) && crlf[0] == '\r' && crlf[1] == '\n';
    char byte;
    ok = ok && write(master, "i", 1) == 1 && write(slave, "o", 1) == 1 && tcflush(slave, TCIFLUSH) == 0 &&
         read(slave, &byte, 1) == -1 && errno == EAGAIN && read(master, &byte, 1) == 1 && byte == 'o';
  }
  if (slave >= 0) { close(slave); }
  if (master >= 0) { close(master); }

  int reopened = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  ok = ok && reopened >= 0;
  if (reopened >= 0) { close(reopened); }
  printf("[spore] pty wrap/crlf/backpressure/reopen: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

static pthread_mutex_t pthread_demo_lock = PTHREAD_MUTEX_INITIALIZER;
static int pthread_demo_counter;

static void *phase_c_pthread_worker(void *arg) {
  long slot = (long)arg;
  int policy = -1;
  struct sched_param param = {.sched_priority = -1};
  if (pthread_getschedparam(pthread_self(), &policy, &param) || policy != SCHED_OTHER || param.sched_priority != 0) {
    return NULL;
  }
  for (int i = 0; i < 1000; ++i) {
    pthread_mutex_lock(&pthread_demo_lock);
    ++pthread_demo_counter;
    pthread_mutex_unlock(&pthread_demo_lock);
  }
  return (void *)(slot + 0x100);
}

int integration_pthread_demo(void) {
  constexpr int THREADS = 8;
  pthread_t threads[THREADS];
  pthread_demo_counter = 0;
  for (long i = 0; i < THREADS; ++i) {
    if (pthread_create(&threads[i], NULL, phase_c_pthread_worker, (void *)i) != 0) {
      printf("[spore] v3c pthread create/join: FAIL create %ld\n", i);
      return 0;
    }
  }
  int ok = 1;
  for (long i = 0; i < THREADS; ++i) {
    void *ret = NULL;
    if (pthread_join(threads[i], &ret) != 0 || ret != (void *)(i + 0x100)) { ok = 0; }
  }
  ok = ok && pthread_demo_counter == THREADS * 1000;
  printf("[spore] v3c pthread create/join: %s counter=%d\n", ok ? "PASS" : "FAIL", pthread_demo_counter);
  return ok;
}

static int fork_latency_profile(void) {
  constexpr int SAMPLES = 4;
  uint64_t start = integration_usec_now();
  for (int i = 0; i < SAMPLES; ++i) {
    pid_t pid = fork();
    if (pid == 0) { integration_exit_group(0); }
    int status = 0;
    waitpid(pid, &status, 0);
  }
  uint64_t fork_us = (integration_usec_now() - start) / SAMPLES;

  int snap = (int)integration_raw_syscall3(SYS_SPORE_SNAPSHOT, 0, 0, 0);
  start = integration_usec_now();
  for (int i = 0; i < SAMPLES; ++i) {
    int child = (int)integration_raw_syscall3(SYS_SPORE_SPAWN, snap, (long)regression_child, 0);
    int status = 0;
    integration_raw_syscall3(SYS_SPORE_REAP, child, (long)&status, 0);
  }
  uint64_t spawn_us = (integration_usec_now() - start) / SAMPLES;
  printf("[spore] fork latency profile: fork+wait=%uus snapshot-spawn+reap=%uus samples=%d\n", (unsigned)fork_us,
         (unsigned)spawn_us, SAMPLES);
  return 1;
}

static int fork_pressure_regression(void) {
  constexpr int CHILDREN = 32;
  pid_t pids[CHILDREN];
  int ok = 1;
  int spawned = 0;
  for (int i = 0; i < CHILDREN; ++i) {
    pid_t pid = fork();
    if (pid == 0) { integration_exit_group(0); }
    if (pid < 0) {
      ok = 0;
      break;
    }
    pids[spawned++] = pid;
  }
  for (int i = 0; i < spawned; ++i) {
    int status = 0;
    pid_t got = waitpid(pids[i], &status, 0);
    if (got != pids[i] || !WIFEXITED(status) || WEXITSTATUS(status) != 0) { ok = 0; }
  }
  printf("[spore] fork pressure: %s children=%d/%d\n", ok ? "PASS" : "FAIL", spawned, CHILDREN);
  return ok;
}

struct waited_child {
  pid_t pid, result;
  int status;
  struct rusage usage;
};

static void *wait_for_child(void *arg) {
  struct waited_child *child = arg;
  child->result = wait4(child->pid, &child->status, 0, &child->usage);
  return NULL;
}

static int64_t usage_usec(struct timeval t) {
  return (int64_t)t.tv_sec * 1000000 + t.tv_usec;
}

static int child_usage_regression(void) {
  struct rusage before, after;
  struct tms clocks;
  if (getrusage(RUSAGE_CHILDREN, &before)) { return 0; }
  pid_t pid = fork();
  if (pid == 0) {
    struct timespec cpu;
    usleep(30000);
    uint64_t deadline = integration_usec_now() + 2000000;
    do {
      for (volatile unsigned i = 0; i < 10000; ++i) {}
      if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu) || integration_usec_now() >= deadline) { _exit(1); }
    } while (cpu.tv_sec == 0 && cpu.tv_nsec < 20000000);
    _exit(17);
  }
  if (pid < 0) { return 0; }
  struct waited_child child = {.pid = pid};
  pthread_t waiter;
  if (pthread_create(&waiter, NULL, wait_for_child, &child)) {
    waitpid(pid, NULL, 0);
    return 0;
  }
  pthread_join(waiter, NULL);
  int64_t used = usage_usec(child.usage.ru_utime);
  int ok = child.result == pid && WIFEXITED(child.status) && WEXITSTATUS(child.status) == 17 && used > 0 &&
           used + usage_usec(child.usage.ru_stime) >= 20000 && child.usage.ru_maxrss > 0 &&
           getrusage(RUSAGE_CHILDREN, &after) == 0 &&
           usage_usec(after.ru_utime) - usage_usec(before.ru_utime) == used && times(&clocks) >= 0 &&
           clocks.tms_cutime == usage_usec(after.ru_utime) / 10000;
  if (!ok) {
    printf("[spore] child wait=%d status=%d user=%ld system=%ld rss=%ld\n", child.result, child.status, (long)used,
           (long)usage_usec(child.usage.ru_stime), child.usage.ru_maxrss);
  }
  printf("[spore] child resource usage: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

int integration_fork_suite(void) {
  return fork_latency_profile() && fork_pressure_regression() && child_usage_regression();
}

static void *spin_count(void *addr) {
  volatile unsigned *value = addr;
  for (;;)
    ++*value;
}

static int stopped_child(pid_t pid, int sig, volatile unsigned *counter) {
  siginfo_t si = {0};
  int status = 0;
  if (kill(pid, sig)) return 0;
  for (int i = 0; i < 50 && !si.si_pid; i++) {
    if (waitid(P_PID, pid, &si, WSTOPPED | WNOWAIT | WNOHANG)) return 0;
    if (!si.si_pid) usleep(10000);
  }
  if (si.si_pid != pid || si.si_code != CLD_STOPPED || si.si_status != sig) return 0;
  char path[64], state[2048];
  snprintf(path, sizeof(path), "/proc/%d/status", pid);
  int fd = open(path, O_RDONLY);
  ssize_t n = read(fd, state, sizeof(state) - 1);
  close(fd);
  if (n <= 0) return 0;
  state[n] = 0;
  if (!strstr(state, "State:\tT (stopped)")) return 0;
  unsigned frozen = counter[0], other = counter[1];
  usleep(50000);
  if (counter[0] != frozen || counter[1] != other || kill(pid, sig) ||
      waitpid(pid, &status, WUNTRACED | WNOHANG) != pid || !WIFSTOPPED(status) || WSTOPSIG(status) != sig ||
      waitpid(pid, &status, WUNTRACED | WNOHANG) != 0)
    return 0;
  if (kill(pid, SIGCONT) || waitid(P_PID, pid, &si, WCONTINUED | WNOWAIT | WNOHANG) || si.si_pid != pid ||
      si.si_code != CLD_CONTINUED || si.si_status != SIGCONT || waitpid(pid, &status, WCONTINUED | WNOHANG) != pid ||
      !WIFCONTINUED(status))
    return 0;
  for (int i = 0; i < 50 && (counter[0] == frozen || counter[1] == other); i++)
    usleep(10000);
  return counter[0] != frozen && counter[1] != other;
}

static int blocking_stop(void) {
  pid_t child = fork();
  if (!child) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCONT);
    sigaddset(&mask, SIGSTOP);
    if (sigprocmask(SIG_BLOCK, &mask, NULL)) _exit(1);
    usleep(30000);
    if (raise(SIGSTOP)) _exit(2);
    sigset_t pending;
    _exit(sigpending(&pending) || !sigismember(&pending, SIGCONT));
  }
  if (child < 0) return 0;
  siginfo_t info = {0};
  int ok = !waitid(P_PID, child, &info, WSTOPPED) && info.si_pid == child && info.si_code == CLD_STOPPED &&
           info.si_status == SIGSTOP;
  int status;
  if (kill(child, ok ? SIGCONT : SIGKILL)) ok = 0;
  return waitpid(child, &status, 0) == child && !status && ok;
}

static bool child_status_has(pid_t child, const char *state, const char *mask) {
  char path[64], text[2048];
  snprintf(path, sizeof(path), "/proc/%d/status", child);
  int fd = open(path, O_RDONLY);
  if (fd < 0) return false;
  ssize_t n = read(fd, text, sizeof(text) - 1);
  close(fd);
  if (n <= 0) return false;
  text[n] = 0;
  return strstr(text, state) && (!mask || strstr(text, mask));
}

static int stopped_termination(int sig, bool sleeping) {
  int gate[2];
  if (pipe(gate)) return 0;
  pid_t child = fork();
  if (!child) {
    close(gate[1]);
    signal(SIGTERM, SIG_DFL);
    if (sleeping) {
      char ch;
      read(gate[0], &ch, 1);
    } else syscall(SYS_kill, getpid(), SIGSTOP);
    _exit(77);
  }
  close(gate[0]);
  if (child < 0) {
    close(gate[1]);
    return 0;
  }
  bool ready = !sleeping;
  if (sleeping) {
    for (int i = 0; i < 50 && !ready; i++) {
      ready = child_status_has(child, "State:\tS (sleeping)", NULL);
      if (!ready) usleep(10000);
    }
    kill(child, SIGSTOP);
  }
  int status;
  siginfo_t si = {0};
  int ok = waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP;
  if (ok && sig == SIGTERM) {
    int rc = sleeping ? syscall(SYS_tgkill, child, child, SIGTERM) : kill(child, SIGTERM);
    ok = !rc && !waitid(P_PID, child, &si, WEXITED | WNOHANG | WNOWAIT) && !si.si_pid;
    const char *mask = sleeping ? "SigPnd:\t0000000000004000" : "ShdPnd:\t0000000000004000";
    ok = ok && ready && child_status_has(child, "State:\tT (stopped)", mask) && !kill(child, SIGCONT) &&
         !waitid(P_PID, child, &si, WCONTINUED | WNOHANG) && si.si_pid == child && si.si_code == CLD_CONTINUED &&
         si.si_status == SIGCONT;
  } else if (ok) ok = !kill(child, SIGKILL);
  pid_t got = 0;
  for (int i = 0; i < 50 && ok && !got; ++i) {
    got = waitpid(child, &status, WNOHANG);
    if (!got) usleep(10000);
  }
  if (!got) {
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
  }
  close(gate[1]);
  return ok && got == child && WIFSIGNALED(status) && WTERMSIG(status) == sig;
}

static volatile sig_atomic_t resumed_value;
static void on_resume(int sig, siginfo_t *info, void *context) {
  (void)context;
  if (sig == SIGUSR1 && info->si_code == SI_QUEUE) resumed_value = info->si_value.sival_int;
}
static int stopped_queue(void) {
  pid_t child = fork();
  if (!child) {
    struct sigaction sa = {.sa_sigaction = on_resume, .sa_flags = SA_SIGINFO};
    if (sigaction(SIGUSR1, &sa, NULL) || syscall(SYS_kill, getpid(), SIGSTOP)) _exit(1);
    _exit(resumed_value != 73);
  }
  if (child < 0) return 0;
  int status;
  int ok = waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status) &&
           !sigqueue(child, SIGUSR1, (union sigval){.sival_int = 73}) &&
           child_status_has(child, "State:\tT (stopped)", "ShdPnd:\t0000000000000200") && !kill(child, SIGCONT);
  if (!ok) kill(child, SIGKILL);
  return waitpid(child, &status, 0) == child && !status && ok;
}

static int terminal_stop(void) {
  int master = posix_openpt(O_RDWR | O_NOCTTY), ready[2];
  if (master < 0 || grantpt(master) || unlockpt(master) || pipe(ready)) return 0;
  pid_t child = fork();
  if (!child) {
    close(ready[0]);
    signal(SIGTSTP, SIG_DFL);
    int slave = open(ptsname(master), O_RDWR | O_NOCTTY);
    struct termios term;
    if (slave < 0 || setsid() < 0 || ioctl(slave, TIOCSCTTY, 0) || tcgetattr(slave, &term) || term.c_cc[VSUSP] != 26)
      _exit(1);
    term.c_cc[VSUSP] = 25;
    if (tcsetattr(slave, TCSANOW, &term) || write(ready[1], "r", 1) != 1) _exit(2);
    char ch;
    _exit(read(slave, &ch, 1) != 1 || ch != 'x');
  }
  close(ready[1]);
  int status;
  char ch;
  int ok = child > 0 && read(ready[0], &ch, 1) == 1 && write(master, "\031", 1) == 1 &&
           waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTSTP &&
           write(master, "x", 1) == 1 && waitpid(child, &status, WNOHANG) == 0 && !kill(child, SIGCONT);
  if (child > 0) {
    if (!ok) kill(child, SIGKILL);
    if (waitpid(child, &status, 0) != child || status) ok = 0;
  }
  close(ready[0]);
  close(master);
  return ok;
}

int integration_job_control(void) {
  volatile unsigned *counter = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_SHARED, -1, 0);
  if (counter == MAP_FAILED) return 0;
  pid_t pid = fork();
  if (!pid) {
    pthread_t worker;
    signal(SIGTSTP, SIG_DFL);
    if (pthread_create(&worker, NULL, spin_count, (void *)(counter + 1))) _exit(2);
    spin_count((void *)counter);
  }
  if (pid < 0) return 0;
  for (int i = 0; i < 50 && (!counter[0] || !counter[1]); i++)
    usleep(10000);
  int ok = counter[0] && counter[1] && stopped_child(pid, SIGSTOP, counter) && stopped_child(pid, SIGTSTP, counter);
  int status;
  kill(pid, SIGSTOP);
  kill(pid, SIGKILL);
  int reaped = waitpid(pid, &status, 0);
  ok = ok && reaped == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
  munmap((void *)counter, 4096);
  int term = stopped_termination(SIGTERM, false), sleeping = stopped_termination(SIGTERM, true),
      forced = stopped_termination(SIGKILL, false);
  printf("[spore] stopped process TERM, blocked thread TERM and KILL: %s (%d %d %d)\n",
         term && sleeping && forced ? "PASS" : "FAIL", term, sleeping, forced);
  int queued = stopped_queue();
  printf("[spore] queued signal payload after SIGCONT: %s\n", queued ? "PASS" : "FAIL");
  int blocked = blocking_stop(), pty = terminal_stop();
  printf("[spore] job control, blocking waitid and PTY suspend: %s (%d %d %d)\n",
         ok && blocked && pty ? "PASS" : "FAIL", ok, blocked, pty);
  return ok && blocked && pty && term && sleeping && forced && queued;
}
