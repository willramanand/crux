#ifndef CRUX_BIND_SYS_TYPES_H
#define CRUX_BIND_SYS_TYPES_H

#include <stddef.h>
#include <stdint.h>

typedef long ssize_t;
typedef long off_t;
typedef long time_t;
typedef union {
  char __size[56];
  long __align;
} pthread_rwlock_t;

#endif
