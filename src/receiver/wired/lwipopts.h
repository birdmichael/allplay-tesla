#ifndef CARPLAY_LWIPOPTS_H
#define CARPLAY_LWIPOPTS_H

/* Userspace single-threaded event-loop mode (driven directly from USB/NCM poll loop) */
#define NO_SYS                          1
#define LWIP_SOCKET                     0
#define LWIP_NETCONN                    0
#define SYS_LIGHTWEIGHT_PROT            0

/* IPv6 link-local only (fe80::2/64 over CDC-NCM) */
#define LWIP_IPV4                       0
#define LWIP_IPV6                       1
#define IPV6_FRAG_COPYHEADER            1
#define LWIP_IPV6_DUP_DETECT_ATTEMPTS   0
#define LWIP_IPV6_AUTOCONFIG            0
#define LWIP_IPV6_SEND_ROUTER_SOLICIT   0
#define LWIP_IPV6_MLD                   1
#define LWIP_ICMP6                      1
#define LWIP_ND6                        1
#define LWIP_ND6_NUM_NEIGHBORS          16
#define LWIP_ND6_NUM_DESTINATIONS       16
#define LWIP_ND6_QUEUEING               1
#define LWIP_ETHERNET                   1
#define LWIP_ARP                        0

/* Transport protocols */
#define LWIP_TCP                        1
#define LWIP_UDP                        1
#define LWIP_RAW                        0
#define LWIP_DNS                        0
#define LWIP_IGMP                       0
#define LWIP_DHCP                       0

/* High-throughput tuning for 60 FPS H.264/HEVC CarPlay video + audio */
#define MEM_LIBC_MALLOC                 1
#define MEMP_MEM_MALLOC                 1
#define MEM_ALIGNMENT                   8

#define TCP_MSS                         1440
#define TCP_WND                         (256 * 1024)
#define TCP_SND_BUF                     (32 * 1024)
#define TCP_SND_QUEUELEN                64
#define LWIP_WND_SCALE                  1
#define TCP_RCV_SCALE                   4
#define TCP_QUEUE_OOSEQ                 1
#define TCP_OVERSIZE                    TCP_MSS
#define TCP_LISTEN_BACKLOG              1
#define LWIP_TCP_KEEPALIVE              1

#define PBUF_POOL_SIZE                  512
#define PBUF_POOL_BUFSIZE               1600
#define MEMP_NUM_TCP_PCB                32
#define MEMP_NUM_TCP_PCB_LISTEN         16
#define MEMP_NUM_UDP_PCB                16
#define MEMP_NUM_TCP_SEG                256
#define MEMP_NUM_PBUF                   256

#define LWIP_CHECKSUM_ON_COPY           1
#define LWIP_NETIF_TX_SINGLE_PBUF       1
#define LWIP_DONT_PROVIDE_BYTEORDER_FUNCTIONS 1
#define LWIP_STATS                      0
#define LWIP_DEBUG                      0

#endif
