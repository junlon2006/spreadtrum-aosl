#include <DAPS/export/inc/tcpip6/socket_types.h>
#include <DAPS/export/inc/tcpip6/socket_api.h>
#include <DAPS/export/inc/IN_Message.h>
#include <RTOS/export/inc/os_api.h>
#include <RTOS/export/inc/sci_api.h>
#include <string.h>

#include <hal/aosl_hal_errno.h>
#include <hal/aosl_hal_socket.h>
#include <hal/aosl_hal_atomic.h>
#include <hal/aosl_spreadtrum_net.h>

#if AOSL_HAL_HAVE_EPOLL && AOSL_T117_DIRECT_WAKE

/* The EPOLL backend confirms the pair when the MPQ registers its reader. */
extern void aosl_t117_wake_endpoint(int fd, uint16_t port, int writer);
extern int aosl_t117_wake_write(int fd);
extern int aosl_t117_wake_read(int fd, void *buf, size_t count);

static void note_loopback(int fd, const aosl_sockaddr_t *addr, int writer)
{
  /* sin_addr is already in network byte order. */
  static const uint8_t loopback[4] = {127, 0, 0, 1};
  if (addr->sa_family == AOSL_AF_INET && addr->sa_port &&
      memcmp(&addr->sin_addr, loopback, sizeof(loopback)) == 0) {
    aosl_t117_wake_endpoint(fd, addr->sa_port, writer);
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
/*  SCI uses struct sci_sockaddrext universally.  For IPv4 the first   */
/*  two bytes are AF_INET + port, then 4 bytes IP;  for IPv6 the       */
/*  sa_data area contains a full struct sci_sockaddr6.                 */
/* ------------------------------------------------------------------ */

/* aosl_sockaddr_t -> sci_sockaddrext */
static inline void conv_addr_to_sci(const aosl_sockaddr_t *ah_addr,
                                    struct sci_sockaddrext *ext)
{
  memset(ext, 0, sizeof(*ext));

  switch (ah_addr->sa_family) {
    case AOSL_AF_INET: {
      struct sci_sockaddr *sci = (struct sci_sockaddr *)ext;
      sci->family = AF_INET;
      sci->port   = ah_addr->sa_port;
      sci->ip_addr = ah_addr->sin_addr;
      break;
    }
    case AOSL_AF_INET6: {
      ext->sa_family = AF_INET6;
      {
        struct sci_sockaddr6 *v6 = (struct sci_sockaddr6 *)ext;
        v6->sin6_family   = AF_INET6;
        v6->sin6_port     = ah_addr->sa_port;
        v6->sin6_flowinfo = ah_addr->sin6_flowinfo;
        v6->sin6_scope_id = ah_addr->sin6_scope_id;
        memcpy(&v6->sin6_addr, &ah_addr->sin6_addr, 16);
      }
      break;
    }
    default:
      break;
  }
}

/* sci_sockaddrext -> aosl_sockaddr_t */
static inline void conv_addr_to_aosl(const struct sci_sockaddrext *ext,
                                     aosl_sockaddr_t *ah_addr)
{
  memset(ah_addr, 0, sizeof(*ah_addr));

  switch (ext->sa_family) {
    case AF_INET: {
      const struct sci_sockaddr *sci = (const struct sci_sockaddr *)ext;
      ah_addr->sa_family = AOSL_AF_INET;
      ah_addr->sa_port   = sci->port;
      ah_addr->sin_addr  = sci->ip_addr;
      break;
    }
    case AF_INET6: {
      const struct sci_sockaddr6 *v6 = (const struct sci_sockaddr6 *)ext;
      ah_addr->sa_family = AOSL_AF_INET6;
      ah_addr->sa_port   = v6->sin6_port;
      ah_addr->sin6_flowinfo = v6->sin6_flowinfo;
      ah_addr->sin6_scope_id = v6->sin6_scope_id;
      memcpy(&ah_addr->sin6_addr, &v6->sin6_addr, 16);
      break;
    }
    default:
      break;
  }
}

/* Return the SCI address size for a given sa_family */
static inline int sci_addr_size(uint16_t sa_family)
{
  switch (sa_family) {
    case AOSL_AF_INET6:
      return sizeof(struct sci_sockaddr6);
    default:
      return sizeof(struct sci_sockaddr);   /* covers IPv4 */
  }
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
  int fd = sci_sock_socket(sci_domain, sci_type, conv_proto_to_sci(protocol),
                           get_spreadtrum_net_id());
  return (aosl_fd_t)fd;
}

int aosl_hal_sk_bind(int sockfd, const aosl_sockaddr_t *addr)
{
  struct sci_sockaddrext ext = {0};
  conv_addr_to_sci(addr, &ext);
  int ret = sci_sock_bind(sockfd, &ext, sci_addr_size(addr->sa_family));
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
#if AOSL_HAL_HAVE_EPOLL && AOSL_T117_DIRECT_WAKE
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
  struct sci_sockaddrext ext = {0};
  int addr_len = sizeof(ext);
  int ret = sci_sock_accept(sockfd, &ext, &addr_len);
  if (ret < 0) {
    (void)aosl_hal_errno_convert(sci_sock_errno(sockfd));
    return AOSL_INVALID_FD;
  }
  if (addr) {
    conv_addr_to_aosl(&ext, addr);
  }
  return (aosl_fd_t)ret;
}

int aosl_hal_sk_connect(int sockfd, const aosl_sockaddr_t *addr)
{
  struct sci_sockaddrext ext = {0};
  conv_addr_to_sci(addr, &ext);
  int ret = sci_sock_connect(sockfd, &ext, sci_addr_size(addr->sa_family));
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
#if AOSL_HAL_HAVE_EPOLL && AOSL_T117_DIRECT_WAKE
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

int aosl_hal_sk_sendto(int sockfd, const void *buffer, size_t length,
                       int flags, const aosl_sockaddr_t *dest_addr)
{
  struct sci_sockaddrext ext = {0};
  conv_addr_to_sci(dest_addr, &ext);
  int ret = sci_sock_sendto(sockfd, (char *)buffer, (int)length,
                            flags, &ext);
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
  return ret;
}

int aosl_hal_sk_recvfrom(int sockfd, void *buffer, size_t length,
                         int flags, aosl_sockaddr_t *src_addr)
{
  struct sci_sockaddrext ext = {0};
  int ret = sci_sock_recvfrom(sockfd, (char *)buffer, (int)length,
                              flags, &ext);
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
  if (src_addr) {
    conv_addr_to_aosl(&ext, src_addr);
  }
  return ret;
}

int aosl_hal_sk_read(int sockfd, void *buf, size_t count)
{
#if AOSL_HAL_HAVE_EPOLL && AOSL_T117_DIRECT_WAKE
  int n = aosl_t117_wake_read(sockfd, buf, count);
  if (n >= 0) {
    return n;
  }
#endif
  int ret = sci_sock_recv(sockfd, (char *)buf, (int)count, 0);
  if (ret < 0) {
    return aosl_hal_errno_convert(sci_sock_errno(sockfd));
  }
  return ret;
}

int aosl_hal_sk_write(int sockfd, const void *buf, size_t count)
{
#if AOSL_HAL_HAVE_EPOLL && AOSL_T117_DIRECT_WAKE
  if (count == 1 && aosl_t117_wake_write(sockfd)) {
    return 1;
  }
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
  struct sci_sockaddrext ext = {0};
  int err = sci_sock_getsockname(sockfd, &ext);
  if (err == 0) {
    conv_addr_to_aosl(&ext, addr);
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

extern ASYNC_GETHOSTBYNAME_CNF_SIG_T *aosl_t117_resolve(const char *name, uint32 family,
                                                        TCPIP_NETID_T netid);

int aosl_hal_gethostbyname(const char *hostname, aosl_sockaddr_t *addrs, int addr_count)
{
  ASYNC_GETHOSTBYNAME_CNF_SIG_T *cnf;
  TCPIP_NETID_T netid;
  uint32 family;
  intptr_t generation;
  int count = 0;
  int i;

  /* The T117 asynchronous resolver copies at most 127 bytes of the name. */
  if (!hostname || !*hostname || strlen(hostname) >= 128 || !addrs || addr_count <= 0) {
    return -1;
  }

  generation = dns_snapshot(&netid, &family);
  cnf = aosl_t117_resolve(hostname, family, netid);
  if (!cnf) {
    return 0;
  }
  if (cnf->error_code == 0 && generation == aosl_hal_atomic_read(&s_dns_generation)) {
    /* T117 provides two counted lists, not a null-terminated list shared
     * between families. Copy before releasing the owning signal. */
    const struct sci_hostent *host = &cnf->hostent;
    if (family != AF_INET6 && host->h_addr_list) {
      for (i = 0; i < host->h_cntv4 && count < addr_count; ++i) {
        if (host->h_addr_list[i]) {
          aosl_sockaddr_t *addr = &addrs[count++];
          memset(addr, 0, sizeof(*addr));
          addr->sa_family = AOSL_AF_INET;
          memcpy(&addr->sin_addr, host->h_addr_list[i], 4);
        }
      }
    }
    if (family != AF_INET && host->h_addr6_list) {
      for (i = 0; i < host->h_cntv6 && count < addr_count; ++i) {
        if (host->h_addr6_list[i]) {
          aosl_sockaddr_t *addr = &addrs[count++];
          memset(addr, 0, sizeof(*addr));
          addr->sa_family = AOSL_AF_INET6;
          memcpy(&addr->sin6_addr, host->h_addr6_list[i], 16);
        }
      }
    }
  }
  SCI_FREE_SIGNAL(cnf);
  /* A switch during address copying or signal release also invalidates the result. */
  return generation == aosl_hal_atomic_read(&s_dns_generation) ? count : 0;
}
