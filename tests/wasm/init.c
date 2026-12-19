#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

// Alternate two different hot loops at the same virtual PC. The parent
// also patches a shared executable mapping that the child has warmed up.
static int process_code(void) {
  int fd = open("/shared-code", O_CREAT | O_RDWR, 0600);
  if (fd < 0 || ftruncate(fd, 4096)) return 10;
  uint32_t *rw = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  uint32_t *rx = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
  uint32_t *local = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  int start[2], done[2];
  if (rw == MAP_FAILED || rx == MAP_FAILED || local == MAP_FAILED || pipe(start) || pipe(done)) return 11;
  rw[1] = 0xd65f03c0;
  pid_t child = fork();
  if (child < 0) return 12;
  unsigned step = child ? 1 : 2;
  local[0] = 0x11000021 | (step << 10); // add w1, w1, #step
  local[1] = 0x71000400;                // subs w0, w0, #1
  local[2] = 0x54ffffc1;                // b.ne -8
  local[3] = 0x2a0103e0;
  local[4] = 0xd65f03c0;
  __builtin___clear_cache((char *)local, (char *)(local + 5));
  if (mprotect(local, 4096, PROT_READ | PROT_EXEC)) return 13;
  unsigned (*loop)(unsigned, unsigned) = (void *)local;
  unsigned (*call)(void) = (void *)rx;
  close(child ? start[0] : start[1]);
  close(child ? done[1] : done[0]);
  for (unsigned i = 1; i <= 12; ++i) {
    char byte = 0;
    if (!child && read(start[0], &byte, 1) != 1) _exit(14);
    if (loop(4096, 0) != 4096 * step) return 15;
    if (child) {
      rw[0] = 0x52800000 | (i << 5);
      __builtin___clear_cache((char *)rw, (char *)(rw + 2));
      if (write(start[1], &byte, 1) != 1 || read(done[0], &byte, 1) != 1) return 16;
    } else {
      __builtin___clear_cache((char *)rx, (char *)(rx + 2));
      for (unsigned j = 0; j < 2048; ++j)
        if (call() != i) _exit(17);
      if (write(done[1], &byte, 1) != 1) _exit(18);
    }
  }
  if (!child) _exit(0);
  int status;
  if (waitpid(child, &status, 0) != child || status) return 19;
  close(start[1]);
  close(done[0]);
  munmap(local, 4096);
  munmap(rx, 4096);
  munmap(rw, 4096);
  close(fd);
  unlink("/shared-code");
  return 0;
}

int main(int argc, char **argv) {
  if (getpid() != 1) { return 1; }
  if (argc > 1) {
    char user[16];
    int fd = open("/run/console-user", O_RDONLY);
    return argc == 5 && !strcmp(argv[0], "/sbin/init") && !strcmp(argv[1], "ant") &&
           !strcmp(argv[2], "-e") && !strcmp(argv[3], "two words") && !argv[4][0] &&
           fd >= 0 && read(fd, user, sizeof(user)) == 5 && !memcmp(user, "spore", 5) ? 43 : 9;
  }
  if (!access("/reboot-test", F_OK)) {
    if (!access("/marker", F_OK)) {
      char header[4];
      int boot = open("/dev/blk/boot", O_RDONLY);
      return boot >= 0 && read(boot, header, 4) == 4 && !memcmp(header, "ESP!", 4) ? 42 : 6;
    }
    int out = open("/marker", O_CREAT | O_WRONLY, 0600);
    if (out < 0 || close(out)) { return 7; }
    syscall(0x4006, 1);
    return 8;
  }
  int rc = process_code();
  if (rc) return rc;
  int fd = open("/marker", O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0 || write(fd, "snapshot\n", 9) != 9 || fsync(fd) || close(fd)) { return 2; }
  pid_t child = fork();
  if (child == 0) {
    execl("/reader", "reader", "/marker", (char *)0);
    _exit(3);
  }
  int status;
  if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status)) { return 4; }
  return WEXITSTATUS(status);
}
