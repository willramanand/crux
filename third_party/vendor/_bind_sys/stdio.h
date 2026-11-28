#ifndef CRUX_BIND_SYS_STDIO_H
#define CRUX_BIND_SYS_STDIO_H

#include <stddef.h>
#include <stdarg.h>

typedef struct FILE FILE;
extern FILE* stderr;
extern FILE* stdout;
extern FILE* stdin;
int snprintf(char* buf, size_t size, const char* fmt, ...);
int vsnprintf(char* buf, size_t size, const char* fmt, va_list ap);

#endif
