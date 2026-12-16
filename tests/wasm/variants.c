#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void) {
  char path[] = "/tmp/variants-XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0 && !unlink(path) && !ftruncate(fd, 8192));
  uint32_t *rw = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  uint32_t *rx = mmap(NULL, 8192, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
  assert(rw != MAP_FAILED && rx != MAP_FAILED);
  unsigned (*loop)(unsigned, unsigned) = (void *)(rx + 1023);
  rw[1023] = 0xd503201f; // Initially unsupported NOP at the trace entry.
  rw[1024] = 0x11000421; // add w1,w1,#1
  rw[1025] = 0x71000400; // subs w0,w0,#1
  rw[1026] = 0x54ffffa1; // b.ne -12
  rw[1027] = 0x2a0103e0;
  rw[1028] = 0xd65f03c0;
  assert(loop(4096, 0) == 4096);
  rw[1023] = 0x14000001; // Both variants share the same first span.
  for (unsigned i = 0; i < 32; ++i) {
    unsigned step = 1 + i % 2;
    rw[1024] = 0x11000021 | (step << 10);
    assert(loop(4096, 0) == step * 4096);
  }
  assert(!munmap(rx, 8192) && !munmap(rw, 8192));
  close(fd);
  return 42;
}
