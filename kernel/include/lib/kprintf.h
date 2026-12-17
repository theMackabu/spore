#pragma once

#include <stdarg.h>
#include <stdint.h>

void klog_handoff(void);
void klog_init_console(uint64_t hhdm_offset, unsigned cpus, const char *loader);
void kputc(char c);
void kputs(const char *s);
void kprintf(const char *fmt, ...);
enum { KLOG_CAPACITY = 16384 };
uint64_t klog_size(void);
void klog_clear(void);
uint64_t klog_read(char *dst, uint64_t cap, uint64_t offset);
