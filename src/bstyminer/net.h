/* net.h - minimal TCP (and optional TLS) client used by the stratum code. */
#ifndef BSTY_MINER_NET_H
#define BSTY_MINER_NET_H

#include <stddef.h>

typedef struct net_conn net_conn_t;

int net_global_init(void);
/* Returns NULL on failure (reason in err). */
net_conn_t *net_connect(const char *host, int port, int use_tls,
    int tls_verify, int timeout_s, char *err, size_t errlen);
/* 0 on success, -1 on error. */
int net_send_all(net_conn_t *c, const char *buf, size_t len);
/* 1 readable, 0 timeout, -1 error. */
int net_wait_readable(net_conn_t *c, int timeout_ms);
/* >0 bytes read, 0 peer closed, -1 error, -2 nothing yet (TLS). */
int net_recv(net_conn_t *c, char *buf, size_t len);
void net_close(net_conn_t *c);
int net_tls_available(void);

#endif
