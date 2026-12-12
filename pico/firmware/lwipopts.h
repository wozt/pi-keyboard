/* lwipopts — configuration lwIP pour l'émetteur UDP Wi-Fi du Pico (0004-D).
 *
 * client udp ipv4 minimaliste: pas de tcp, pas d'ipv6, pas de sockets
 * (l'api raw suffit — udp_sendto depuis core1 uniquement). mémoire bornée,
 * taillée pour des datagrammes de ~40 octets en rafales de souris.
 */
#ifndef PK_LWIPOPTS_H
#define PK_LWIPOPTS_H

#define NO_SYS 1
#define LWIP_SOCKET 0
#define LWIP_NETCONN 0

#define LWIP_IPV4 1
#define LWIP_IPV6 0
#define LWIP_UDP 1
#define LWIP_TCP 0
#define LWIP_ICMP 1
#define LWIP_DHCP 1
#define LWIP_DNS 0
#define LWIP_ARP 1
#define LWIP_IGMP 0

#define LWIP_NETIF_HOSTNAME 0
#define LWIP_NETIF_STATUS_CALLBACK 0
#define LWIP_NETIF_LINK_CALLBACK 0

/* mémoire — le chemin de données est en rafales courtes: la souris
 * génère jusqu'à ~100 datagrammes/s de 21 octets. marge confortable. */
#define MEM_SIZE 4096
#define MEMP_NUM_PBUF 16
#define MEMP_NUM_UDP_PCB 2
#define MEMP_NUM_TCP_PCB 0
#define MEMP_NUM_TCP_PCB_LISTEN 0
#define MEMP_NUM_TCP_SEG 0
#define MEMP_NUM_SYS_TIMEOUT 8
#define PBUF_POOL_SIZE 16
#define PBUF_POOL_BUFSIZE 256

#define LWIP_STATS 0
#define LWIP_STATS_DISPLAY 0
#define SYS_LIGHTWEIGHT_PROT 0
#define LWIP_DONT_PROVIDE_BYTEORDER_FUNCTIONS 1

/* pas de checksum logiciel matériel absent — udp checksum calculé en
 * logiciel, le coût est négligeable à ces tailles */
#define CHECKSUM_GEN_UDP 1
#define CHECKSUM_GEN_IP 1
#define CHECKSUM_CHECK_UDP 1
#define CHECKSUM_CHECK_IP 1

#endif
