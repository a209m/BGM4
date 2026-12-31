#ifndef BGM4_ORBIS_OVERLAY_NETINET_IN_H
#define BGM4_ORBIS_OVERLAY_NETINET_IN_H
#endif

#include_next <netinet/in.h>

/* OpenOrbis musl exposes Linux-only IP_BIND_ADDRESS_NO_PORT without SOL_IP. */
#ifdef IP_BIND_ADDRESS_NO_PORT
#undef IP_BIND_ADDRESS_NO_PORT
#endif
