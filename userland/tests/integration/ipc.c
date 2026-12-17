#include "integration.h"
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <time.h>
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

static int semaphores(void) {
  int id = semget(IPC_PRIVATE, 2, 0600);
  struct semid_ds ds;
  struct sembuf pair[] = {{0, -1, 0}, {1, -1, IPC_NOWAIT}};
  int ok = id >= 0 && !semctl(id, 0, IPC_STAT, &ds) && ds.sem_nsems == 2 && !semctl(id, 0, SETVAL, 1) &&
           semop(id, pair, 2) == -1 && errno == EAGAIN && semctl(id, 0, GETVAL) == 1;
  struct sembuf inc = {1, 1, 0}, dec = {1, -1, 0};
  struct timespec ts = {0, 1000000};
  ok = ok && semtimedop(id, &dec, 1, &ts) == -1 && errno == EAGAIN;
  pid_t pid = fork();
  if (!pid) {
    pair[0].sem_flg = SEM_UNDO;
    _exit(semop(id, pair, 1) || semop(id, &inc, 1));
  }
  int status;
  ts.tv_sec = 1;
  ok = ok && pid > 0 && !semtimedop(id, &dec, 1, &ts) && waitpid(pid, &status, 0) == pid && !status &&
       semctl(id, 0, GETVAL) == 1;
  int rc = semctl(id, 0, IPC_RMID);
  printf("[spore] System V atomic semaphore vectors and undo: %s (%d)\n", ok && !rc ? "PASS" : "FAIL", errno);
  return ok && !rc;
}

static int messages(void) {
  int id = msgget(IPC_PRIVATE, 0600);
  if (id < 0) return 0;
  struct {
    long type;
    char data[8];
  } m = {5, "abc"}, out;
  struct msqid_ds ds;
  int ok = !msgsnd(id, &m, 4, 0);
  m.type = 2;
  ok = ok && !msgsnd(id, &m, 4, 0) && !msgctl(id, IPC_STAT, &ds) && ds.msg_qnum == 2 && ds.msg_cbytes == 8 &&
       msgrcv(id, &out, 2, -5, 0) == -1 && errno == E2BIG && msgrcv(id, &out, 2, -5, MSG_NOERROR) == 2 &&
       out.type == 2 && msgrcv(id, &out, 8, 0, 0) == 4 && out.type == 5 && !strcmp(out.data, "abc") &&
       msgrcv(id, &out, 8, 0, IPC_NOWAIT) == -1 && errno == ENOMSG;
  pid_t pid = fork();
  if (!pid) {
    m.type = 3;
    _exit(msgsnd(id, &m, 4, 0) != 0);
  }
  int status;
  ok = ok && pid > 0 && msgrcv(id, &out, 8, 3, 0) == 4 && waitpid(pid, &status, 0) == pid && !status;
  int rc = msgctl(id, IPC_RMID, NULL);
  printf("[spore] System V typed messages: %s (%d)\n", ok && !rc ? "PASS" : "FAIL", errno);
  return ok && !rc;
}

static int named_queues(void) {
  struct mq_attr a = {.mq_maxmsg = 2, .mq_msgsize = 16};
  mqd_t q = mq_open("/events", O_RDWR | O_CREAT | O_EXCL, 0600, &a), other = mq_open("/events", O_RDONLY | O_NONBLOCK);
  struct pollfd p = {.fd = other, .events = POLLIN};
  char buf[16];
  unsigned prio;
  int ok = q >= 0 && other >= 0 && !mq_unlink("/events") && mq_open("/events", O_RDONLY) < 0 && errno == ENOENT &&
           !poll(&p, 1, 0) && mq_receive(other, buf, sizeof(buf), NULL) < 0 && errno == EAGAIN;
  struct sigevent ev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR1, .sigev_value.sival_int = 67};
  sigset_t mask, old;
  sigemptyset(&mask);
  sigaddset(&mask, SIGUSR1);
  sigprocmask(SIG_BLOCK, &mask, &old);
  siginfo_t si;
  struct timespec ts = {0, 50000000};
  ok = ok && !mq_notify(q, &ev) && !mq_send(q, "low", 4, 1) && sigtimedwait(&mask, &si, &ts) == SIGUSR1 &&
       si.si_value.sival_int == 67 && !mq_send(q, "high", 5, 4) && poll(&p, 1, 0) == 1 && !mq_getattr(q, &a) &&
       a.mq_curmsgs == 2 && mq_receive(other, buf, sizeof(buf), &prio) == 5 && prio == 4 && !strcmp(buf, "high") &&
       mq_receive(q, buf, sizeof(buf), &prio) == 4 && prio == 1 && !strcmp(buf, "low") &&
       mq_timedreceive(q, buf, sizeof(buf), NULL, &ts) < 0 && errno == ETIMEDOUT;
  sigprocmask(SIG_SETMASK, &old, NULL);
  printf("[spore] POSIX message priorities, notification and lifetime: %s (%d)\n", ok ? "PASS" : "FAIL", errno);
  if (q >= 0) mq_close(q);
  if (other >= 0) mq_close(other);
  return ok;
}
int integration_ipc(void) {
  return shared_memory() && semaphores() && messages() && named_queues();
}
