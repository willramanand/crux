/* Minimal portable C99 errno.h for deterministic `crux bind-c --target linux-x64`. */
#ifndef _CRUX_BIND_ERRNO_H
#define _CRUX_BIND_ERRNO_H

extern int *__errno_location(void);
#define errno (*__errno_location())

#define EINVAL 22
#define ERANGE 34

#endif
