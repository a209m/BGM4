#ifndef BGM4_ORBIS_OVERLAY_SYS_ENDIAN_H
#define BGM4_ORBIS_OVERLAY_SYS_ENDIAN_H

#include <endian.h>

#ifndef _LITTLE_ENDIAN
#define _LITTLE_ENDIAN 1234
#endif
#ifndef _BIG_ENDIAN
#define _BIG_ENDIAN 4321
#endif
#ifndef _BYTE_ORDER
#if defined(__BYTE_ORDER)
#define _BYTE_ORDER __BYTE_ORDER
#elif defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#define _BYTE_ORDER _BIG_ENDIAN
#else
#define _BYTE_ORDER _LITTLE_ENDIAN
#endif
#endif

#ifndef LITTLE_ENDIAN
#define LITTLE_ENDIAN _LITTLE_ENDIAN
#endif
#ifndef BIG_ENDIAN
#define BIG_ENDIAN _BIG_ENDIAN
#endif
#ifndef BYTE_ORDER
#define BYTE_ORDER _BYTE_ORDER
#endif

#endif /* BGM4_ORBIS_OVERLAY_SYS_ENDIAN_H */
