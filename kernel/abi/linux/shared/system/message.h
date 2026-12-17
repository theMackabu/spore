#pragma once
#include "ipc.h"
struct message {
  struct message *next;
  int64_t type;
  unsigned len;
  uint8_t data[];
};
struct messages {
  struct message *first;
  unsigned count, bytes;
};
int message_put(struct messages *q, int64_t type, uint64_t addr, unsigned len, bool priority);
void message_remove(struct messages *q, struct message **slot);
void message_clear(struct messages *q);
