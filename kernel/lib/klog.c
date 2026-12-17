#include "fs/procfs_format.h"
#include "lib/kprintf.h"
#include "proc/accounting.h"

// Records and the legacy byte view share the text ring. Absolute offsets
// let a slow reader detect lost records even after a full wrap.
enum { RECORD_COUNT = 512 };
struct record {
  uint64_t start, usec;
  uint16_t length, priority;
};
static struct record records[RECORD_COUNT];
static char text[KLOG_CAPACITY];
static uint64_t end, first, next, cleared;

uint64_t klog_first(void) {
  return first;
}
uint64_t klog_next(void) {
  return next;
}
uint64_t klog_after_clear(void) {
  return cleared < first ? first : cleared;
}

void klog_append(unsigned priority, const char *line, unsigned len) {
  if (len > KLOG_LINE_MAX) { len = KLOG_LINE_MAX; }
  while (first < next &&
         (next - first >= RECORD_COUNT || end + len + 1 - records[first % RECORD_COUNT].start > KLOG_CAPACITY)) {
    ++first;
  }
  records[next % RECORD_COUNT] = (struct record){end, cell_uptime_us(), len, priority};
  for (unsigned i = 0; i < len; ++i) {
    text[end++ % KLOG_CAPACITY] = line[i];
  }
  text[end++ % KLOG_CAPACITY] = '\n';
  ++next;
}

uint64_t klog_size(void) {
  uint64_t seq = klog_after_clear();
  return seq == next ? 0 : end - records[seq % RECORD_COUNT].start;
}

void klog_clear(void) {
  cleared = next;
}

uint64_t klog_read(char *dst, uint64_t cap, uint64_t offset) {
  uint64_t size = klog_size();
  if (offset >= size) { return 0; }
  uint64_t n = size - offset < cap ? size - offset : cap;
  uint64_t start = end - size + offset;
  for (uint64_t i = 0; i < n; ++i) {
    dst[i] = text[(start + i) % KLOG_CAPACITY];
  }
  return n;
}

int klog_record(uint64_t seq, char *dst) {
  if (seq < first) { return -32; }
  if (seq >= next) { return -11; }
  const struct record *r = &records[seq % RECORD_COUNT];
  size_t n = 0;
  proc_append_u64(dst, KLOG_RECORD_MAX, &n, r->priority);
  proc_append_char(dst, KLOG_RECORD_MAX, &n, ',');
  proc_append_u64(dst, KLOG_RECORD_MAX, &n, seq);
  proc_append_char(dst, KLOG_RECORD_MAX, &n, ',');
  proc_append_u64(dst, KLOG_RECORD_MAX, &n, r->usec);
  proc_append_str(dst, KLOG_RECORD_MAX, &n, ",-;");
  for (unsigned i = 0; i < r->length; ++i) {
    unsigned char c = text[(r->start + i) % KLOG_CAPACITY];
    if (c < ' ' || c >= 127 || c == '\\') {
      proc_append_str(dst, KLOG_RECORD_MAX, &n, "\\x");
      proc_append_hex_digits(dst, KLOG_RECORD_MAX, &n, c, 2);
    } else {
      proc_append_char(dst, KLOG_RECORD_MAX, &n, c);
    }
  }
  proc_append_char(dst, KLOG_RECORD_MAX, &n, '\n');
  return n;
}
