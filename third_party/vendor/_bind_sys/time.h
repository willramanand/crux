#ifndef CRUX_BIND_SYS_TIME_H
#define CRUX_BIND_SYS_TIME_H

#include <stddef.h>
#include <sys/types.h>

struct tm {
  int tm_sec;
  int tm_min;
  int tm_hour;
  int tm_mday;
  int tm_mon;
  int tm_year;
  int tm_wday;
  int tm_yday;
  int tm_isdst;
  long tm_gmtoff;
  const char *tm_zone;
};

#endif
