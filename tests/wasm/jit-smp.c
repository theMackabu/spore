#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

static unsigned lock, total;
static atomic_uint ready, consumed;
static uint32_t *writer, *reader;

static void *increment(void *unused) {
  (void)unused;
  for (int i = 0; i < 4096; ++i) {
    unsigned old;
    __asm__ volatile("1: ldaxr %w0,[%1]\n cbnz %w0,1b\n stxr %w0,%w2,[%1]\n cbnz %w0,1b"
                     : "=&r"(old)
                     : "r"(&lock), "r"(1)
                     : "memory");
    ++total;
    __asm__ volatile("stlr wzr,[%0]" : : "r"(&lock) : "memory");
  }
  return NULL;
}

static void *execute(void *unused) {
  (void)unused;
  unsigned (*call)(void) = (void *)reader;
  for (unsigned round = 1; round <= 16; ++round) {
    while (atomic_load(&ready) != round) {}
    __builtin___clear_cache((char *)reader, (char *)(reader + 2));
    for (unsigned i = 0; i < 4096; ++i)
      assert(call() == round);
    atomic_store(&consumed, round);
  }
  return NULL;
}

int main(void) {
  pthread_t workers[4];
  for (int i = 0; i < 4; ++i)
    assert(!pthread_create(&workers[i], NULL, increment, NULL));
  for (int i = 0; i < 4; ++i)
    assert(!pthread_join(workers[i], NULL));
  assert(total == 4 * 4096);
  char path[] = "/tmp/code-XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0 && !unlink(path) && !ftruncate(fd, 4096));
  writer = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  reader = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
  assert(writer != MAP_FAILED && reader != MAP_FAILED);
  writer[1] = 0xd65f03c0;
  assert(!pthread_create(workers, NULL, execute, NULL));
  for (unsigned round = 1; round <= 16; ++round) {
    writer[0] = 0x52800000 | (round << 5);
    __builtin___clear_cache((char *)writer, (char *)(writer + 2));
    atomic_store(&ready, round);
    while (atomic_load(&consumed) != round) {}
  }
  assert(!pthread_join(workers[0], NULL));
  return 42;
}
