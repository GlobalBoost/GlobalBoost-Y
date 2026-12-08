/*
 * stratum.c - stratum v1 client (mining.subscribe / authorize / notify /
 * set_difficulty / set_extranonce / submit) for BSTY yescrypt pools.
 *
 * Header layout and share encoding follow cpuminer-multi / cpuminer-opt
 * exactly, so any pool that works with "cpuminer -a yescrypt" works here:
 *   version, ntime, nbits: hex fields byte-reversed into the header
 *   prevhash: hex field with each 4-byte word byte-reversed
 *   merkle root: sha256d chain over coinbase and branches, raw bytes
 *   nonce: header bytes 76..79 little-endian; submitted as 8 hex digits
 *          of the 32-bit value (big-endian text), like cpuminer
 *   share target: diff_to_target(pool_diff / (65536 * diff_factor))
 */
#include "miner.h"
#include "net.h"
#include "util.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ------------------------------------------------------------------ */
/* URL parsing                                                         */
/* ------------------------------------------------------------------ */

int pool_parse_url(pool_t *p, const char *url)
{
	const char *h = url, *colon;
	char *end;
	long port;
	size_t hl;

	memset(p, 0, sizeof(*p));
	snprintf(p->url, sizeof(p->url), "%s", url);
	if (!strncmp(h, "stratum+tcp://", 14))
		h += 14;
	else if (!strncmp(h, "stratum+ssl://", 14) || !strncmp(h, "stratum+tls://", 14)) {
		h += 14;
		p->tls = 1;
	} else if (!strncmp(h, "stratum2+tcp://", 15)) {
		return -1;
	} else if (strstr(h, "://")) {
		return -1;
	}
	if (*h == '[') {   /* [ipv6]:port */
		const char *rb = strchr(h, ']');
		if (!rb || rb[1] != ':')
			return -1;
		hl = (size_t)(rb - h - 1);
		if (hl >= sizeof(p->host))
			return -1;
		memcpy(p->host, h + 1, hl);
		colon = rb + 1;
	} else {
		colon = strrchr(h, ':');
		if (!colon)
			return -1;
		hl = (size_t)(colon - h);
		if (!hl || hl >= sizeof(p->host))
			return -1;
		memcpy(p->host, h, hl);
	}
	p->host[hl] = 0;
	port = strtol(colon + 1, &end, 10);
	if (port <= 0 || port > 65535 || (*end && *end != '/'))
		return -1;
	p->port = (int)port;
	return 0;
}

/* ------------------------------------------------------------------ */
/* job -> header                                                       */
/* ------------------------------------------------------------------ */

void job_build_header(const job_t *j, uint64_t xn2_counter,
    uint8_t hdr[80], uint8_t *xn2_out)
{
	size_t cb_len = j->coinb1_len + (size_t)j->xn1_len + (size_t)j->xn2_len +
	    j->coinb2_len;
	uint8_t *cb = (uint8_t *)malloc(cb_len);
	uint8_t root[64];
	int i;

	/* extranonce2: little-endian counter, zero padded */
	for (i = 0; i < j->xn2_len; i++)
		xn2_out[i] = i < 8 ? (uint8_t)(xn2_counter >> (8 * i)) : 0;

	memcpy(cb, j->coinb1, j->coinb1_len);
	memcpy(cb + j->coinb1_len, j->xn1, (size_t)j->xn1_len);
	memcpy(cb + j->coinb1_len + j->xn1_len, xn2_out, (size_t)j->xn2_len);
	memcpy(cb + j->coinb1_len + j->xn1_len + j->xn2_len, j->coinb2,
	    j->coinb2_len);
	sha256d(root, cb, cb_len);
	free(cb);
	for (i = 0; i < j->merkle_count; i++) {
		memcpy(root + 32, j->merkle[i], 32);
		sha256d(root, root, 64);
	}

	/* version */
	hdr[0] = (uint8_t)j->version; hdr[1] = (uint8_t)(j->version >> 8);
	hdr[2] = (uint8_t)(j->version >> 16); hdr[3] = (uint8_t)(j->version >> 24);
	/* prevhash: byte-reverse each 32-bit word of the stratum field */
	for (i = 0; i < 8; i++) {
		hdr[4 + 4 * i + 0] = j->prevhash[4 * i + 3];
		hdr[4 + 4 * i + 1] = j->prevhash[4 * i + 2];
		hdr[4 + 4 * i + 2] = j->prevhash[4 * i + 1];
		hdr[4 + 4 * i + 3] = j->prevhash[4 * i + 0];
	}
	memcpy(hdr + 36, root, 32);
	hdr[68] = (uint8_t)j->ntime; hdr[69] = (uint8_t)(j->ntime >> 8);
	hdr[70] = (uint8_t)(j->ntime >> 16); hdr[71] = (uint8_t)(j->ntime >> 24);
	hdr[72] = (uint8_t)j->nbits; hdr[73] = (uint8_t)(j->nbits >> 8);
	hdr[74] = (uint8_t)(j->nbits >> 16); hdr[75] = (uint8_t)(j->nbits >> 24);
	hdr[76] = hdr[77] = hdr[78] = hdr[79] = 0;
}

/* ------------------------------------------------------------------ */
/* share queue                                                         */
/* ------------------------------------------------------------------ */

#define SHARE_Q 256
static share_t share_q[SHARE_Q];
static int share_q_head, share_q_tail;
static pthread_mutex_t share_q_lock = PTHREAD_MUTEX_INITIALIZER;

void stratum_queue_share(const share_t *s)
{
	pthread_mutex_lock(&share_q_lock);
	if ((share_q_tail + 1) % SHARE_Q != share_q_head) {
		share_q[share_q_tail] = *s;
		share_q_tail = (share_q_tail + 1) % SHARE_Q;
	}
	pthread_mutex_unlock(&share_q_lock);
}

static int share_dequeue(share_t *s)
{
	int ok = 0;
	pthread_mutex_lock(&share_q_lock);
	if (share_q_head != share_q_tail) {
		*s = share_q[share_q_head];
		share_q_head = (share_q_head + 1) % SHARE_Q;
		ok = 1;
	}
	pthread_mutex_unlock(&share_q_lock);
	return ok;
}

/* pending submissions, to report results */
#define PENDING 256
typedef struct {
	int id;
	double job_diff, share_diff;
	int thr_id, is_block;
	double sent;
} pending_t;
static pending_t pending[PENDING];

/* ------------------------------------------------------------------ */
/* session state                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
	net_conn_t *c;
	const pool_t *pool;
	uint8_t xn1[32];
	int xn1_len;
	int xn2_len;
	int subscribed;
	int authorized;
	double next_diff;
	int next_id;
	double last_rx;
	int reconnect_wait;    /* seconds requested by client.reconnect */
	int want_reconnect;
} session_t;

static uint64_t job_seq_counter;

static int send_json(session_t *s, cJSON *msg)
{
	char *txt = cJSON_PrintUnformatted(msg);
	size_t n;
	int rc;
	if (!txt)
		return -1;
	n = strlen(txt);
	applog(L_DEBUG, "> %s", txt);
	txt = (char *)realloc(txt, n + 2);
	txt[n] = '\n';
	txt[n + 1] = 0;
	rc = net_send_all(s->c, txt, n + 1);
	free(txt);
	return rc;
}

static int send_method(session_t *s, int id, const char *method, cJSON *params)
{
	cJSON *m = cJSON_CreateObject();
	int rc;
	cJSON_AddNumberToObject(m, "id", id);
	cJSON_AddStringToObject(m, "method", method);
	cJSON_AddItemToObject(m, "params", params ? params : cJSON_CreateArray());
	rc = send_json(s, m);
	cJSON_Delete(m);
	return rc;
}

static int send_result(session_t *s, cJSON *id, cJSON *result)
{
	cJSON *m = cJSON_CreateObject();
	int rc;
	cJSON_AddItemToObject(m, "id", id ? cJSON_Duplicate(id, 1) : cJSON_CreateNull());
	cJSON_AddItemToObject(m, "result", result);
	cJSON_AddNullToObject(m, "error");
	rc = send_json(s, m);
	cJSON_Delete(m);
	return rc;
}

static void publish_job(job_t *nj)
{
	job_t *old;
	pthread_mutex_lock(&g_job_lock);
	old = g_job;
	g_job = nj;
	if (nj && nj->clean)
		atomic_store(&g_last_clean_seq, nj->seq);
	atomic_fetch_add(&g_job_gen, 1);
	pthread_mutex_unlock(&g_job_lock);
	/*
	 * Miner threads copy the job under the lock, so the old one can be
	 * freed as soon as we have swapped it out.
	 */
	free(old);
}

static long parse_height(const uint8_t *cb, size_t len)
{
	/* version(4) vin_count(1) prev_out(36) script_len(1) push_len(1) */
	size_t off = 4 + 1 + 36 + 1;
	int n, i;
	long h = 0;
	if (len < off + 1)
		return -1;
	n = cb[off];
	if (n < 1 || n > 4 || len < off + 1 + (size_t)n)
		return -1;
	for (i = 0; i < n; i++)
		h |= (long)cb[off + 1 + i] << (8 * i);
	return h;
}

static uint32_t parse_be32_hex(const char *hex, int *ok)
{
	uint8_t b[4];
	if (!hex || strlen(hex) != 8 || hex2bin(b, hex, 4)) {
		*ok = 0;
		return 0;
	}
	return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 |
	    (uint32_t)b[2] << 8 | b[3];
}

static int handle_notify(session_t *s, cJSON *params)
{
	cJSON *p[9], *br;
	job_t *j;
	int i, ok = 1, n = cJSON_GetArraySize(params);
	const char *jid, *ph, *c1, *c2, *ver, *bits, *ntime;
	char tbuf[32];

	if (n < 9) {
		applog(L_ERR, "mining.notify with %d params (need 9)", n);
		return -1;
	}
	for (i = 0; i < 9; i++)
		p[i] = cJSON_GetArrayItem(params, i);
	jid = cJSON_GetStringValue(p[0]);
	ph = cJSON_GetStringValue(p[1]);
	c1 = cJSON_GetStringValue(p[2]);
	c2 = cJSON_GetStringValue(p[3]);
	br = p[4];
	ver = cJSON_GetStringValue(p[5]);
	bits = cJSON_GetStringValue(p[6]);
	ntime = cJSON_GetStringValue(p[7]);
	if (!jid || !ph || !c1 || !c2 || !cJSON_IsArray(br) || !ver || !bits ||
	    !ntime || strlen(ph) != 64 || strlen(c1) % 2 || strlen(c2) % 2 ||
	    strlen(c1) / 2 > MAX_COINB || strlen(c2) / 2 > MAX_COINB ||
	    cJSON_GetArraySize(br) > MAX_MERKLE || strlen(jid) >= 128) {
		applog(L_ERR, "malformed mining.notify");
		return -1;
	}
	if (!s->subscribed) {
		applog(L_WARN, "job received before subscribe result, ignoring");
		return 0;
	}
	j = (job_t *)calloc(1, sizeof(*j));
	if (!j)
		return -1;
	snprintf(j->job_id, sizeof(j->job_id), "%s", jid);
	ok &= !hex2bin(j->prevhash, ph, 32);
	j->coinb1_len = strlen(c1) / 2;
	j->coinb2_len = strlen(c2) / 2;
	ok &= !hex2bin(j->coinb1, c1, j->coinb1_len);
	ok &= !hex2bin(j->coinb2, c2, j->coinb2_len);
	j->merkle_count = cJSON_GetArraySize(br);
	for (i = 0; i < j->merkle_count; i++) {
		const char *m = cJSON_GetStringValue(cJSON_GetArrayItem(br, i));
		ok &= m && strlen(m) == 64 && !hex2bin(j->merkle[i], m, 32);
	}
	j->version = parse_be32_hex(ver, &ok);
	j->nbits = parse_be32_hex(bits, &ok);
	j->ntime = parse_be32_hex(ntime, &ok);
	snprintf(j->ntime_hex, sizeof(j->ntime_hex), "%s", ntime);
	j->clean = cJSON_IsTrue(p[8]);
	if (!ok) {
		applog(L_ERR, "malformed hex in mining.notify");
		free(j);
		return -1;
	}
	memcpy(j->xn1, s->xn1, (size_t)s->xn1_len);
	j->xn1_len = s->xn1_len;
	j->xn2_len = s->xn2_len;
	j->diff = s->next_diff;
	j->seq = ++job_seq_counter;
	j->height = parse_height(j->coinb1, j->coinb1_len);
	diff_to_target_le(j->share_target, j->diff, opt.diff_factor);
	nbits_to_target_le(j->block_target, j->nbits);

	if (j->height >= 0)
		snprintf(tbuf, sizeof(tbuf), "block %ld, ", j->height);
	else
		tbuf[0] = 0;
	applog(j->clean ? L_INFO : L_DEBUG, "New job %s: %sdiff %g%s",
	    j->job_id, tbuf, j->diff, j->clean ? " (clean)" : "");
	publish_job(j);
	return 0;
}

static const char *error_text(cJSON *err, char *buf, size_t n)
{
	if (!err || cJSON_IsNull(err))
		return "";
	if (cJSON_IsArray(err)) {
		cJSON *m = cJSON_GetArrayItem(err, 1);
		if (cJSON_IsString(m))
			return m->valuestring;
	}
	if (cJSON_IsObject(err)) {
		cJSON *m = cJSON_GetObjectItem(err, "message");
		if (cJSON_IsString(m))
			return m->valuestring;
	}
	if (cJSON_IsString(err))
		return err->valuestring;
	{
		char *t = cJSON_PrintUnformatted(err);
		snprintf(buf, n, "%s", t ? t : "?");
		free(t);
	}
	return buf;
}

static void report_share_result(int id, int accepted, const char *reason)
{
	pending_t *p = &pending[id % PENDING];
	uint64_t acc, rej;
	double pct, rate;
	char rbuf[32];

	if (p->id != id)
		p = NULL;
	if (accepted) {
		acc = atomic_fetch_add(&g_accepted, 1) + 1;
		rej = atomic_load(&g_rejected);
		if (p) {
			pthread_mutex_lock(&g_stat_lock);
			g_accepted_diff_sum += p->job_diff;
			pthread_mutex_unlock(&g_stat_lock);
		}
	} else {
		rej = atomic_fetch_add(&g_rejected, 1) + 1;
		acc = atomic_load(&g_accepted);
	}
	pct = 100.0 * (double)acc / (double)(acc + rej);
	rate = stats_hashrate(60);
	rbuf[0] = 0;
	if (rate > 0) {
		rbuf[0] = ',';
		rbuf[1] = ' ';
		fmt_rate(rbuf + 2, sizeof(rbuf) - 2, rate);
	}
	if (accepted)
		applog(L_GOOD, "accepted: %llu/%llu (%.2f%%), share diff %.4g (pool %.4g)%s%s",
		    (unsigned long long)acc, (unsigned long long)(acc + rej), pct,
		    p ? p->share_diff : 0.0, p ? p->job_diff : 0.0, rbuf,
		    p && p->is_block ? "  BLOCK CANDIDATE" : "");
	else
		applog(L_WARN, "rejected: %llu/%llu (%.2f%%), %s",
		    (unsigned long long)acc, (unsigned long long)(acc + rej), pct,
		    reason && *reason ? reason : "no reason given");
	if (p)
		p->id = -1;
}

static int handle_line(session_t *s, const char *line)
{
	cJSON *msg = cJSON_Parse(line), *id, *method, *params, *result, *err;
	char ebuf[256];
	int rc = 0;

	if (!msg) {
		applog(L_WARN, "unparseable line from pool: %.200s", line);
		return 0;
	}
	applog(L_DEBUG, "< %s", line);
	id = cJSON_GetObjectItem(msg, "id");
	method = cJSON_GetObjectItem(msg, "method");
	params = cJSON_GetObjectItem(msg, "params");
	result = cJSON_GetObjectItem(msg, "result");
	err = cJSON_GetObjectItem(msg, "error");

	if (cJSON_IsString(method)) {
		const char *m = method->valuestring;
		if (!strcmp(m, "mining.notify")) {
			rc = handle_notify(s, params);
		} else if (!strcmp(m, "mining.set_difficulty")) {
			cJSON *d = cJSON_GetArrayItem(params, 0);
			if (cJSON_IsNumber(d) && d->valuedouble > 0) {
				if (d->valuedouble != s->next_diff)
					applog(L_INFO, "Stratum difficulty set to %g",
					    d->valuedouble);
				s->next_diff = d->valuedouble;
			}
		} else if (!strcmp(m, "mining.set_extranonce")) {
			const char *x = cJSON_GetStringValue(cJSON_GetArrayItem(params, 0));
			cJSON *sz = cJSON_GetArrayItem(params, 1);
			if (x && strlen(x) / 2 <= sizeof(s->xn1) && cJSON_IsNumber(sz) &&
			    sz->valueint > 0 && sz->valueint <= 16 &&
			    !hex2bin(s->xn1, x, strlen(x) / 2)) {
				s->xn1_len = (int)(strlen(x) / 2);
				s->xn2_len = sz->valueint;
				applog(L_INFO, "Extranonce changed to %s (%d byte extranonce2)",
				    x, s->xn2_len);
			}
		} else if (!strcmp(m, "mining.ping")) {
			send_result(s, id, cJSON_CreateString("pong"));
		} else if (!strcmp(m, "client.get_version")) {
			send_result(s, id, cJSON_CreateString(BSTY_MINER_NAME "/" BSTY_MINER_VERSION));
		} else if (!strcmp(m, "client.show_message")) {
			const char *t = cJSON_GetStringValue(cJSON_GetArrayItem(params, 0));
			applog(L_NOTICE, "Pool message: %s", t ? t : "");
			if (id && !cJSON_IsNull(id))
				send_result(s, id, cJSON_CreateTrue());
		} else if (!strcmp(m, "client.reconnect")) {
			cJSON *w = cJSON_GetArrayItem(params, 2);
			s->reconnect_wait = cJSON_IsNumber(w) ? w->valueint : 0;
			if (s->reconnect_wait < 0 || s->reconnect_wait > 600)
				s->reconnect_wait = 0;
			applog(L_INFO, "Pool asked to reconnect (in %d s)", s->reconnect_wait);
			s->want_reconnect = 1;
		} else {
			applog(L_DEBUG, "ignoring method %s", m);
			if (id && !cJSON_IsNull(id))
				send_result(s, id, cJSON_CreateNull());
		}
		cJSON_Delete(msg);
		return rc;
	}

	if (!cJSON_IsNumber(id)) {
		cJSON_Delete(msg);
		return 0;
	}
	switch (id->valueint) {
	case 1:        /* subscribe with user agent */
	case 3:        /* subscribe retry without params */
		if (!err || cJSON_IsNull(err)) {
			cJSON *x = cJSON_GetArrayItem(result, 1);
			cJSON *sz = cJSON_GetArrayItem(result, 2);
			const char *xh = cJSON_GetStringValue(x);
			if (!xh || strlen(xh) % 2 || strlen(xh) / 2 > sizeof(s->xn1) ||
			    !cJSON_IsNumber(sz) || sz->valueint < 1 || sz->valueint > 16 ||
			    hex2bin(s->xn1, xh, strlen(xh) / 2)) {
				applog(L_ERR, "unusable subscribe result");
				rc = -1;
				break;
			}
			s->xn1_len = (int)(strlen(xh) / 2);
			s->xn2_len = sz->valueint;
			s->subscribed = 1;
			applog(L_DEBUG, "Subscribed: extranonce1 %s, extranonce2 %d bytes",
			    xh, s->xn2_len);
		} else if (id->valueint == 1) {
			applog(L_DEBUG, "subscribe rejected (%s), retrying without user agent",
			    error_text(err, ebuf, sizeof(ebuf)));
			rc = send_method(s, 3, "mining.subscribe", NULL);
		} else {
			applog(L_ERR, "subscribe failed: %s", error_text(err, ebuf, sizeof(ebuf)));
			rc = -1;
		}
		break;
	case 2:        /* authorize */
		if (cJSON_IsTrue(result)) {
			s->authorized = 1;
			applog(L_INFO, "Authorized as %s", s->pool->user);
			if (opt.suggest_diff > 0) {
				cJSON *pp = cJSON_CreateArray();
				cJSON_AddItemToArray(pp, cJSON_CreateNumber(opt.suggest_diff));
				send_method(s, 5, "mining.suggest_difficulty", pp);
			}
		} else {
			applog(L_ERR, "Authorization failed for %s: %s", s->pool->user,
			    error_text(err, ebuf, sizeof(ebuf)));
		}
		break;
	case 5:        /* suggest_difficulty: ignore result */
		break;
	default:
		if (id->valueint >= 100) {
			int accepted = cJSON_IsTrue(result) && (!err || cJSON_IsNull(err));
			report_share_result(id->valueint, accepted,
			    error_text(err, ebuf, sizeof(ebuf)));
		}
		break;
	}
	cJSON_Delete(msg);
	return rc;
}

static int submit_share(session_t *s, const share_t *sh)
{
	cJSON *pp = cJSON_CreateArray();
	char xn2hex[40], noncehex[16];
	int id = s->next_id++;
	pending_t *p;

	if (s->next_id > 1000000000)
		s->next_id = 100;
	bin2hex(xn2hex, sh->xn2, (size_t)sh->xn2_len);
	snprintf(noncehex, sizeof(noncehex), "%08x", sh->nonce);
	cJSON_AddItemToArray(pp, cJSON_CreateString(s->pool->user));
	cJSON_AddItemToArray(pp, cJSON_CreateString(sh->job_id));
	cJSON_AddItemToArray(pp, cJSON_CreateString(xn2hex));
	cJSON_AddItemToArray(pp, cJSON_CreateString(sh->ntime_hex));
	cJSON_AddItemToArray(pp, cJSON_CreateString(noncehex));
	p = &pending[id % PENDING];
	p->id = id;
	p->job_diff = sh->job_diff;
	p->share_diff = sh->share_diff;
	p->thr_id = sh->thr_id;
	p->is_block = sh->is_block;
	p->sent = now_sec();
	applog(L_DEBUG, "thread %d: submitting nonce %s (share diff %.4g)%s",
	    sh->thr_id, noncehex, sh->share_diff, sh->is_block ? " BLOCK" : "");
	return send_method(s, id, "mining.submit", pp);
}

/* ------------------------------------------------------------------ */
/* connection loop                                                     */
/* ------------------------------------------------------------------ */

static void run_session(session_t *s)
{
	char *buf;
	size_t cap = 1 << 16, len = 0;
	cJSON *pp;

	buf = (char *)malloc(cap);
	if (!buf)
		return;

	pp = cJSON_CreateArray();
	cJSON_AddItemToArray(pp, cJSON_CreateString(BSTY_MINER_NAME "/" BSTY_MINER_VERSION));
	if (send_method(s, 1, "mining.subscribe", pp))
		goto out;
	pp = cJSON_CreateArray();
	cJSON_AddItemToArray(pp, cJSON_CreateString(s->pool->user));
	cJSON_AddItemToArray(pp, cJSON_CreateString(s->pool->pass));
	if (send_method(s, 2, "mining.authorize", pp))
		goto out;
	s->last_rx = now_sec();

	while (!atomic_load(&g_quit) && !s->want_reconnect) {
		share_t sh;
		int r;

		/* send queued shares */
		while (share_dequeue(&sh)) {
			if (sh.job_seq < atomic_load(&g_last_clean_seq)) {
				atomic_fetch_add(&g_stale, 1);
				applog(L_WARN, "thread %d: stale share dropped (job %s replaced)",
				    sh.thr_id, sh.job_id);
				continue;
			}
			if (submit_share(s, &sh))
				goto out;
		}

		r = net_wait_readable(s->c, 100);
		if (r < 0) {
			applog(L_WARN, "Stratum connection error");
			break;
		}
		if (r == 0) {
			if (now_sec() - s->last_rx > opt.timeout) {
				applog(L_WARN, "No data from pool for %d s, reconnecting",
				    opt.timeout);
				break;
			}
			continue;
		}
		if (len + 4096 > cap) {
			if (cap >= (1u << 24)) {
				applog(L_ERR, "Stratum line too long, reconnecting");
				break;
			}
			cap *= 2;
			buf = (char *)realloc(buf, cap);
		}
		r = net_recv(s->c, buf + len, cap - len - 1);
		if (r == -2)
			continue;
		if (r <= 0) {
			applog(L_WARN, "Stratum connection %s", r == 0 ? "closed by pool" : "lost");
			break;
		}
		s->last_rx = now_sec();
		len += (size_t)r;
		buf[len] = 0;
		for (;;) {
			char *nl = memchr(buf, '\n', len);
			size_t ll;
			if (!nl)
				break;
			*nl = 0;
			ll = (size_t)(nl - buf);
			if (ll && buf[ll - 1] == '\r')
				buf[ll - 1] = 0;
			if (buf[0] && handle_line(s, buf) < 0) {
				len = 0;
				goto out;
			}
			memmove(buf, nl + 1, len - ll - 1);
			len -= ll + 1;
			buf[len] = 0;
		}
	}
out:
	free(buf);
}

void *stratum_thread(void *arg)
{
	int pool_idx = 0, failures = 0;
	(void)arg;
	while (!atomic_load(&g_quit)) {
		const pool_t *pool = &opt.pools[pool_idx];
		session_t s;
		char err[256];

		memset(&s, 0, sizeof(s));
		s.pool = pool;
		s.next_diff = 1;
		s.next_id = 100;
		applog(L_INFO, "Connecting to %s:%d%s", pool->host, pool->port,
		    pool->tls ? " (TLS)" : "");
		s.c = net_connect(pool->host, pool->port, pool->tls, opt.tls_verify,
		    30, err, sizeof(err));
		if (s.c) {
			double t0 = now_sec();
			applog(L_INFO, "Connected to %s", pool->url);
			run_session(&s);
			net_close(s.c);
			if (now_sec() - t0 > 60)
				failures = 0;
		} else {
			applog(L_ERR, "%s", err);
		}
		/*
		 * No valid work while disconnected, and anything found for the
		 * old session's jobs is stale (the pool hands out a new
		 * extranonce1 on reconnect).
		 */
		publish_job(NULL);
		atomic_store(&g_last_clean_seq, job_seq_counter + 1);
		{
			share_t drop;
			while (share_dequeue(&drop))
				atomic_fetch_add(&g_stale, 1);
		}
		if (atomic_load(&g_quit))
			break;
		failures++;
		if (opt.npools > 1 && failures >= 2) {
			pool_idx = (pool_idx + 1) % opt.npools;
			failures = 0;
			applog(L_INFO, "Switching to pool %d: %s", pool_idx + 1,
			    opt.pools[pool_idx].url);
		}
		{
			int wait = s.want_reconnect ? s.reconnect_wait : opt.retry_pause;
			int i;
			if (!s.want_reconnect)
				applog(L_INFO, "Retrying in %d s", wait);
			for (i = 0; i < wait * 10 && !atomic_load(&g_quit); i++)
				sleep_ms(100);
		}
	}
	return NULL;
}
