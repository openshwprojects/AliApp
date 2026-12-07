#ifndef SHIM_LIMITS_H
#define SHIM_LIMITS_H
/* The limits BearSSL uses (inner.h: ULONG_MAX), from the compiler's own macros.  Without this file a
   Linux cross GCC (Ubuntu's gcc-mipsel-linux-gnu) follows its limits.h into the build machine's
   /usr/include/limits.h, which needs a C library the demo does not have. */
#define CHAR_BIT __CHAR_BIT__
#define INT_MAX __INT_MAX__
#define UINT_MAX (__INT_MAX__ * 2U + 1U)
#define LONG_MAX __LONG_MAX__
#define ULONG_MAX (__LONG_MAX__ * 2UL + 1UL)
#endif
