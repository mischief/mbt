// SPDX-License-Identifier: ISC
/*
 * pcp.c — PCP client (RFC 6887) for NAT port mapping
 *
 * Sends MAP requests to the gateway, handles retransmit + renewal.
 * Supports IPv4 and IPv6. Single mapping per instance.
 */
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>

#if defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__APPLE__)
#include <sys/sysctl.h>
#include <net/route.h>

#define ROUNDUP(a) \
	((a) > 0 ? (1 + (((a) - 1) | (sizeof(long) - 1))) : sizeof(long))
#endif
#include <stdio.h>

#include "mbt/pcp.h"
#include "mbt/event.h"
#include "mbt/log.h"
#include "internal.h"
#include "backoff.h"
#include "banned.h"

struct mbt_ev_io;
struct mbt_ev_timer;

#define PCP_PORT 5351
#define PCP_VERSION 2
#define PCP_OPCODE_MAP 1
#define PCP_RESULT_SUCCESS 0

/* RFC 6887 retransmit timers */
#define PCP_IRT_USEC (3 * 1000000ULL)
#define PCP_MRT_USEC (1024 * 1000000ULL)
#define PCP_MAX_RETRANSMITS 10

struct mbt_pcp {
	struct mbt_ev *ev;
	int fd;
	struct mbt_ev_io *io;
	struct mbt_ev_timer *timer;
	struct sockaddr_storage gateway;

	/* Mapping state */
	uint8_t protocol;
	uint16_t internal_port;
	uint32_t requested_lifetime;
	uint8_t nonce[12];
	uint8_t client_addr[16]; /* IPv4-mapped or IPv6 */
	int is_ipv6;

	/* Assigned */
	char external_addr[INET6_ADDRSTRLEN];
	uint16_t external_port;
	uint32_t assigned_lifetime;

	/* Retransmit state */
	struct mbt_backoff retransmit;
	int awaiting_response;
	int last_result;           /* PCP result of the last reply, -1 before one */

	mbt_pcp_cb cb;
	void *cb_arg;
};

/* Encode client address as IPv4-mapped IPv6 (::ffff:a.b.c.d) */
static void
encode_client_addr(struct mbt_pcp *p)
{
	memset(p->client_addr, 0, 16);
	if (p->is_ipv6) {
		struct sockaddr_in6 local;
		socklen_t len = sizeof(local);
		getsockname(p->fd, (struct sockaddr *)&local, &len);
		memcpy(p->client_addr, &local.sin6_addr, 16);
	} else {
		struct sockaddr_in local;
		socklen_t len = sizeof(local);
		getsockname(p->fd, (struct sockaddr *)&local, &len);
		/* IPv4-mapped: ::ffff:x.x.x.x */
		p->client_addr[10] = 0xff;
		p->client_addr[11] = 0xff;
		memcpy(p->client_addr + 12, &local.sin_addr, 4);
	}
}

static int
send_map_request(struct mbt_pcp *p)
{
	uint8_t pkt[60];
	memset(pkt, 0, sizeof(pkt));

	/* Common header (24 bytes) */
	pkt[0] = PCP_VERSION;
	pkt[1] = PCP_OPCODE_MAP; /* R=0, Opcode=1 */
	/* pkt[2..3] reserved */
	uint32_t lt = htonl(p->requested_lifetime);
	memcpy(pkt + 4, &lt, 4);
	memcpy(pkt + 8, p->client_addr, 16);

	/* MAP opcode data (36 bytes at offset 24) */
	memcpy(pkt + 24, p->nonce, 12);          /* Mapping Nonce */
	pkt[36] = p->protocol;                     /* Protocol */
	/* pkt[37..39] reserved */
	uint16_t iport = htons(p->internal_port);
	memcpy(pkt + 40, &iport, 2);              /* Internal Port */
	uint16_t eport = htons(p->external_port);  /* Suggested External Port */
	memcpy(pkt + 42, &eport, 2);
	/* pkt[44..59] Suggested External IP (zeros = any) */
	if (p->external_addr[0]) {
		uint8_t addr[16] = {0};
		if (inet_pton(AF_INET, p->external_addr, addr + 12) > 0) {
			addr[10] = 0xff; addr[11] = 0xff;
			memcpy(pkt + 44, addr, 16);
		} else {
			inet_pton(AF_INET6, p->external_addr, addr);
			memcpy(pkt + 44, addr, 16);
		}
	}

	ssize_t rv = send(p->fd, pkt, 60, 0);
	return rv < 0 ? -errno : 0;
}

static void
pcp_recv(struct mbt_ev_io *io, int fd, uint32_t events, void *v)
{
	struct mbt_pcp *p = v;
	uint8_t pkt[256];
	(void)io; (void)events;

	ssize_t n = recv(fd, pkt, sizeof(pkt), 0);
	if (n < 60) return;

	/* Validate response */
	if (pkt[0] != PCP_VERSION) return;
	if (!(pkt[1] & 0x80)) return; /* R bit must be 1 */
	if ((pkt[1] & 0x7f) != PCP_OPCODE_MAP) return;

	uint8_t result = pkt[3];
	uint32_t lifetime;
	memcpy(&lifetime, pkt + 4, 4);
	lifetime = ntohl(lifetime);

	/* Validate nonce */
	if (memcmp(pkt + 24, p->nonce, 12) != 0) return;
	p->last_result = result;

	if (result != PCP_RESULT_SUCCESS) {
		mbt_log_warn(MBT_LOG_SESSION, "PCP MAP failed: result=%d", result);
		return;
	}

	/* Lifetime 0: there is no mapping. A renewal at once would loop. */
	if (lifetime == 0) {
		p->external_port = 0;
		p->external_addr[0] = '\0';
		return;
	}

	/* Extract assigned external port and address */
	uint16_t aport;
	memcpy(&aport, pkt + 42, 2);
	p->external_port = ntohs(aport);
	/* Cap lifetime to 24 hours (RFC 6887 Section 15) */
	if (lifetime > 86400) lifetime = 86400;
	p->assigned_lifetime = lifetime;

	/* Validate external port */
	if (p->external_port == 0) {
		mbt_log_warn(MBT_LOG_SESSION, "PCP: server returned port 0");
		return;
	}

	/* Decode external IP (offset 44, 128 bits) */
	uint8_t *eip = pkt + 44;
	if (eip[0] == 0 && eip[1] == 0 && eip[10] == 0xff && eip[11] == 0xff) {
		/* IPv4-mapped */
		inet_ntop(AF_INET, eip + 12, p->external_addr, sizeof(p->external_addr));
	} else {
		inet_ntop(AF_INET6, eip, p->external_addr, sizeof(p->external_addr));
	}

	p->awaiting_response = 0;
	mbt_backoff_reset(&p->retransmit);

	mbt_log_info(MBT_LOG_SESSION, "PCP: mapped %s:%hu (lifetime %us)",
	             p->external_addr, p->external_port, lifetime);

	if (p->cb)
		p->cb(p->external_addr, p->external_port, lifetime, p->cb_arg);

	/* Schedule renewal at 1/2 to 5/8 of lifetime */
	/* The jitter is in ms: 1/8 of the lifetime in usec does not fit 32 bits. */
	uint64_t renew_usec = ((uint64_t)lifetime * 1000000ULL) / 2 +
	                       (uint64_t)arc4random_uniform(lifetime * 1000 / 8 + 1) * 1000;
	mbt_ev_timer_mod(p->timer, renew_usec);
}

static void
pcp_timer_cb(struct mbt_ev_timer *timer, void *v)
{
	struct mbt_pcp *p = v;

	send_map_request(p);

	if (p->awaiting_response) {
		if (p->retransmit.attempts > PCP_MAX_RETRANSMITS) {
			mbt_log_warn(MBT_LOG_SESSION, "PCP: no response after %u retries, giving up",
			             p->retransmit.attempts);
			p->awaiting_response = 0;
			return; /* stop retransmitting, timer won't re-arm */
		}
	} else {
		/* First send or renewal */
		mbt_backoff_reset(&p->retransmit);
		p->awaiting_response = 1;
	}

	mbt_ev_timer_mod(timer, mbt_backoff_next(&p->retransmit));
}

/* --- Public API --- */

int
mbt_pcp_new(struct mbt_pcp **out, struct mbt_ev *ev, const char *gateway)
{
	struct mbt_pcp *p = calloc(1, sizeof(*p));
	if (!p) return -ENOMEM;
	p->ev = ev;
	mbt_backoff_init(&p->retransmit, PCP_IRT_USEC, PCP_MRT_USEC, 200, 10);
	p->last_result = -1;

	/* Determine gateway address */
	if (gateway && inet_pton(AF_INET6, gateway, &((struct sockaddr_in6 *)&p->gateway)->sin6_addr) > 0) {
		p->is_ipv6 = 1;
		p->gateway.ss_family = AF_INET6;
		((struct sockaddr_in6 *)&p->gateway)->sin6_port = htons(PCP_PORT);
	} else if (gateway && inet_pton(AF_INET, gateway, &((struct sockaddr_in *)&p->gateway)->sin_addr) > 0) {
		p->gateway.ss_family = AF_INET;
		((struct sockaddr_in *)&p->gateway)->sin_port = htons(PCP_PORT);
	} else {
		/* Auto-detect default gateway */
#ifdef __linux__
		uint32_t gw = 0;
		FILE *fp = fopen("/proc/net/route", "r");
		if (fp) {
			char line[256];
			while (fgets(line, sizeof(line), fp)) {
				char iface[32];
				unsigned dest, gwaddr;
				if (sscanf(line, "%31s %x %x", iface, &dest, &gwaddr) == 3) {
					if (dest == 0 && gwaddr != 0) { gw = gwaddr; break; }
				}
			}
			fclose(fp);
		}
		if (gw == 0) { free(p); return -ENOENT; }
		p->gateway.ss_family = AF_INET;
		((struct sockaddr_in *)&p->gateway)->sin_port = htons(PCP_PORT);
		((struct sockaddr_in *)&p->gateway)->sin_addr.s_addr = gw;
#elif defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__APPLE__)
		/* BSD: use sysctl routing table to find default gateway */
		uint32_t gw = 0;
		int mib[7] = { CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_DUMP, 0, 0 };
		size_t buflen = 0;
		if (sysctl(mib, 7, NULL, &buflen, NULL, 0) == 0 && buflen > 0) {
			char *buf = malloc(buflen);
			if (buf && sysctl(mib, 7, buf, &buflen, NULL, 0) == 0) {
				char *next, *limit = buf + buflen;
				for (next = buf; next < limit;) {
					struct rt_msghdr *rtm = (struct rt_msghdr *)next;
					if (rtm->rtm_msglen == 0) break;
					next += rtm->rtm_msglen;
					if (rtm->rtm_version != RTM_VERSION) continue;
					if (!(rtm->rtm_flags & RTF_GATEWAY)) continue;
					if (!(rtm->rtm_addrs & RTA_DST)) continue;
					if (!(rtm->rtm_addrs & RTA_GATEWAY)) continue;
					struct sockaddr *sa = (struct sockaddr *)((char *)rtm + sizeof(struct rt_msghdr));
					/* Skip if destination is not 0.0.0.0 */
					if (sa->sa_family != AF_INET) continue;
					if (((struct sockaddr_in *)sa)->sin_addr.s_addr != 0) continue;
					/* Advance past DST to GATEWAY */
					sa = (struct sockaddr *)((char *)sa + ROUNDUP(sa->sa_len));
					if (sa->sa_family == AF_INET) {
						gw = ((struct sockaddr_in *)sa)->sin_addr.s_addr;
						break;
					}
				}
			}
			free(buf);
		}
		if (gw == 0) { free(p); return -ENOENT; }
		p->gateway.ss_family = AF_INET;
		((struct sockaddr_in *)&p->gateway)->sin_port = htons(PCP_PORT);
		((struct sockaddr_in *)&p->gateway)->sin_addr.s_addr = gw;
#else
		/* No gateway auto-detection on this platform */
		free(p);
		return -ENOENT;
#endif
	}

	int af = p->is_ipv6 ? AF_INET6 : AF_INET;
	p->fd = socket(af, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (p->fd < 0) { free(p); return -errno; }

	/* Connect to gateway so getsockname works */
	connect(p->fd, (struct sockaddr *)&p->gateway,
	        p->is_ipv6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in));
	encode_client_addr(p);

	int rv = mbt_ev_io_new(ev, &p->io, p->fd, MBT_EV_READ, pcp_recv, p);
	if (rv < 0) { close(p->fd); free(p); return rv; }

	/* Generate random nonce */
	arc4random_buf(p->nonce, 12);

	*out = p;
	return 0;
}

void
mbt_pcp_free(struct mbt_pcp *p)
{
	if (!p) return;
	/* Send unmap (lifetime=0) */
	if (p->external_port) {
		p->requested_lifetime = 0;
		send_map_request(p);
	}
	if (p->timer) mbt_ev_timer_free(p->timer);
	if (p->io) mbt_ev_io_free(p->io);
	if (p->fd >= 0) close(p->fd);
	free(p);
}

int
mbt_pcp_map(struct mbt_pcp *p, uint8_t protocol, uint16_t internal_port,
            uint32_t lifetime, mbt_pcp_cb cb, void *arg)
{
	p->protocol = protocol;
	p->internal_port = internal_port;
	p->requested_lifetime = lifetime;
	p->cb = cb;
	p->cb_arg = arg;
	p->awaiting_response = 0;
	mbt_backoff_reset(&p->retransmit);

	/* Start immediately */
	if (!p->timer)
		mbt_ev_timer_new(p->ev, &p->timer, 0, pcp_timer_cb, p);
	else
		mbt_ev_timer_mod(p->timer, 0);

	return 0;
}

int
mbt_pcp_unmap(struct mbt_pcp *p, uint8_t protocol, uint16_t internal_port)
{
	p->protocol = protocol;
	p->internal_port = internal_port;
	p->requested_lifetime = 0;
	send_map_request(p);
	p->external_port = 0;
	p->external_addr[0] = '\0';
	return 0;
}

const char *mbt_pcp_external_addr(struct mbt_pcp *p) { return p->external_addr[0] ? p->external_addr : NULL; }
uint16_t mbt_pcp_external_port(struct mbt_pcp *p) { return p->external_port; }

int
mbt_pcp_gateway(struct mbt_pcp *p, char *buf, size_t len)
{
	const void *a = p->gateway.ss_family == AF_INET6 ?
	    (const void *)&((const struct sockaddr_in6 *)&p->gateway)->sin6_addr :
	    (const void *)&((const struct sockaddr_in *)&p->gateway)->sin_addr;

	if (inet_ntop(p->gateway.ss_family, a, buf, (socklen_t)len) == NULL)
		return -errno;
	return 0;
}

int
mbt_pcp_last_result(struct mbt_pcp *p)
{
	return p->last_result;
}
