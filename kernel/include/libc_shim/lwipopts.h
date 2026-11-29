/*
 * RotexOS - `lwIP` TCP/IP Stack Options (`NO_SYS = 1` SMP-locked core)
 *
 * Enables Ethernet, ARP, IPv4, ICMP (ping), UDP, TCP, DHCP, and DNS!
 */

#ifndef ROTEX_LWIPOPTS_H
#define ROTEX_LWIPOPTS_H

#define NO_SYS                          1
#define SYS_LIGHTWEIGHT_PROT            0
#define LWIP_SOCKET                     0
#define LWIP_NETCONN                    0

#define MEM_LIBC_MALLOC                 1
#define MEMP_MEM_MALLOC                 1
#define MEM_ALIGNMENT                   8
#define MEM_SIZE                        (256 * 1024)

#define LWIP_ARP                        1
#define LWIP_ETHERNET                   1
#define LWIP_IPV4                       1
#define LWIP_ICMP                       1
#define LWIP_RAW                        1
#define LWIP_UDP                        1
#define LWIP_TCP                        1
#define LWIP_DHCP                       1
#define LWIP_DNS                        1
#define LWIP_LOOPBACK_MAX_PBUFS         16
#define LWIP_HAVE_LOOPIF                1
#define LWIP_NETIF_LOOPBACK             1

#define TCP_MSS                         1460
#define TCP_WND                         (16 * TCP_MSS)
#define TCP_SND_BUF                     (16 * TCP_MSS)

#define LWIP_STATS                      0
#define LWIP_PROVIDE_ERRNO              0

/* Map lwip libc heap hooks to RotexOS SMP slab allocator */
#include <mm/heap.h>
#define mem_clib_malloc                 kmalloc
#define mem_clib_calloc                 kcalloc
#define mem_clib_free                   kfree

#endif /* ROTEX_LWIPOPTS_H */
