#pragma once

#include <stdarg.h>
#include <stdint.h>

void klog_handoff(void);
void klog_init_console(uint64_t hhdm_offset, unsigned cpus, const char *loader);
void kputc(char c);
void kputs(const char *s);
void kprintf(const char *fmt, ...);
enum { KLOG_CAPACITY = 16384, KLOG_LINE_MAX = 1024, KLOG_RECORD_MAX = 4 * KLOG_LINE_MAX + 80 };
void klog_append(unsigned priority, const char *line, unsigned len);
uint64_t klog_first(void);
uint64_t klog_next(void);
uint64_t klog_after_clear(void);
int klog_record(uint64_t seq, char *dst);
uint64_t klog_size(void);
void klog_clear(void);
uint64_t klog_read(char *dst, uint64_t cap, uint64_t offset);
