#ifndef SYS_STDIO_H
#define SYS_STDIO_H
#include <stddef.h>
int snprintf(char *, size_t, const char *, ...);
typedef struct FILE FILE;
#define stderr ((FILE *)0)
int fprintf(FILE *, const char *, ...);
int printf(const char *, ...);
#endif
