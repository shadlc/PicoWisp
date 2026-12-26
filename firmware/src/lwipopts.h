#ifndef PICOWISP_LWIPOPTS_H
#define PICOWISP_LWIPOPTS_H

// lwIP is used without an RTOS.  The Pico SDK's cyw43 async-context poll
// integration supplies sys_now() and runs lwIP timers from cyw43_arch_poll().
#define NO_SYS                          1
#define LWIP_NETCONN                    0
#define LWIP_SOCKET                     0
#define LWIP_SINGLE_NETIF               0
#define LWIP_NETIF_API                  0
#define LWIP_NETIF_HOSTNAME             0
#define LWIP_NETIF_STATUS_CALLBACK      0
#define LWIP_NETIF_LINK_CALLBACK        0
#define LWIP_NETIF_EXT_STATUS_CALLBACK  0

#define LWIP_IPV4                       1
#define LWIP_IPV6                       0
#define LWIP_ARP                        1
#define LWIP_ETHERNET                   1
#define LWIP_ICMP                       1
#define LWIP_RAW                        0
#define LWIP_UDP                        1
#define LWIP_TCP                        1
#define LWIP_DHCP                       1
#define LWIP_DNS                        1
#define LWIP_IGMP                       0
#define LWIP_STATS                      1
#define LWIP_STATS_LARGE                1
#define MEM_STATS                       1
#define MEMP_STATS                      0
#define LINK_STATS                      0
#define ETHARP_STATS                    0
#define IP_STATS                        0
#define IPFRAG_STATS                    0
#define ICMP_STATS                      0
#define UDP_STATS                       0
#define TCP_STATS                       0
#define LWIP_PROVIDE_ERRNO              0

// Active downloads borrow receive rings from the bridge pool.
#define MEM_ALIGNMENT                   4
#define MEM_SIZE                        (96 * 1024)
#define MEMP_OVERFLOW_CHECK             0
#define MEMP_SANITY_CHECK               0
#define MEMP_NUM_PBUF                   64
#define MEMP_NUM_RAW_PCB                4
#define MEMP_NUM_UDP_PCB                6
#define MEMP_NUM_TCP_PCB                176
#define MEMP_NUM_TCP_PCB_LISTEN         4
#define MEMP_NUM_TCP_SEG                640
#define MEMP_NUM_REASSDATA              4
#define MEMP_NUM_FRAG_PBUF              8
#define MEMP_NUM_SYS_TIMEOUT            16
#define PBUF_POOL_SIZE                  32
#define PBUF_POOL_BUFSIZE               1536

#define TCP_MSS                         1460
#define TCP_WND                         (8 * TCP_MSS)
#define TCP_SND_BUF                     (16 * TCP_MSS)
#define TCP_SND_QUEUELEN                (4 * TCP_SND_BUF / TCP_MSS)
#define TCP_LISTEN_BACKLOG              1
#define TCP_DEFAULT_LISTEN_BACKLOG      1
#define TCP_QUEUE_OOSEQ                 1
#define TCP_OVERSIZE                    TCP_MSS
// Use shared timers, not per-PCB socket overrides. Reclaim silent peers after ~3 min.
#define LWIP_TCP_KEEPALIVE              0
#define TCP_KEEPIDLE_DEFAULT            120000UL
#define TCP_KEEPINTVL_DEFAULT           15000UL
#define TCP_KEEPCNT_DEFAULT             4U
#define LWIP_TCP_TIMESTAMPS             0
#define LWIP_WND_SCALE                  0
#define TCP_RCV_SCALE                   0

#define DNS_MAX_SERVERS                 2
#define LWIP_DHCP_MAX_DNS_SERVERS       2
#define LWIP_DHCP_MAX_NTP_SERVERS       1
#define DNS_TABLE_SIZE                  16
#define DNS_MAX_NAME_LENGTH             128
#define DNS_MAX_RETRIES                 3
#define DNS_DOES_NAME_CHECK             0

// Do not delay every DHCP lease with an ARP probe on this point-to-point USB
// link.  The host and PicoWisp are the only stations on that link.
#define DHCP_DOES_ARP_CHECK             0

#define LWIP_CHKSUM_ALGORITHM           3
#define LWIP_CHECKSUM_ON_COPY           0
#define LWIP_COMPAT_SOCKETS             0
#define LWIP_COMPAT_MUTEX               0
#define LWIP_ALTCP                      0
#define LWIP_HAVE_LOOPIF                0
#define LWIP_HAVE_SLIPIF                0
#define LWIP_NETBIOS_RESPOND_NAME_QUERY 0
#define LWIP_DNS_SECURE                 0
#define LWIP_MDNS_RESPONDER             0
#define LWIP_DHCP_GET_NTP_SRV           0
#define SO_REUSE                        0

#endif
