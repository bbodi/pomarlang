// std/net's sockets: the parts whose structs differ by OS (addrinfo, sockaddr, timeval), behind plain calls.
// A socket is an int64_t: an fd on linux and macos, a SOCKET on windows. Failures are negative, and
// pmr_net_error gives the reason of the last one on this thread.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define NET_FAILED  (-1)
#define NET_TIMEOUT (-2)

#if defined(_MSC_VER)
static __declspec(thread) char last_error[256];
#else
static __thread char last_error[256];
#endif

#ifdef _WIN32
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
static void net_init(void) {
	static volatile LONG done = 0;
	if (InterlockedCompareExchange(&done, 1, 0) == 0) {
		WSADATA w;
		WSAStartup(MAKEWORD(2, 2), &w);
	}
}
static int sys_error(void) { return WSAGetLastError(); }
static int is_interrupted(int e) { return e == WSAEINTR; }
static int is_timeout(int e) { return e == WSAETIMEDOUT || e == WSAEWOULDBLOCK; }
static void close_sock(sock_t s) { closesocket(s); }
static void set_error(int e) {
	if (!FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, (DWORD)e, 0, last_error,
	                    sizeof last_error, NULL))
		snprintf(last_error, sizeof last_error, "socket error %d", e);
	// FormatMessage ends the text with a newline
	size_t n = strlen(last_error);
	while (n > 0 && (last_error[n - 1] == '\n' || last_error[n - 1] == '\r' || last_error[n - 1] == '.')) last_error[--n] = 0;
}
#else
typedef int sock_t;
#define BAD_SOCK (-1)
static void net_init(void) {}
static int sys_error(void) { return errno; }
static int is_interrupted(int e) { return e == EINTR; }
static int is_timeout(int e) { return e == EAGAIN || e == EWOULDBLOCK; }
static void close_sock(sock_t s) { close(s); }
static void set_error(int e) { snprintf(last_error, sizeof last_error, "%s", strerror(e)); }
#endif

// a TCP socket, not inherited by spawned programs, that does not raise SIGPIPE
static sock_t new_socket(int family) {
#ifdef SOCK_CLOEXEC
	sock_t s = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
	sock_t s = socket(family, SOCK_STREAM, 0);
#ifndef _WIN32
	if (s >= 0) fcntl(s, F_SETFD, FD_CLOEXEC);
#endif
#endif
#ifdef SO_NOSIGPIPE
	if (s != BAD_SOCK) {
		int one = 1;
		setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&one, sizeof one);
	}
#endif
	return s;
}

// small writes go out at once: a response's head and body are not held back for an ack
static void no_delay(sock_t s) {
	int one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
}

static struct addrinfo *resolve(const char *host, int64_t port, int passive) {
	char ps[16];
	snprintf(ps, sizeof ps, "%lld", (long long)port);
	struct addrinfo hints, *res = NULL;
	memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	if (passive) hints.ai_flags = AI_PASSIVE;
	int r = getaddrinfo(*host ? host : NULL, ps, &hints, &res);
	if (r != 0) {
#ifdef _WIN32
		set_error(r);
#else
		snprintf(last_error, sizeof last_error, "%s", r == EAI_SYSTEM ? strerror(errno) : gai_strerror(r));
#endif
		return NULL;
	}
	return res;
}

// a connected socket to one address, or BAD_SOCK with *e set
static sock_t connect_one(const struct sockaddr *sa, int len, int *e) {
	sock_t s = new_socket(sa->sa_family);
	if (s == BAD_SOCK) { *e = sys_error(); return BAD_SOCK; }
	int r;
	do r = connect(s, sa, len); while (r != 0 && is_interrupted(sys_error()));
	if (r == 0) {
		no_delay(s);
		return s;
	}
	*e = sys_error();
	close_sock(s);
	return BAD_SOCK;
}

/* The IPv4 addresses first: "localhost" resolves to ::1 before 127.0.0.1, and a connect that
   nobody answers costs Windows two seconds of retries. */
int64_t pmr_net_dial(const char *host, int64_t port) {
	net_init();
	struct addrinfo *res = resolve(host, port, 0);
	if (!res) return NET_FAILED;
	int e = 0;
	for (int pass = 0; pass < 2; pass++) for (struct addrinfo *a = res; a; a = a->ai_next) {
		if ((a->ai_family == AF_INET) != (pass == 0)) continue;
		sock_t s = connect_one(a->ai_addr, (int)a->ai_addrlen, &e);
		if (s != BAD_SOCK) {
			freeaddrinfo(res);
			return (int64_t)s;
		}
	}
	freeaddrinfo(res);
	set_error(e);
	return NET_FAILED;
}

// One address of host at port, IPv4 first, copied into out; its length, or NET_FAILED.
int64_t pmr_net_resolve(const char *host, int64_t port, uint8_t *out, int64_t cap) {
	net_init();
	struct addrinfo *res = resolve(host, port, 0);
	if (!res) return NET_FAILED;
	struct addrinfo *pick = NULL;
	for (struct addrinfo *a = res; a && !pick; a = a->ai_next) if (a->ai_family == AF_INET) pick = a;
	if (!pick) pick = res;
	int64_t n = (int64_t)pick->ai_addrlen;
	if (n > cap) {
		freeaddrinfo(res);
		snprintf(last_error, sizeof last_error, "address too long");
		return NET_FAILED;
	}
	memcpy(out, pick->ai_addr, (size_t)n);
	freeaddrinfo(res);
	return n;
}

// A connection to an address pmr_net_resolve gave: no lookup, so nothing is allocated.
int64_t pmr_net_connect(const uint8_t *addr, int64_t len) {
	int e = 0;
	sock_t s = connect_one((const struct sockaddr *)addr, (int)len, &e);
	if (s == BAD_SOCK) {
		set_error(e);
		return NET_FAILED;
	}
	return (int64_t)s;
}

int64_t pmr_net_listen(const char *host, int64_t port) {
	net_init();
	struct addrinfo *res = resolve(host, port, 1);
	if (!res) return NET_FAILED;
	int e = 0;
	for (struct addrinfo *a = res; a; a = a->ai_next) {
		sock_t s = new_socket(a->ai_family);
		if (s == BAD_SOCK) { e = sys_error(); continue; }
#ifndef _WIN32
		// windows' SO_REUSEADDR lets another program take the port: there the default is right
		int one = 1;
		setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
		if (bind(s, a->ai_addr, (int)a->ai_addrlen) == 0 && listen(s, 128) == 0) {
			freeaddrinfo(res);
			return (int64_t)s;
		}
		e = sys_error();
		close_sock(s);
	}
	freeaddrinfo(res);
	set_error(e);
	return NET_FAILED;
}

// the address as text: 1.2.3.4:80, [::1]:80
static void addr_text(struct sockaddr *sa, socklen_t n, char *out, int64_t cap) {
	char h[64] = "?", p[16] = "0";
	getnameinfo(sa, n, h, sizeof h, p, sizeof p, NI_NUMERICHOST | NI_NUMERICSERV);
	if (sa->sa_family == AF_INET6) snprintf(out, (size_t)cap, "[%s]:%s", h, p);
	else snprintf(out, (size_t)cap, "%s:%s", h, p);
}

// a connection from l; peer gets the other side's address, nul-ended
int64_t pmr_net_accept(int64_t l, char *peer, int64_t cap) {
	for (;;) {
		struct sockaddr_storage sa;
		socklen_t n = sizeof sa;
		sock_t s = accept((sock_t)l, (struct sockaddr *)&sa, &n);
		if (s == BAD_SOCK) {
			int e = sys_error();
			if (is_interrupted(e)) continue;
#ifdef ECONNABORTED
			if (e == ECONNABORTED) continue;   // the client left before it was accepted
#endif
			set_error(e);
			return NET_FAILED;
		}
#ifndef _WIN32
		fcntl(s, F_SETFD, FD_CLOEXEC);
#endif
#ifdef SO_NOSIGPIPE
		int one = 1;
		setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
		no_delay(s);
		addr_text((struct sockaddr *)&sa, n, peer, cap);
		return (int64_t)s;
	}
}

// the port l listens on: the one the OS picked for port 0
int64_t pmr_net_local_port(int64_t l) {
	struct sockaddr_storage sa;
	socklen_t n = sizeof sa;
	if (getsockname((sock_t)l, (struct sockaddr *)&sa, &n) != 0) return 0;
	if (sa.ss_family == AF_INET6) return ntohs(((struct sockaddr_in6 *)&sa)->sin6_port);
	return ntohs(((struct sockaddr_in *)&sa)->sin_port);
}

// up to n bytes; 0 when the other side has finished sending
int64_t pmr_net_read(int64_t s, uint8_t *buf, int64_t n) {
	if (n > 0x40000000) n = 0x40000000;
	for (;;) {
		int64_t r = recv((sock_t)s, (char *)buf, (int)n, 0);
		if (r >= 0) return r;
		int e = sys_error();
		if (is_interrupted(e)) continue;
		if (is_timeout(e)) return NET_TIMEOUT;
		set_error(e);
		return NET_FAILED;
	}
}

// all n bytes, or a failure
int64_t pmr_net_write(int64_t s, const uint8_t *buf, int64_t n) {
#ifdef MSG_NOSIGNAL
	int flags = MSG_NOSIGNAL;
#else
	int flags = 0;
#endif
	while (n > 0) {
		int chunk = n > 0x40000000 ? 0x40000000 : (int)n;
		int64_t r = send((sock_t)s, (const char *)buf, chunk, flags);
		if (r < 0) {
			int e = sys_error();
			if (is_interrupted(e)) continue;
			if (is_timeout(e)) return NET_TIMEOUT;
			set_error(e);
			return NET_FAILED;
		}
		buf += r;
		n -= r;
	}
	return 0;
}

// reads and writes that wait longer than ms give NET_TIMEOUT; 0 waits forever
void pmr_net_timeout(int64_t s, int64_t ms) {
#ifdef _WIN32
	DWORD t = (DWORD)ms;
#else
	struct timeval t;
	t.tv_sec = (time_t)(ms / 1000);
	t.tv_usec = (suseconds_t)((ms % 1000) * 1000);
#endif
	setsockopt((sock_t)s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&t, sizeof t);
	setsockopt((sock_t)s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&t, sizeof t);
}

// no more writes: the other side reads the end, reads here still work
void pmr_net_shutdown_write(int64_t s) {
#ifdef _WIN32
	shutdown((sock_t)s, SD_SEND);
#else
	shutdown((sock_t)s, SHUT_WR);
#endif
}

void pmr_net_close(int64_t s) { close_sock((sock_t)s); }

// the reason of the last failure on this thread, nul-ended
const char *pmr_net_error(void) { return last_error; }
