#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <ifaddrs.h>

#include "fastvideo.h"
#include "sconfig.h"
#include "smpegts.h"
#include "log.h"

#define IP_HEADER_LENGTH 20
#define UDP_HEADER_LENGTH 8

#define PROTO_UDP_SEND_RETRY_MAX 10
#define PROTO_UDP_SEND_RETRY_DELAY_MS 10
#define PROTO_UDP_MULTICAST_TTL 3
/// the stream is never sent back to the local host
#define PROTO_UDP_MULTICAST_LOOP 0

#ifdef IPV6
static const char default_addr[] = "FF02::1:FF00:56";
#else
static const char default_addr[] = "239.0.0.14";
#endif

typedef struct Proto_UDP_s Proto_UDP_t;
struct Proto_UDP_s
{
	int serverfd;
	struct sockaddr_storage dest_addr;
	socklen_t dest_size;
	size_t mtu;
};

static int proto_ismulticast(const struct sockaddr *addr)
{
	if (addr->sa_family == AF_INET)
		return IN_MULTICAST(ntohl(((const struct sockaddr_in *)addr)->sin_addr.s_addr));
	if (addr->sa_family == AF_INET6)
		return IN6_IS_ADDR_MULTICAST(&((const struct sockaddr_in6 *)addr)->sin6_addr);
	return 0;
}

static int proto_isbroadcast(const struct sockaddr *addr)
{
	if (addr->sa_family == AF_INET)
		return ntohl(((const struct sockaddr_in *)addr)->sin_addr.s_addr) > 0xff000000;
	return 0;
}

static int proto_setmulticast(int sock, struct ifaddrs *ifa, struct sockaddr *dest)
{
	int status;
	unsigned int ifindex = if_nametoindex(ifa->ifa_name);
	if (dest->sa_family == AF_INET)
	{
		// Set the outgoing interface to the selected one
		struct ip_mreqn mreq = {0};
		mreq.imr_address = ((struct sockaddr_in *)ifa->ifa_addr)->sin_addr;
		mreq.imr_ifindex = ifindex;
		status = setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, &mreq, sizeof(mreq));
		if (status != 0)
			warn("udp: not allowed to change interface %m");

		// default TTL is 1
		unsigned char ttl = PROTO_UDP_MULTICAST_TTL;
		status = setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
		if (status != 0)
			warn("udp: not allowed to set TTL %m");

		unsigned char value = PROTO_UDP_MULTICAST_LOOP;
		status = setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, &value, sizeof(value));
		if (status != 0)
			warn("udp: not allowed to set loop on data sending %m");
	}
	else
	{
		status = setsockopt(sock, IPPROTO_IPV6, IPV6_MULTICAST_IF, &ifindex, sizeof(ifindex));
		if (status != 0)
			warn("udp: not allowed to change interface %m");

		int hops = PROTO_UDP_MULTICAST_TTL;
		status = setsockopt(sock, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops));
		if (status != 0)
			warn("udp: not allowed to set hops %m");

		unsigned int value = PROTO_UDP_MULTICAST_LOOP;
		status = setsockopt(sock, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &value, sizeof(value));
		if (status != 0)
			warn("udp: not allowed to set loop on data sending %m");

		// a link-local group is only reachable through an interface
		struct sockaddr_in6 *dest6 = (struct sockaddr_in6 *)dest;
		if (IN6_IS_ADDR_MC_LINKLOCAL(&dest6->sin6_addr) && dest6->sin6_scope_id == 0)
			dest6->sin6_scope_id = ifindex;
	}
	warn("udp: multicast address on %s", ifa->ifa_name);
	return 0;
}

static int proto_bindinterface(int sock, Proto_Config_t *config, struct sockaddr *dest)
{
	int status = -1;
	int family = dest->sa_family;
	int multicast = proto_ismulticast(dest);
	struct ifaddrs *ifa_list = NULL;
	struct ifaddrs *ifa_main = NULL;
	while (status == -1)
	{
		struct sockaddr* saddr = NULL;
		socklen_t saddrlen = 0;
		if (ifa_list)
			freeifaddrs(ifa_list);
		ifa_list = NULL;
		if (getifaddrs(&ifa_list) == 0)
		{
			for (ifa_main = ifa_list; ifa_main != NULL; ifa_main = ifa_main->ifa_next)
			{
				if (ifa_main->ifa_addr == NULL)
					continue;
				if (ifa_main->ifa_addr->sa_family != family)
					continue;
				if (config->interface && strcmp(ifa_main->ifa_name, config->interface))
					continue;
				if ((ifa_main->ifa_flags & IFF_UP) == 0)
					continue;
				if (ifa_main->ifa_flags & IFF_LOOPBACK)
					continue;
				if (multicast && !(ifa_main->ifa_flags & IFF_MULTICAST))
				{
					err("udp: %s udp multicast not supported", ifa_main->ifa_name);
					continue;
				}
				saddr = ifa_main->ifa_addr;
				saddrlen = (family == AF_INET)? sizeof(struct sockaddr_in) :
						sizeof(struct sockaddr_in6);

				char host[NI_MAXHOST];
				getnameinfo(saddr, saddrlen, host, NI_MAXHOST, NULL, 0, NI_NUMERICHOST);
				dbg("udp: interface %s %s %s %d", ifa_main->ifa_name, family == AF_INET?"IPv4": family == AF_INET6?"IPv6":"???", host, sock);
				break;
			}
		}

		if (saddr != NULL)
			status = bind(sock, saddr, saddrlen);
		if (status)
		{
			err("udp: search interface %s", config->interface? config->interface: "");
			sleep(1);
		}
	}

	if (multicast)
		status = proto_setmulticast(sock, ifa_main, dest);
	else if (proto_isbroadcast(dest))
	{
		if (!(ifa_main->ifa_flags & IFF_BROADCAST))
		{
			err("udp: udp broadcast interface not supported");
			status = -1;
		}
		else
		{
			status = setsockopt(sock, SOL_SOCKET, SO_BROADCAST, (void *)&(int){ 1 }, sizeof(int));
			if (status == -1)
				err("udp: udp broadcast error %m");
		}
	}
	else
		status = 0;
	freeifaddrs(ifa_list);
	return status;
}

static void *proto_create(Proto_Config_t *config, ImageDefinition_t *definition)
{
	int sock = 0;
	size_t mtu = 1500;
	int family = 0;
	struct sockaddr_in saddr_in = {0};

	struct addrinfo hints = {0};
	struct addrinfo *result = NULL, *rp = NULL;
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_DGRAM;
	hints.ai_flags = AI_PASSIVE;
	hints.ai_protocol = IPPROTO_UDP;
	if (!config->host)
		config->host = strdup(default_addr);
	if (getaddrinfo(config->host, NULL, &hints, &result))
		err("udp: config error %m");
	rp = result;
	if (rp == NULL)
	{
		saddr_in.sin_family = AF_INET;
		inet_aton(config->host, &saddr_in.sin_addr);
		hints.ai_family = AF_INET;
		hints.ai_addr = (struct sockaddr *)&saddr_in;
		hints.ai_addrlen = sizeof(saddr_in);
		rp = &hints;
	}
	struct sockaddr_storage dest_addr = {0};
	socklen_t dest_size = rp->ai_addrlen;
	memcpy(&dest_addr, rp->ai_addr, dest_size);
	if (result)
		freeaddrinfo(result);
	if (dest_addr.ss_family == AF_INET)
		((struct sockaddr_in *)&dest_addr)->sin_port = htons(config->port);
	else
		((struct sockaddr_in6 *)&dest_addr)->sin6_port = htons(config->port);
	family = dest_addr.ss_family;

	sock = socket(family, SOCK_DGRAM, IPPROTO_UDP);
	if (sock < 0)
		return NULL;

	if (setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, (void *)&(int){ 1 }, sizeof(int))
< 0)
			warn("udp: setsockopt(SO_REUSEADDR) failed");
#ifdef SO_REUSEPORT
	if (setsockopt(sock, SOL_SOCKET, SO_REUSEPORT, (void *)&(int){ 1 }, sizeof(int))
< 0)
			warn("udp: setsockopt(SO_REUSEPORT) failed");
#endif
	int status = proto_bindinterface(sock, config, (struct sockaddr *)&dest_addr);

	if (status)
	{
		err("udp: network error %m");
		close(sock);
		return NULL;
	}

	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_addr.sa_family = family;
	if (ioctl(sock, SIOCGIFMTU, &ifr) != -1)
		mtu = ifr.ifr_mtu;
	warn("udp: udp to %s %d", config->host, config->port);

	int flags;
	flags = fcntl(sock, F_GETFL, 0);
	fcntl(sock, F_SETFL, flags | O_NONBLOCK);

	Proto_UDP_t *proto = calloc(1, sizeof(*proto));
	proto->mtu = mtu - IP_HEADER_LENGTH - UDP_HEADER_LENGTH; /// size of udp/ip header
	proto->serverfd = sock;
	proto->dest_size = dest_size;
	memcpy(&proto->dest_addr, &dest_addr, dest_size);

	return proto;
}

static int proto_connect(void *arg)
{
	Proto_UDP_t *proto = (Proto_UDP_t *)arg;
	if (proto->serverfd == -1)
		return -1;
	return 0;
}

static ssize_t proto_send(void *arg, const void *buf, size_t len, Proto_Flags_t pflags)
{
	Proto_UDP_t *proto = (Proto_UDP_t *)arg;
	ssize_t ret = -1;
	if (len == 0)
		warn("udp: send empty packet");
	int flags = MSG_NOSIGNAL;
	if (pflags & Proto_More)
		flags |= MSG_MORE;
	ret = sendto(proto->serverfd, buf, len, flags,
				(struct sockaddr *)&proto->dest_addr, proto->dest_size);
	/// the socket is non blocking, wait available space few ms
	for (int retry = 0; ret == -1 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
			retry < PROTO_UDP_SEND_RETRY_MAX; retry++)
	{
		struct pollfd pfd = { .fd = proto->serverfd, .events = POLLOUT };
		poll(&pfd, 1, PROTO_UDP_SEND_RETRY_DELAY_MS);
		ret = sendto(proto->serverfd, buf, len, flags,
					(struct sockaddr *)&proto->dest_addr, proto->dest_size);
	}
	if (ret < 0)
	{
		char host[NI_MAXHOST]= {0};
		getnameinfo((struct sockaddr *)&proto->dest_addr, proto->dest_size,
			host, NI_MAXHOST,
			NULL, 0, NI_NUMERICHOST);
		err("udp: sending on %s error %m", host);
	}

	errno = 0;
	return ret;
}

static ssize_t proto_recv(void *arg, void *buf, size_t len, Proto_Flags_t flags)
{
	Proto_UDP_t *proto = (Proto_UDP_t *)arg;
	ssize_t ret = -1;
	errno = EAGAIN;
	if (len == 0)
		return 0;
	socklen_t dest_size = proto->dest_size;
	while (ret == -1 && errno == EAGAIN)
	{
		ret =recvfrom(proto->serverfd, buf, len, flags,
					(struct sockaddr *)&proto->dest_addr, &dest_size);
	}
	if (ret < 0)
	{
		char host[NI_MAXHOST];
		getnameinfo((struct sockaddr *)&proto->dest_addr, dest_size,
			host, NI_MAXHOST,
			NULL, 0, NI_NUMERICHOST);
		err("udp: receiving on %s error %m", host);
	}

	errno = 0;
	return ret;
}

static void proto_flush(void *arg)
{
#ifdef UDP_CORK
	int value = 0;
	setsockopt(proto->serverfd, IPPROTO_UDP, UDP_CORK, &value, sizeof(value));
	int value = 1;
	setsockopt(dev->serverfd, IPPROTO_UDP, UDP_CORK, &value, sizeof(value));
#endif
}

static int proto_fd(void *arg)
{
	Proto_UDP_t *proto = (Proto_UDP_t *)arg;
	return proto->serverfd;
}

static size_t proto_mtu(void *arg)
{
	Proto_UDP_t *proto = (Proto_UDP_t *)arg;
	return proto->mtu;
}

static void proto_close(void *arg)
{
	Proto_UDP_t *proto = (Proto_UDP_t *)arg;
	shutdown(proto->serverfd, SHUT_RDWR);
	close(proto->serverfd);
}

static void proto_destroy(void *arg)
{
	Proto_UDP_t *proto = (Proto_UDP_t *)arg;
	free(proto);
}

const Proto_t proto_udp =
{
	.name = "udp",
	.create = proto_create,
	.connect = proto_connect,
	.close = proto_close,
	.mtu = proto_mtu,
	.fd = proto_fd,
	.send = proto_send,
	.recv = proto_recv,
	.flush = proto_flush,
	.destroy = proto_destroy,
};

#include <dlfcn.h>

static void __attribute__ ((constructor)) smpegts_init()
{
	fastvideo_proto_append_t _fastvideo_proto_append;
	void *hdl = dlopen(NULL, RTLD_NOW);
	_fastvideo_proto_append = dlsym(hdl, "fastvideo_proto_append");
	if (_fastvideo_proto_append)
	{
		_fastvideo_proto_append(&proto_udp);
	}
}
