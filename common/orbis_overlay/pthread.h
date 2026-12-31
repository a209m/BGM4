#ifndef BGM4_ORBIS_OVERLAY_PTHREAD_H
#define BGM4_ORBIS_OVERLAY_PTHREAD_H

#include_next <pthread.h>

/* OrbisOS libkernel expects 16-byte FreeBSD struct pthread_once { int state; void *mutex; }. */
#undef PTHREAD_ONCE_INIT
#ifdef __cplusplus
#define PTHREAD_ONCE_INIT { 0, nullptr }
#else
#define PTHREAD_ONCE_INIT { 0, (void *)0 }
#endif

#endif /* BGM4_ORBIS_OVERLAY_PTHREAD_H */
