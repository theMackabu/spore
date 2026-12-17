#pragma once
#include <stdbool.h>

#include <stdint.h>

int64_t sys_getrandom(uint64_t buf, uint64_t len, uint64_t flags);
int64_t sys_uname(uint64_t buf, const char *machine);
int64_t sys_set_uts_name(bool hostname, uint64_t name_addr, uint64_t len);
int64_t sys_syslog(int action, uint64_t buf, int len);
int64_t sys_sysinfo(uint64_t info_addr);
int sys_bpf(unsigned cmd, uint64_t addr, unsigned size);

int sys_shmget(int key, uint64_t size, unsigned flags);
int sys_shmctl(int id, int cmd, uint64_t addr);
int64_t sys_shmat(int id, uint64_t addr, unsigned flags);
int sys_shmdt(uint64_t addr);

struct trap_frame;
int sys_semget(int key, int count, unsigned flags);
int sys_semctl(int id, int num, int cmd, uint64_t arg);
int sys_semop(struct trap_frame *f, int id, uint64_t addr, unsigned n, uint64_t timeout);

int sys_msgget(int key, unsigned flags);
int sys_msgctl(int id, int cmd, uint64_t addr);
int sys_msgrcv(struct trap_frame *f, int id, uint64_t addr, uint64_t size, int64_t type, unsigned flags);
int sys_msgsnd(struct trap_frame *f, int id, uint64_t addr, uint64_t size, unsigned flags);

int sys_mq_open(uint64_t name, unsigned flags, unsigned mode, uint64_t attr);
int sys_mq_unlink(uint64_t name);
int sys_mq_io(struct trap_frame *f, int fd, uint64_t data, uint64_t size, uint64_t priority, uint64_t timeout,
              bool send);
int sys_mq_notify(int fd, uint64_t addr);
int sys_mq_attr(int fd, uint64_t set, uint64_t get);
