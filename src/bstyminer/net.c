/* net.c - minimal TCP (and optional TLS via OpenSSL, build with TLS=1). */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
#define sock_err() WSAGetLastError()
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define sock_close close
#define sock_err() errno
#endif

#ifdef BSTY_WITH_TLS
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#endif

struct net_conn {
	sock_t s;
#ifdef BSTY_WITH_TLS
	SSL_CTX *ctx;
	SSL *ssl;
#endif
	int tls;
};

int net_tls_available(void)
{
#ifdef BSTY_WITH_TLS
	return 1;
#else
	return 0;
#endif
}

int net_global_init(void)
{
#ifdef _WIN32
	WSADATA w;
	if (WSAStartup(MAKEWORD(2, 2), &w))
		return -1;
#else
	/* writes to a closed socket must not kill the process */
	signal(SIGPIPE, SIG_IGN);
#endif
#ifdef BSTY_WITH_TLS
	SSL_library_init();
	SSL_load_error_strings();
#endif
	return 0;
}

static void set_nonblock(sock_t s, int on)
{
#ifdef _WIN32
	u_long m = on ? 1 : 0;
	ioctlsocket(s, FIONBIO, &m);
#else
	int fl = fcntl(s, F_GETFL, 0);
	fcntl(s, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
#endif
}

static int wait_sock(sock_t s, int for_write, int timeout_ms)
{
	fd_set fs, es;
	struct timeval tv;
	int r;
	FD_ZERO(&fs);
	FD_ZERO(&es);
	FD_SET(s, &fs);
	FD_SET(s, &es);
	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000) * 1000;
	r = select((int)s + 1, for_write ? NULL : &fs, for_write ? &fs : NULL,
	    &es, &tv);
	if (r < 0)
		return -1;
	if (r == 0)
		return 0;
	if (FD_ISSET(s, &es) && !FD_ISSET(s, &fs))
		return -1;
	return 1;
}

net_conn_t *net_connect(const char *host, int port, int use_tls,
    int tls_verify, int timeout_s, char *err, size_t errlen)
{
	struct addrinfo hints, *res = NULL, *ai;
	char portstr[16];
	sock_t s = BAD_SOCK;
	net_conn_t *c;
	int rc;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	snprintf(portstr, sizeof(portstr), "%d", port);
	rc = getaddrinfo(host, portstr, &hints, &res);
	if (rc) {
		snprintf(err, errlen, "cannot resolve %s: %s", host,
#ifdef _WIN32
		    "getaddrinfo failed"
#else
		    gai_strerror(rc)
#endif
		);
		return NULL;
	}
	snprintf(err, errlen, "connection to %s:%d failed", host, port);
	for (ai = res; ai; ai = ai->ai_next) {
		int so_err = 0;
		socklen_t sl = sizeof(so_err);
		s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (s == BAD_SOCK)
			continue;
		set_nonblock(s, 1);
		rc = connect(s, ai->ai_addr, (int)ai->ai_addrlen);
		if (rc != 0) {
#ifdef _WIN32
			int e = WSAGetLastError();
			int inprog = (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS);
#else
			int inprog = (errno == EINPROGRESS);
#endif
			if (!inprog || wait_sock(s, 1, timeout_s * 1000) != 1 ||
			    getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&so_err, &sl) ||
			    so_err) {
				sock_close(s);
				s = BAD_SOCK;
				continue;
			}
		}
		set_nonblock(s, 0);
		break;
	}
	freeaddrinfo(res);
	if (s == BAD_SOCK)
		return NULL;
	{
		int one = 1;
		setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
		setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, (const char *)&one, sizeof(one));
	}

	c = (net_conn_t *)calloc(1, sizeof(*c));
	if (!c) {
		sock_close(s);
		return NULL;
	}
	c->s = s;
	c->tls = use_tls;
	if (use_tls) {
#ifdef BSTY_WITH_TLS
		c->ctx = SSL_CTX_new(SSLv23_client_method());
		if (!c->ctx)
			goto tls_fail;
		SSL_CTX_set_options(c->ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3);
		if (tls_verify) {
			SSL_CTX_set_default_verify_paths(c->ctx);
			SSL_CTX_set_verify(c->ctx, SSL_VERIFY_PEER, NULL);
		}
		c->ssl = SSL_new(c->ctx);
		if (!c->ssl)
			goto tls_fail;
		SSL_set_tlsext_host_name(c->ssl, host);
		if (tls_verify) {
			X509_VERIFY_PARAM *vp = SSL_get0_param(c->ssl);
			X509_VERIFY_PARAM_set1_host(vp, host, 0);
		}
		SSL_set_fd(c->ssl, (int)s);
		if (SSL_connect(c->ssl) != 1) {
			unsigned long e = ERR_get_error();
			snprintf(err, errlen, "TLS handshake with %s:%d failed: %s",
			    host, port, e ? ERR_error_string(e, NULL) : "unknown");
			net_close(c);
			return NULL;
		}
		return c;
tls_fail:
		snprintf(err, errlen, "TLS setup failed");
		net_close(c);
		return NULL;
#else
		(void)tls_verify;
		snprintf(err, errlen,
		    "stratum+ssl needs a TLS build (make TLS=1 / -DBSTY_TLS=ON)");
		net_close(c);
		return NULL;
#endif
	}
	return c;
}

int net_send_all(net_conn_t *c, const char *buf, size_t len)
{
	while (len) {
		int n;
#ifdef BSTY_WITH_TLS
		if (c->tls) {
			n = SSL_write(c->ssl, buf, (int)len);
			if (n <= 0)
				return -1;
		} else
#endif
		{
			if (wait_sock(c->s, 1, 30000) != 1)
				return -1;
			n = (int)send(c->s, buf, (int)len, 0);
			if (n <= 0)
				return -1;
		}
		buf += n;
		len -= (size_t)n;
	}
	return 0;
}

int net_wait_readable(net_conn_t *c, int timeout_ms)
{
#ifdef BSTY_WITH_TLS
	if (c->tls && SSL_pending(c->ssl) > 0)
		return 1;
#endif
	return wait_sock(c->s, 0, timeout_ms);
}

int net_recv(net_conn_t *c, char *buf, size_t len)
{
#ifdef BSTY_WITH_TLS
	if (c->tls) {
		int n = SSL_read(c->ssl, buf, (int)len);
		if (n > 0)
			return n;
		switch (SSL_get_error(c->ssl, n)) {
		case SSL_ERROR_WANT_READ:
		case SSL_ERROR_WANT_WRITE:
			return -2;
		case SSL_ERROR_ZERO_RETURN:
			return 0;
		default:
			return -1;
		}
	}
#endif
	{
		int n = (int)recv(c->s, buf, (int)len, 0);
		if (n < 0)
			return -1;
		return n;
	}
}

void net_close(net_conn_t *c)
{
	if (!c)
		return;
#ifdef BSTY_WITH_TLS
	if (c->ssl) {
		SSL_shutdown(c->ssl);
		SSL_free(c->ssl);
	}
	if (c->ctx)
		SSL_CTX_free(c->ctx);
#endif
	if (c->s != BAD_SOCK)
		sock_close(c->s);
	free(c);
}
