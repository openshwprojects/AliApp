#ifndef SHIM_STRING_H
#define SHIM_STRING_H
#include <stddef.h>
/* the C library functions the decoder calls (the demo has none: src/fs/disk.c defines them) */
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
#endif
