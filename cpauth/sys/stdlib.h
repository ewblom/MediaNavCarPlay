#ifndef SYS_STDLIB_H
#define SYS_STDLIB_H
#include <stddef.h>
void exit(int);
void *calloc(size_t, size_t);          /* only the start value of a pointer: cpauth.c sets the fixed block first */
void free(void *);
#endif
