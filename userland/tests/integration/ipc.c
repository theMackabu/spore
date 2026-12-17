#include "integration.h"
#include <errno.h>
#include <stdio.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

static int shared_memory(void) {
  int key = 0x51533;
  int id = shmget(key, 5000, IPC_CREAT | IPC_EXCL | 0600);
  if (id < 0) return 0;
  int *p = shmat(id, NULL, 0);
  if (p == (void *)-1) {
    shmctl(id, IPC_RMID, NULL);
    return 0;
  }
  struct shmid_ds ds;
  int ok = shmget(key, 0, 0600) == id && !shmctl(id, IPC_STAT, &ds) && ds.shm_segsz == 5000 && ds.shm_nattch == 1 &&
           ds.shm_cpid == getpid();
  p[0] = 42;
  pid_t child = fork();
  if (!child) {
    int *q = shmat(id, NULL, 0);
    if (q == (void *)-1 || q[0] != 42 || q[1024] != 0) _exit(1);
    q[1024] = 55;
    _exit(shmdt(q) != 0);
  }
  int status;
  ok = ok && child > 0 && waitpid(child, &status, 0) == child && !status && p[1024] == 55;
  int rm = shmctl(id, IPC_RMID, NULL);
  ok = ok && !rm && shmget(key, 0, 0) < 0 && errno == ENOENT && p[0] == 42 && p[1024] == 55;
  int detach = shmdt(p);
  printf("[spore] System V shared memory: %s (%d)\n", ok && !detach ? "PASS" : "FAIL", errno);
  return ok && !detach;
}

int integration_ipc(void) {
  return shared_memory();
}
