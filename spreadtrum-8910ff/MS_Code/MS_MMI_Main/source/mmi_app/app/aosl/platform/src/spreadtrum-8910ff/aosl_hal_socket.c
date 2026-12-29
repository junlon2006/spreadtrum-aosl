#include <DAPS/export/inc/tcpip6/socket_types.h>
#include <DAPS/export/inc/tcpip6/socket_api.h>
#include <DAPS/export/inc/in_message.h>
#include <RTOS/export/inc/os_api.h>
#include <RTOS/export/inc/sci_api.h>
#include <string.h>

#include <hal/aosl_hal_errno.h>
#include <hal/aosl_hal_socket.h>
#include <hal/aosl_hal_atomic.h>
#include <hal/aosl_spreadtrum_net.h>

#if AOSL_HAL_HAVE_EPOLL && AOSL_8910_DIRECT_WAKE

/* The EPOLL backend confirms the pair when the MPQ registers its reader. */
extern void aosl_8910_wake_endpoint(int fd, uint16_t port, int writer);
extern int aosl_8910_wake_write(int fd);
extern int aosl_8910_wake_read(int fd, void *buf, size_t count);

static void note_loopback(int fd, const aosl_sockaddr_t *addr, int writer)
{
  /* sin_addr is already in network byte order. */
  static const uint8_t loopback[4] = {127, 0, 0, 1};
  if (addr->sa_family == AOSL_AF_INET && addr->sa_port &&
      memcmp(&addr->sin_addr, loopback, sizeof(loopback)) == 0) {
    aosl_8910_wake_endpoint(fd, addr->sa_port, writer);
  }
}
#endif

static intptr_t s_rtc_net_id = TCPIP_NETID_DEFAULT;
static uint32 s_dns_family = AF_UNSPEC;
static intptr_t s_dns_generation;

/* Also safe in a network callback that already holds the SCI IRQ guard.
 * The bearer may change before a queued net_id update is processed. */
void aosl_spreadtrum_invalidate_dns(void)
{
  aosl_hal_atomic_inc(&s_dns_generation);
}

void aosl_spreadtrum_set_dns_family(int ipv6_only, int domain_limit)
{
  uint32 family = ipv6_only ? AF_INET6 : (domain_limit ? AF_INET : AF_UNSPEC);
  SCI_DisableIRQ();
  if (family != s_dns_family) {
    s_dns_family = family;
    aosl_spreadtrum_invalidate_dns();
  }
  SCI_RestoreIRQ();
}

void aosl_spreadtrum_set_net_id(uint32_t net_id)
{
  /* A reactivated PDP can reuse the previous ID. */
  SCI_DisableIRQ();
  aosl_hal_atomic_set(&s_rtc_net_id, (intptr_t)net_id);
  aosl_spreadtrum_invalidate_dns();
  SCI_RestoreIRQ();
}

static uint32_t get_spreadtrum_net_id(void)
{
  return (uint32_t)aosl_hal_atomic_read(&s_rtc_net_id);
}

/* Snapshot the route and generation together. Never wait for DNS with IRQs masked. */
static intptr_t dns_snapshot(TCPIP_NETID_T *netid, uint32 *family)
{
  intptr_t generation;
  SCI_DisableIRQ();
  *netid = (TCPIP_NETID_T)get_spreadtrum_net_id();
  *family = s_dns_family;
  generation = aosl_hal_atomic_read(&s_dns_generation);
  SCI_RestoreIRQ();
  return generation;
}

/* ------------------------------------------------------------------ */
/*  Domain / type / protocol conversion helpers                        */
/* ------------------------------------------------------------------ */
static inline int conv_domain_to_sci(enum aosl_socket_domain domain)
{
  switch (domain) {
    case AOSL_AF_UNSPEC: return AF_UNSPEC;
    case AOSL_AF_INET:   return AF_INET;
    case AOSL_AF_INET6:  return AF_INET6;
    default:             return AF_UNSPEC;
  }
}

static inline int conv_type_to_sci(enum aosl_socket_type type)
{
  switch (type) {
    case AOSL_SOCK_STREAM: return SOCK_STREAM;
    case AOSL_SOCK_DGRAM:  return SOCK_DGRAM;
    default:               return -1;
  }
}

static inline int conv_proto_to_sci(enum aosl_socket_proto proto)
{
  (void)proto;
  return 0;   /* SCI API: 0 = auto-select */
}

/* ------------------------------------------------------------------ */
/*  Address conversion helpers                                         */
/*                                                                     */
/*  All SCI address layouts start at offset zero. The union preserves   */
/*  word alignment for both IP families.                                */
/* ------------------------------------------------------------------ */
typedef union {
  struct sci_sockaddrext ext;
  struct sci_sockaddr v4;
  struct sci_sockaddr6 v6;
} sci_addr_t;

static inline void conv_addr_to_sci(const aosl_sockaddr_t *addr, sci_addr_t *sci)
{
  if (addr->sa_family == AOSL_AF_INET) {
    sci->v4.family = AF_INET;
    sci->v4.port = addr->sa_port;
    sci->v4.ip_addr = addr->sin_addr;
  } else if (addr->sa_family == AOSL_AF_INET6) {
    sci->v6.sin6_family = AF_INET6;
    sci->v6.sin6_port = addr->sa_port;
    sci->v6.sin6_flowinfo = addr->sin6_flowinfo;
    sci->v6.sin6_scope_id = addr->sin6_scope_id;
    memcpy(sci->v6.sin6_addr, addr->sin6_addr, sizeof(sci->v6.sin6_addr));
  }
}

static inline void conv_addr_to_aosl(const sci_addr_t *sci, aosl_sockaddr_t *addr)
{
  memset(addr, 0, sizeof(*addr));
  if (sci->ext.sa_family == AF_INET) {
    addr->sa_family = AOSL_AF_INET;
    addr->sa_port = sci->v4.port;
    addr->sin_addr = sci->v4.ip_addr;
  } else if (sci->ext.sa_family == AF_INET6) {
    addr->sa_family = AOSL_AF_INET6;
    addr->sa_port = sci->v6.sin6_port;
    addr->sin6_flowinfo = sci->v6.sin6_flowinfo;
    addr->sin6_scope_id = sci->v6.sin6_scope_id;
    memcpy(addr->sin6_addr, sci->v6.sin6_addr, sizeof(addr->sin6_addr));
  }
}

static inline int sci_addr_size(uint16_t family)
{
  return family == AOSL_AF_INET6 ? sizeof(struct sci_sockaddr6) : sizeof(struct sci_sockaddr);
}

/* ------------------------------------------------------------------ */
/*  HAL API implementation                                             */
/* ------------------------------------------------------------------ */
aosl_fd_t aosl_hal_sk_socket(enum aosl_socket_domain domain,
                             enum aosl_socket_type type,
                             enum aosl_socket_proto protocol)
{
  int sci_domain = conv_domain_to_sci(domain);
  int sci_type   = conv_type_to_sci(type);
  int fd = sci_sock_socket(sci_domain, sci_type, 0, get_spreadtrum_net_id());
  return (aosl_fd_t)fd;
}

int aosl_hal_sk_bind(int sockfd, const aosl_sockaddr_t *addr)
{
  sci_addr_t sci = {0};
  conv_addr_to_sci(addr, &sci);
  int ret = sci_sock_bind(sockfd, &sci.v4, sci_addr_size(addr->sa_family));
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
#if AOSL_HAL_HAVE_EPOLL && AOSL_8910_DIRECT_WAKE
  note_loopback(sockfd, addr, 0);
#endif
  return 0;
}

int aosl_hal_sk_listen(int sockfd, int backlog)
{
  int ret = sci_sock_listen(sockfd, backlog);
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
  return 0;
}

aosl_fd_t aosl_hal_sk_accept(aosl_fd_t sockfd, aosl_sockaddr_t *addr)
{
  sci_addr_t sci = {0};
  int addr_len = sizeof(sci.ext);
  int ret = sci_sock_accept(sockfd, &sci.v4, &addr_len);
  if (ret < 0) {
    (void)aosl_hal_errno_convert(sci_sock_errno(sockfd));
    return AOSL_INVALID_FD;
  }
  if (addr) {
    conv_addr_to_aosl(&sci, addr);
  }
  return (aosl_fd_t)ret;
}

int aosl_hal_sk_connect(int sockfd, const aosl_sockaddr_t *addr)
{
  sci_addr_t sci = {0};
  conv_addr_to_sci(addr, &sci);
  int ret = sci_sock_connect(sockfd, &sci.ext, sci_addr_size(addr->sa_family));
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
#if AOSL_HAL_HAVE_EPOLL && AOSL_8910_DIRECT_WAKE
  note_loopback(sockfd, addr, 1);
#endif
  return 0;
}

int aosl_hal_sk_close(int sockfd)
{
  return sci_sock_socketclose(sockfd);
}

int aosl_hal_sk_send(int sockfd, const void *buf, size_t len, int flags)
{
  int ret = sci_sock_send(sockfd, (char *)buf, (int)len, flags);
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
  return ret;
}

int aosl_hal_sk_recv(int sockfd, void *buf, size_t len, int flags)
{
  int ret = sci_sock_recv(sockfd, (char *)buf, (int)len, flags);
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
  return ret;
}

/* The 8910 SCI UDP wrappers hard-code 16 bytes. Their tcpip.a backends
 * accept an explicit address length, needed for a 28-byte IPv6 address. */
extern int t_sendto(TCPIP_SOCKET_T fd, char *buf, int len, int flags,
                    struct sci_sockaddrext *to, int addr_len);
extern int t_recvfrom(TCPIP_SOCKET_T fd, char *buf, int len, int flags,
                      struct sci_sockaddrext *from, int *addr_len);

int aosl_hal_sk_sendto(int sockfd, const void *buffer, size_t length,
                       int flags, const aosl_sockaddr_t *dest_addr)
{
  sci_addr_t sci = {0};
  conv_addr_to_sci(dest_addr, &sci);
  int ret = t_sendto(sockfd, (char *)buffer, (int)length, flags,
                     &sci.ext, sci_addr_size(dest_addr->sa_family));
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
  return ret;
}

int aosl_hal_sk_recvfrom(int sockfd, void *buffer, size_t length,
                         int flags, aosl_sockaddr_t *src_addr)
{
  sci_addr_t sci = {0};
  /* 8910 stores the source in a sci_sockaddrext for either family. */
  int addr_len = sizeof(sci.v6);
  int ret = t_recvfrom(sockfd, (char *)buffer, (int)length, flags, &sci.ext, &addr_len);
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
  if (src_addr) {
    conv_addr_to_aosl(&sci, src_addr);
  }
  return ret;
}

int aosl_hal_sk_read(int sockfd, void *buf, size_t count)
{
#if AOSL_HAL_HAVE_EPOLL && AOSL_8910_DIRECT_WAKE
  int n = aosl_8910_wake_read(sockfd, buf, count);
  if (n >= 0) return n;
#endif
  int ret = sci_sock_recv(sockfd, (char *)buf, (int)count, 0);
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
  return ret;
}

int aosl_hal_sk_write(int sockfd, const void *buf, size_t count)
{
#if AOSL_HAL_HAVE_EPOLL && AOSL_8910_DIRECT_WAKE
  if (count == 1 && aosl_8910_wake_write(sockfd)) return 1;
#endif
  int ret = sci_sock_send(sockfd, (char *)buf, (int)count, 0);
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
  return ret;
}

int aosl_hal_sk_set_nonblock(int sockfd)
{
  int ret = sci_sock_setsockopt(sockfd, SO_NBIO, NULL);
  if (ret < 0) {
    return -1;
  }
  return 0;
}

int aosl_hal_sk_get_local_ip(aosl_sockaddr_t *addr)
{
  (void)addr;
  return -1;
}

int aosl_hal_sk_get_sockname(int sockfd, aosl_sockaddr_t *addr)
{
  sci_addr_t sci = {0};
  int err = sci_sock_getsockname(sockfd, &sci.v4);
  if (err == 0) {
    conv_addr_to_aosl(&sci, addr);
  }
  return err;
}

int aosl_hal_sk_bind_device(int sockfd, const char *if_name)
{
  (void)sockfd;
  (void)if_name;
  return 0;
}

int aosl_hal_sk_set_dscp(aosl_fd_t sockfd, enum aosl_socket_domain domain,
                         uint8_t dscp)
{
  (void)sockfd;
  (void)domain;
  (void)dscp;
  return 0;
}

extern ASYNC_GETHOSTBYNAME_CNF_SIG_T *aosl_8910_resolve(const char *name, uint32 family,
                                                        TCPIP_NETID_T netid);

int aosl_hal_gethostbyname(const char *hostname, aosl_sockaddr_t *addrs, int addr_count)
{
  TCPIP_NETID_T netid;
  uint32 family;
  intptr_t generation;
  ASYNC_GETHOSTBYNAME_CNF_SIG_T *cnf = NULL;
  const struct sci_hostent *host;
  int count = 0;

  if (!hostname || !*hostname || !addrs || addr_count <= 0) {
    return -1;
  }

  generation = dns_snapshot(&netid, &family);
  if (family == AF_UNSPEC) {
    /* Keep the original IPv4 resolver for the default configuration. */
    host = sci_gethostbyname_ext((char *)hostname, netid);
  } else {
    /* Only the asynchronous API accepts an address family on this BSP. */
    if (strlen(hostname) >= 128) {
      return -1;
    }
    cnf = aosl_8910_resolve(hostname, family, netid);
    host = cnf && !cnf->error_code ? &cnf->hostent : NULL;
  }

  /* 8910 supplies one null-terminated list of up to five addresses. */
  if (host && host->h_addr_list && generation == aosl_hal_atomic_read(&s_dns_generation) &&
      ((family == AF_INET6 && host->h_addrtype == AF_INET6 && host->h_length == 16) ||
       (family != AF_INET6 && host->h_addrtype == AF_INET && host->h_length == 4))) {
    while (count < addr_count && count < 5 && host->h_addr_list[count]) {
      aosl_sockaddr_t *addr = &addrs[count];
      memset(addr, 0, sizeof(*addr));
      if (family == AF_INET6) {
        addr->sa_family = AOSL_AF_INET6;
        memcpy(addr->sin6_addr, host->h_addr_list[count], 16);
      } else {
        addr->sa_family = AOSL_AF_INET;
        memcpy(&addr->sin_addr, host->h_addr_list[count], 4);
      }
      ++count;
    }
  }
  if (cnf) {
    SCI_FREE_SIGNAL(cnf);
  }
  /* A switch during address copying or signal release also invalidates the result. */
  return generation == aosl_hal_atomic_read(&s_dns_generation) ? count : 0;
}
