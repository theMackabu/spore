#pragma once

#include "write.h"
#include <stdbool.h>
#include <stdint.h>

struct trap_frame;

int64_t sys_read(struct trap_frame *frame, uint64_t fd, uint64_t buf, uint64_t len);
int64_t sys_pread64(uint64_t fd, uint64_t buf, uint64_t len, uint64_t off);
int64_t sys_pwrite64(uint64_t fd, uint64_t buf, uint64_t len, uint64_t off);
int64_t sys_positioned_vector_io(uint64_t fd, uint64_t iov, uint64_t iovcnt, uint64_t off, bool write);
int64_t sys_vector_io(struct trap_frame *frame, uint64_t fd, uint64_t iov, uint64_t iovcnt, bool write);
int64_t sys_fcntl(struct trap_frame *frame, uint64_t fd_num, uint64_t cmd, uint64_t arg);
int64_t sys_close_range(uint64_t first, uint64_t end, uint64_t flags);
int64_t sys_ppoll(struct trap_frame *frame, uint64_t fds, uint64_t nfds, uint64_t timeout_addr, uint64_t sigmask,
                  uint64_t sigsetsize);
int64_t sys_pselect6(struct trap_frame *frame, uint64_t nfds, uint64_t readfds, uint64_t writefds, uint64_t exceptfds,
                     uint64_t timeout_addr, uint64_t sigmask_data);
int64_t sys_epoll_pwait(struct trap_frame *frame, uint64_t epfd, uint64_t events_addr, uint64_t maxevents,
                        uint64_t timeout, uint64_t sigmask, uint64_t sigsetsize, bool timespec);

int64_t sys_epoll_ctl(uint64_t epfd, uint64_t op, uint64_t fd, uint64_t event_addr);

int64_t sys_poll_ms(struct trap_frame *frame, uint64_t fds, uint64_t nfds, int timeout);
int64_t sys_ioctl(uint64_t fd, uint64_t request, uint64_t arg);
int64_t sys_record_lock(struct trap_frame *frame, uint64_t fd, uint64_t arg, bool query, bool wait, bool ofd);

enum transfer_kind { COPY_RANGE, SEND_FILE, SPLICE, TEE };
int64_t sys_transfer(struct trap_frame *frame, enum transfer_kind kind, int in_fd, uint64_t in_ptr, int out_fd,
                     uint64_t out_ptr, uint64_t len, unsigned flags);
int sys_fadvise(int fd, uint64_t off, int64_t len, int advice);
