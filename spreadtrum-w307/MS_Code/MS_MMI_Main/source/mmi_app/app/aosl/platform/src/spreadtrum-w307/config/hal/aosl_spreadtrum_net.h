#ifndef AOSL_SPREADTRUM_NET_H
#define AOSL_SPREADTRUM_NET_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Discard outstanding DNS results on a bearer change, even when the ID is reused. */
void aosl_spreadtrum_invalidate_dns(void);

/* Select the PDP context for subsequent DNS lookups and sockets. Zero restores the system default. */
void aosl_spreadtrum_set_net_id(uint32_t net_id);

/* Select the address family for the next RTC session, before starting its workers. */
void aosl_spreadtrum_set_dns_family(int ipv6_only, int domain_limit);

#ifdef __cplusplus
}
#endif
#endif
