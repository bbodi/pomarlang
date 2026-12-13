// std/tls's C: BearSSL driven over std/net's sockets (pmr_net_read and pmr_net_write in net.c).
// Handles are pointers as int64_t; 0 is a failure, and pmr_tls_error gives the reason on this thread.
// Trust anchors and server identities are made once and kept for the life of the program.
#include "bearssl.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#else
#include <pthread.h>
#endif

int64_t pmr_net_read(int64_t s, uint8_t *buf, int64_t n);
int64_t pmr_net_write(int64_t s, const uint8_t *buf, int64_t n);
const char *pmr_net_error(void);

#define NET_FAILED  (-1)
#define NET_TIMEOUT (-2)
#define TLS_FAILED  (-3)   // the TLS engine failed: pmr_tls_error says why

#if defined(_MSC_VER)
static __declspec(thread) char tls_error[256];
#else
static __thread char tls_error[256];
#endif

const char *pmr_tls_error(void) { return tls_error; }

static void *xmalloc(size_t n) {
	void *p = malloc(n ? n : 1);
	if (!p) { fprintf(stderr, "std/tls: out of memory\n"); abort(); }
	return p;
}

static void *dup_bytes(const void *p, size_t n) {
	void *q = xmalloc(n);
	memcpy(q, p, n);
	return q;
}

// ---- growable buffers

typedef struct { unsigned char *p; size_t n, cap; } Buf;

static void buf_add(void *ctx, const void *data, size_t n) {
	Buf *b = ctx;
	if (b->n + n > b->cap) {
		size_t cap = b->cap ? b->cap * 2 : 1024;
		while (cap < b->n + n) cap *= 2;
		unsigned char *p = realloc(b->p, cap);
		if (!p) { fprintf(stderr, "std/tls: out of memory\n"); abort(); }
		b->p = p;
		b->cap = cap;
	}
	memcpy(b->p + b->n, data, n);
	b->n += n;
}

// ---- PEM: calls each(ctx, name, der, len) for every object; -1 when the text is not PEM

typedef void (*PemEach)(void *ctx, const char *name, const unsigned char *der, size_t len);

static int pem_each(const unsigned char *text, size_t len, PemEach each, void *ctx) {
	br_pem_decoder_context pc;
	br_pem_decoder_init(&pc);
	Buf der = {0};
	char name[128] = "";
	int inobj = 0, ok = 0;
	// the decoder wants a line end after the last END line: push one more
	for (int pass = 0; pass < 2; pass++) {
		const unsigned char *p = pass ? (const unsigned char *)"\n" : text;
		size_t n = pass ? 1 : len;
		while (n > 0) {
			size_t used = br_pem_decoder_push(&pc, p, n);
			p += used;
			n -= used;
			switch (br_pem_decoder_event(&pc)) {
			case BR_PEM_BEGIN_OBJ:
				snprintf(name, sizeof name, "%s", br_pem_decoder_name(&pc));
				der.n = 0;
				br_pem_decoder_setdest(&pc, buf_add, &der);
				inobj = 1;
				break;
			case BR_PEM_END_OBJ:
				if (inobj) {
					each(ctx, name, der.p, der.n);
					ok = 1;
				}
				inobj = 0;
				break;
			case BR_PEM_ERROR:
				free(der.p);
				return -1;
			}
		}
	}
	free(der.p);
	return ok ? 0 : -1;
}

// ---- trust anchors

typedef struct { br_x509_trust_anchor *v; size_t n, cap; } Anchors;

// the CA in a DER certificate as a trust anchor; 0 when BearSSL cannot use its key
static int add_anchor(Anchors *a, const unsigned char *der, size_t len) {
	br_x509_decoder_context dc;
	Buf dn = {0};
	br_x509_decoder_init(&dc, buf_add, &dn);
	br_x509_decoder_push(&dc, der, len);
	br_x509_pkey *pk = br_x509_decoder_get_pkey(&dc);
	if (!pk) { free(dn.p); return 0; }
	br_x509_trust_anchor ta;
	memset(&ta, 0, sizeof ta);
	ta.dn.data = dn.p;
	ta.dn.len = dn.n;
	ta.flags = br_x509_decoder_isCA(&dc) ? BR_X509_TA_CA : 0;
	ta.pkey.key_type = pk->key_type;
	if (pk->key_type == BR_KEYTYPE_RSA) {
		ta.pkey.key.rsa.n = dup_bytes(pk->key.rsa.n, pk->key.rsa.nlen);
		ta.pkey.key.rsa.nlen = pk->key.rsa.nlen;
		ta.pkey.key.rsa.e = dup_bytes(pk->key.rsa.e, pk->key.rsa.elen);
		ta.pkey.key.rsa.elen = pk->key.rsa.elen;
	} else if (pk->key_type == BR_KEYTYPE_EC) {
		ta.pkey.key.ec.curve = pk->key.ec.curve;
		ta.pkey.key.ec.q = dup_bytes(pk->key.ec.q, pk->key.ec.qlen);
		ta.pkey.key.ec.qlen = pk->key.ec.qlen;
	} else {
		free(dn.p);
		return 0;
	}
	if (a->n == a->cap) {
		a->cap = a->cap ? a->cap * 2 : 64;
		a->v = realloc(a->v, a->cap * sizeof *a->v);
		if (!a->v) { fprintf(stderr, "std/tls: out of memory\n"); abort(); }
	}
	a->v[a->n++] = ta;
	return 1;
}

static void anchor_each(void *ctx, const char *name, const unsigned char *der, size_t len) {
	if (!strcmp(name, "CERTIFICATE") || !strcmp(name, "X509 CERTIFICATE") || !strcmp(name, "TRUSTED CERTIFICATE"))
		add_anchor(ctx, der, len);
}

// the anchors in PEM text: a handle, or 0 when there are none
int64_t pmr_tls_roots_pem(const uint8_t *pem, int64_t len) {
	Anchors *a = xmalloc(sizeof *a);
	memset(a, 0, sizeof *a);
	if (pem_each(pem, (size_t)len, anchor_each, a) != 0 || a->n == 0) {
		snprintf(tls_error, sizeof tls_error, "no certificates in the PEM text");
		free(a->v);
		free(a);
		return 0;
	}
	return (int64_t)(intptr_t)a;
}

int64_t pmr_tls_roots_count(int64_t h) { return h ? (int64_t)((Anchors *)(intptr_t)h)->n : 0; }

static Anchors *system_anchors;
static char system_error[256];

static int load_stream(Anchors *a, FILE *f) {
	Buf b = {0};
	unsigned char chunk[16384];
	size_t n;
	while ((n = fread(chunk, 1, sizeof chunk, f)) > 0) buf_add(&b, chunk, n);
	fclose(f);
	size_t before = a->n;
	pem_each(b.p, b.n, anchor_each, a);
	free(b.p);
	return a->n > before;
}

#ifndef _WIN32
static int load_file(Anchors *a, const char *path) {
	FILE *f = fopen(path, "rb");
	return f ? load_stream(a, f) : 0;
}
#endif

static void load_system(void) {
	Anchors *a = xmalloc(sizeof *a);
	memset(a, 0, sizeof *a);
#ifdef _WIN32
	// os::setenv sets the Win32 environment, which the C library's getenv does not see
	static wchar_t wenv[32768];
	DWORD wn = GetEnvironmentVariableW(L"SSL_CERT_FILE", wenv, 32768);
	char env_buf[1024] = "";
	const char *env = NULL;
	if (wn > 0 && wn < 32768) {
		WideCharToMultiByte(CP_UTF8, 0, wenv, -1, env_buf, sizeof env_buf, NULL, NULL);
		env = env_buf;
	}
#else
	const char *env = getenv("SSL_CERT_FILE");
#endif
	if (env && *env) {
#ifdef _WIN32
		FILE *f = _wfopen(wenv, L"rb");
		int found = f ? load_stream(a, f) : 0;
#else
		int found = load_file(a, env);
#endif
		if (!found) snprintf(system_error, sizeof system_error, "no certificates in SSL_CERT_FILE %s", env);
	} else {
#ifdef _WIN32
		HCERTSTORE store = CertOpenSystemStoreW(0, L"ROOT");
		if (store) {
			PCCERT_CONTEXT c = NULL;
			while ((c = CertEnumCertificatesInStore(store, c)) != NULL)
				if (c->dwCertEncodingType == X509_ASN_ENCODING) add_anchor(a, c->pbCertEncoded, c->cbCertEncoded);
			CertCloseStore(store, 0);
		}
#else
		// where the distributions and macOS keep the bundle
		static const char *files[] = {
			"/etc/ssl/certs/ca-certificates.crt",                 // Debian, Ubuntu, Arch, Gentoo
			"/etc/pki/tls/certs/ca-bundle.crt",                   // Fedora, RHEL
			"/etc/ssl/ca-bundle.pem",                             // openSUSE
			"/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // CentOS
			"/etc/ssl/cert.pem",                                  // Alpine, macOS, the BSDs
		};
		for (size_t i = 0; i < sizeof files / sizeof files[0] && a->n == 0; i++) load_file(a, files[i]);
#endif
		if (a->n == 0) snprintf(system_error, sizeof system_error, "no system certificates found; set SSL_CERT_FILE");
	}
	system_anchors = a;
}

#ifdef _WIN32
static INIT_ONCE system_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK load_system_win(PINIT_ONCE o, PVOID p, PVOID *c) { load_system(); return TRUE; }
#else
static pthread_once_t system_once = PTHREAD_ONCE_INIT;
#endif

// the system's anchors, loaded on the first call: a handle, or 0
int64_t pmr_tls_roots_system(void) {
#ifdef _WIN32
	InitOnceExecuteOnce(&system_once, load_system_win, NULL, NULL);
#else
	pthread_once(&system_once, load_system);
#endif
	if (system_anchors->n == 0) {
		snprintf(tls_error, sizeof tls_error, "%s", system_error);
		return 0;
	}
	return (int64_t)(intptr_t)system_anchors;
}

// ---- a server's certificate chain and key

typedef struct {
	br_x509_certificate *chain;
	size_t n, cap;
	int key_type;          // BR_KEYTYPE_RSA or BR_KEYTYPE_EC, 0 before the key
	unsigned issuer_type;  // the key type that signed the first certificate
	br_rsa_private_key rsa;
	br_ec_private_key ec;
	int key_bad;
} Identity;

static void cert_each(void *ctx, const char *name, const unsigned char *der, size_t len) {
	Identity *id = ctx;
	if (strcmp(name, "CERTIFICATE") && strcmp(name, "X509 CERTIFICATE")) return;
	if (id->n == id->cap) {
		id->cap = id->cap ? id->cap * 2 : 4;
		id->chain = realloc(id->chain, id->cap * sizeof *id->chain);
		if (!id->chain) { fprintf(stderr, "std/tls: out of memory\n"); abort(); }
	}
	id->chain[id->n].data = dup_bytes(der, len);
	id->chain[id->n].data_len = len;
	id->n++;
}

static void key_each(void *ctx, const char *name, const unsigned char *der, size_t len) {
	Identity *id = ctx;
	if (id->key_type || !strstr(name, "PRIVATE KEY")) return;
	br_skey_decoder_context kc;
	br_skey_decoder_init(&kc);
	br_skey_decoder_push(&kc, der, len);
	if (br_skey_decoder_last_error(&kc) != 0) { id->key_bad = 1; return; }
	if (br_skey_decoder_key_type(&kc) == BR_KEYTYPE_RSA) {
		const br_rsa_private_key *k = br_skey_decoder_get_rsa(&kc);
		id->rsa.n_bitlen = k->n_bitlen;
		id->rsa.p = dup_bytes(k->p, k->plen); id->rsa.plen = k->plen;
		id->rsa.q = dup_bytes(k->q, k->qlen); id->rsa.qlen = k->qlen;
		id->rsa.dp = dup_bytes(k->dp, k->dplen); id->rsa.dplen = k->dplen;
		id->rsa.dq = dup_bytes(k->dq, k->dqlen); id->rsa.dqlen = k->dqlen;
		id->rsa.iq = dup_bytes(k->iq, k->iqlen); id->rsa.iqlen = k->iqlen;
		id->key_type = BR_KEYTYPE_RSA;
	} else if (br_skey_decoder_key_type(&kc) == BR_KEYTYPE_EC) {
		const br_ec_private_key *k = br_skey_decoder_get_ec(&kc);
		id->ec.curve = k->curve;
		id->ec.x = dup_bytes(k->x, k->xlen);
		id->ec.xlen = k->xlen;
		id->key_type = BR_KEYTYPE_EC;
	} else {
		id->key_bad = 1;
	}
}

// a certificate chain (leaf first) and its private key, from PEM: a handle, or 0
int64_t pmr_tls_identity(const uint8_t *cert, int64_t clen, const uint8_t *key, int64_t klen) {
	Identity *id = xmalloc(sizeof *id);
	memset(id, 0, sizeof *id);
	if (pem_each(cert, (size_t)clen, cert_each, id) != 0 || id->n == 0) {
		snprintf(tls_error, sizeof tls_error, "no certificate in the certificate PEM");
		return 0;
	}
	if (pem_each(key, (size_t)klen, key_each, id) != 0 || id->key_type == 0) {
		snprintf(tls_error, sizeof tls_error, id->key_bad ? "the private key is not RSA or EC, or is broken" : "no private key in the key PEM");
		return 0;
	}
	br_x509_decoder_context dc;
	br_x509_decoder_init(&dc, NULL, NULL);
	br_x509_decoder_push(&dc, id->chain[0].data, id->chain[0].data_len);
	id->issuer_type = (unsigned)br_x509_decoder_get_signer_key_type(&dc);
	if (!br_x509_decoder_get_pkey(&dc)) {
		snprintf(tls_error, sizeof tls_error, "the first certificate is broken");
		return 0;
	}
	if ((int)br_x509_decoder_get_pkey(&dc)->key_type != id->key_type) {
		snprintf(tls_error, sizeof tls_error, "the private key does not match the certificate's key type");
		return 0;
	}
	return (int64_t)(intptr_t)id;
}

// ---- IP addresses: BearSSL checks a certificate's names only, so its subjectAltName iPAddress
// entries are checked here

static int parse_ip4(const char *p, unsigned char *out) {
	for (int k = 0; k < 4; k++) {
		if (k > 0 && *p++ != '.') return 0;
		unsigned v = 0;
		int d = 0;
		for (; *p >= '0' && *p <= '9'; p++, d++) v = v * 10 + (unsigned)(*p - '0');
		if (d == 0 || d > 3 || v > 255) return 0;
		out[k] = (unsigned char)v;
	}
	return *p == 0;
}

static int hex_digit(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

// host as an address in out: 4 for IPv4, 16 for IPv6, 0 for a name
static int parse_ip(const char *s, unsigned char *out) {
	if (parse_ip4(s, out)) return 4;
	unsigned g[8];
	int n = 0, gap = -1;   // gap: where :: stands, in groups
	const char *p = s;
	if (p[0] == ':') {
		if (p[1] != ':') return 0;
		gap = 0;
		p += 2;
	}
	while (*p) {
		if (strchr(p, '.')) {   // the last 32 bits written as IPv4
			unsigned char v4[4];
			if (n > 6 || !parse_ip4(p, v4)) return 0;
			g[n++] = (unsigned)v4[0] << 8 | v4[1];
			g[n++] = (unsigned)v4[2] << 8 | v4[3];
			break;
		}
		unsigned v = 0;
		int d = 0;
		for (int h; (h = hex_digit(*p)) >= 0; p++, d++) v = v << 4 | (unsigned)h;
		if (d == 0 || d > 4 || n == 8) return 0;
		g[n++] = v;
		if (!*p) break;
		if (*p++ != ':') return 0;
		if (*p == ':') {
			if (gap >= 0) return 0;
			gap = n;
			p++;
		} else if (!*p) return 0;
	}
	if (gap < 0 ? n != 8 : n > 7) return 0;
	int fill = 8 - n;
	for (int i = 0, k = 0; i < 8; i++) {
		unsigned v = gap >= 0 && i >= gap && i < gap + fill ? 0 : g[k++];
		out[2 * i] = (unsigned char)(v >> 8);
		out[2 * i + 1] = (unsigned char)v;
	}
	return 16;
}

// the DER element at p[*i..n): its tag, and its value in *v and *vn; 0 when malformed
static int der_next(const unsigned char *p, size_t n, size_t *i, int *tag, const unsigned char **v, size_t *vn) {
	if (n - *i < 2) return 0;
	*tag = p[(*i)++];
	size_t len = p[(*i)++];
	if (len & 0x80) {
		int k = len & 0x7f;
		if (k == 0 || k > 4) return 0;
		for (len = 0; k > 0; k--) {
			if (*i >= n) return 0;
			len = len << 8 | p[(*i)++];
		}
	}
	if (len > n - *i) return 0;
	*v = p + *i;
	*vn = len;
	*i += len;
	return 1;
}

// whether the certificate cert lists ip among its subjectAltName iPAddress entries
static int cert_has_ip(const unsigned char *cert, size_t n, const unsigned char *ip, size_t iplen) {
	const unsigned char *v, *tbs, *exts, *ext, *san;
	size_t vn, tn, en, xn, sn, i = 0, j = 0;
	int tag;
	if (!der_next(cert, n, &i, &tag, &v, &vn) || tag != 0x30) return 0;
	if (!der_next(v, vn, &j, &tag, &tbs, &tn) || tag != 0x30) return 0;
	for (i = 0; i < tn;) {
		if (!der_next(tbs, tn, &i, &tag, &v, &vn)) return 0;
		if (tag != 0xa3) continue;   // [3]: the extensions
		j = 0;
		if (!der_next(v, vn, &j, &tag, &exts, &en) || tag != 0x30) return 0;
		for (size_t k = 0; k < en;) {
			if (!der_next(exts, en, &k, &tag, &ext, &xn) || tag != 0x30) return 0;
			size_t m = 0;
			if (!der_next(ext, xn, &m, &tag, &v, &vn) || tag != 0x06) return 0;
			if (vn != 3 || memcmp(v, "\x55\x1d\x11", 3)) continue;   // 2.5.29.17, subjectAltName
			if (!der_next(ext, xn, &m, &tag, &v, &vn)) return 0;
			if (tag == 0x01 && !der_next(ext, xn, &m, &tag, &v, &vn)) return 0;   // critical
			if (tag != 0x04) return 0;
			size_t q = 0;
			if (!der_next(v, vn, &q, &tag, &san, &sn) || tag != 0x30) return 0;
			for (q = 0; q < sn;) {
				if (!der_next(san, sn, &q, &tag, &v, &vn)) return 0;
				if (tag == 0x87 && vn == iplen && !memcmp(v, ip, iplen)) return 1;   // [7] iPAddress
			}
			return 0;
		}
	}
	return 0;
}

// an x509 engine around BearSSL's: it keeps the leaf certificate and checks it lists the address
typedef struct {
	const br_x509_class *vtable;
	br_x509_minimal_context *inner;
	unsigned char ip[16];
	size_t iplen;
	int certs;
	Buf leaf;
	unsigned char leaf_bytes[65536];
	int leaf_overflow;
} IpCheck;

static IpCheck *ipc(const br_x509_class *const *ctx) { return (IpCheck *)(void *)ctx; }

static void ip_start_chain(const br_x509_class **ctx, const char *name) {
	(void)name;
	ipc(ctx)->certs = 0;
	ipc(ctx)->leaf.n = 0;
	ipc(ctx)->leaf.p = ipc(ctx)->leaf_bytes;
	ipc(ctx)->leaf.cap = sizeof ipc(ctx)->leaf_bytes;
	ipc(ctx)->leaf_overflow = 0;
	ipc(ctx)->inner->vtable->start_chain(&ipc(ctx)->inner->vtable, NULL);
}

static void ip_start_cert(const br_x509_class **ctx, uint32_t len) {
	ipc(ctx)->certs++;
	ipc(ctx)->inner->vtable->start_cert(&ipc(ctx)->inner->vtable, len);
}

static void ip_append(const br_x509_class **ctx, const unsigned char *buf, size_t len) {
	if (ipc(ctx)->certs == 1) {
		IpCheck *c = ipc(ctx);
		if (len > c->leaf.cap - c->leaf.n) c->leaf_overflow = 1;
		else { memcpy(c->leaf.p + c->leaf.n, buf, len); c->leaf.n += len; }
	}
	ipc(ctx)->inner->vtable->append(&ipc(ctx)->inner->vtable, buf, len);
}

static void ip_end_cert(const br_x509_class **ctx) { ipc(ctx)->inner->vtable->end_cert(&ipc(ctx)->inner->vtable); }

static unsigned ip_end_chain(const br_x509_class **ctx) {
	IpCheck *c = ipc(ctx);
	unsigned r = c->inner->vtable->end_chain(&c->inner->vtable);
	if (c->leaf_overflow) return BR_ERR_X509_LIMIT_EXCEEDED;
	if (r == BR_ERR_OK && !cert_has_ip(c->leaf.p, c->leaf.n, c->ip, c->iplen)) r = BR_ERR_X509_BAD_SERVER_NAME;
	return r;
}

static const br_x509_pkey *ip_get_pkey(const br_x509_class *const *ctx, unsigned *usages) {
	return ipc(ctx)->inner->vtable->get_pkey((const br_x509_class *const *)&ipc(ctx)->inner->vtable, usages);
}

static const br_x509_class ip_check_class = {
	sizeof(IpCheck), ip_start_chain, ip_start_cert, ip_append, ip_end_cert, ip_end_chain, ip_get_pkey,
};

// ---- connections

typedef struct {
	int64_t fd;
	int server;
	int dead;   // a socket failure or end mid-record: nothing more can be read or written
	union {
		br_ssl_client_context cc;
		br_ssl_server_context sc;
	} u;
	br_x509_minimal_context xc;
	IpCheck ipc;   // a client to an address
	unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
} Tls;

static br_ssl_engine_context *engine(Tls *t) { return t->server ? &t->u.sc.eng : &t->u.cc.eng; }

static const char *x509_text(int e) {
	switch (e) {
	case BR_ERR_X509_NOT_TRUSTED: return "certificate not trusted: no known CA signed it";
	case BR_ERR_X509_BAD_SERVER_NAME: return "certificate is for another host";
	case BR_ERR_X509_EXPIRED: return "certificate expired or not yet valid";
	case BR_ERR_X509_NOT_CA: return "certificate chain uses a certificate that is not a CA";
	case BR_ERR_X509_BAD_SIGNATURE: return "certificate signature does not verify";
	case BR_ERR_X509_WEAK_PUBLIC_KEY: return "certificate key too weak";
	case BR_ERR_X509_UNSUPPORTED: return "certificate uses an unsupported feature";
	case BR_ERR_X509_EMPTY_CHAIN: return "the server sent no certificate";
	case BR_ERR_X509_CRITICAL_EXTENSION: return "certificate has an unknown critical extension";
	case BR_ERR_X509_FORBIDDEN_KEY_USAGE: return "certificate key usage forbids this";
	case BR_ERR_X509_TIME_UNKNOWN: return "the current time is unknown";
	}
	return NULL;
}

static void set_engine_error(int e) {
	const char *x = x509_text(e);
	if (x) snprintf(tls_error, sizeof tls_error, "%s", x);
	else if (e >= BR_ERR_SEND_FATAL_ALERT) snprintf(tls_error, sizeof tls_error, "TLS: sent fatal alert %d", e - BR_ERR_SEND_FATAL_ALERT);
	else if (e >= BR_ERR_RECV_FATAL_ALERT) {
		int alert = e - BR_ERR_RECV_FATAL_ALERT;
		snprintf(tls_error, sizeof tls_error, "TLS: the other side sent fatal alert %d%s", alert,
		         alert == 40 ? " (handshake failure: no common cipher or version)" :
		         alert == 70 ? " (protocol version: it does not speak TLS 1.2)" :
		         alert == 42 || alert == 48 ? " (it rejected our certificate)" : "");
	}
	else if (e == BR_ERR_BAD_VERSION || e == BR_ERR_UNSUPPORTED_VERSION) snprintf(tls_error, sizeof tls_error, "TLS: the other side does not speak TLS 1.2");
	else if (e == BR_ERR_BAD_CIPHER_SUITE || e == BR_ERR_NO_CLIENT_AUTH) snprintf(tls_error, sizeof tls_error, "TLS: no cipher suite in common");
	else if (e == BR_ERR_IO) snprintf(tls_error, sizeof tls_error, "TLS: the connection failed");
	else snprintf(tls_error, sizeof tls_error, "TLS error %d", e);
}

// runs the engine until a state in target is set: 0, or NET_TIMEOUT (nothing lost, call again),
// NET_FAILED (pmr_net_error says why) or TLS_FAILED; 1 when the engine closed cleanly
static int run_until(Tls *t, unsigned target) {
	br_ssl_engine_context *eng = engine(t);
	if (t->dead == 1) return 1;
	if (t->dead) { snprintf(tls_error, sizeof tls_error, "TLS: the connection failed earlier"); return TLS_FAILED; }
	for (;;) {
		unsigned st = br_ssl_engine_current_state(eng);
		if (st & BR_SSL_CLOSED) {
			int e = br_ssl_engine_last_error(eng);
			if (e == BR_ERR_OK) return 1;
			set_engine_error(e);
			return TLS_FAILED;
		}
		if (st & BR_SSL_SENDREC) {
			size_t len;
			unsigned char *buf = br_ssl_engine_sendrec_buf(eng, &len);
			int64_t w = pmr_net_write(t->fd, buf, (int64_t)len);
			if (w < 0) {
				// part of a record may have gone out: the stream cannot go on
				t->dead = 2;
				if (w == NET_TIMEOUT) return NET_TIMEOUT;
				snprintf(tls_error, sizeof tls_error, "%s", pmr_net_error());
				return NET_FAILED;
			}
			br_ssl_engine_sendrec_ack(eng, len);
			continue;
		}
		if (st & target) return 0;
		if (st & BR_SSL_RECVAPP) {
			snprintf(tls_error, sizeof tls_error, "TLS: data arrived while writing");
			return TLS_FAILED;
		}
		if (st & BR_SSL_RECVREC) {
			size_t len;
			unsigned char *buf = br_ssl_engine_recvrec_buf(eng, &len);
			int64_t r = pmr_net_read(t->fd, buf, (int64_t)len);
			if (r == NET_TIMEOUT) return NET_TIMEOUT;
			if (r < 0) {
				t->dead = 2;
				snprintf(tls_error, sizeof tls_error, "%s", pmr_net_error());
				return NET_FAILED;
			}
			if (r == 0) {
				// closed without close_notify: an end for a reader, a failure in the handshake
				t->dead = 1;
				snprintf(tls_error, sizeof tls_error, "TLS: the connection closed");
				return 1;
			}
			br_ssl_engine_recvrec_ack(eng, (size_t)r);
			continue;
		}
		br_ssl_engine_flush(eng, 0);
	}
}

static int64_t handshake(Tls *t) {
	int r = run_until(t, BR_SSL_SENDAPP | BR_SSL_RECVAPP);
	if (r == 0) return (int64_t)(intptr_t)t;
	if (r == 1) {
		int e = br_ssl_engine_last_error(engine(t));
		if (e != BR_ERR_OK) set_engine_error(e);
		else snprintf(tls_error, sizeof tls_error, "TLS: the connection closed in the handshake");
	} else if (r == NET_TIMEOUT) {
		snprintf(tls_error, sizeof tls_error, "TLS: the handshake timed out");
	}
	return 0;
}

// TLS 1.2 with forward secrecy and AEAD only: ECDHE, then ChaCha20-Poly1305 or AES-GCM. BearSSL's
// full inits also offer CBC, CCM, 3DES and RSA key exchange, which nothing current needs.
static const uint16_t rsa_suites[] = {
	BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
	BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
	BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
};
static const uint16_t ec_suites[] = {
	BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
	BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
	BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
};
static const uint16_t client_suites[] = {
	BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
	BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
	BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
	BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
	BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
	BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
};
// no MD5 or SHA-1: TLS 1.2 does not need them, and certificates signed with them are not trusted
static const struct { int id; const br_hash_class *vt; } hashes[] = {
	{br_sha256_ID, &br_sha256_vtable}, {br_sha384_ID, &br_sha384_vtable}, {br_sha512_ID, &br_sha512_vtable},
};

static void engine_init(br_ssl_engine_context *eng) {
	br_ssl_engine_set_versions(eng, BR_TLS12, BR_TLS12);
	for (int i = 0; i < 3; i++) br_ssl_engine_set_hash(eng, hashes[i].id, hashes[i].vt);
	br_ssl_engine_set_prf_sha256(eng, &br_tls12_sha256_prf);
	br_ssl_engine_set_prf_sha384(eng, &br_tls12_sha384_prf);
	br_ssl_engine_set_default_aes_gcm(eng);
	br_ssl_engine_set_default_chapol(eng);
}

static void client_init(br_ssl_client_context *cc, br_x509_minimal_context *xc, const Anchors *a) {
	br_ssl_client_zero(cc);
	engine_init(&cc->eng);
	br_ssl_engine_set_suites(&cc->eng, client_suites, sizeof client_suites / sizeof client_suites[0]);
	br_ssl_engine_set_default_rsavrfy(&cc->eng);
	br_ssl_engine_set_default_ecdsa(&cc->eng);
	br_x509_minimal_init(xc, &br_sha256_vtable, a->v, a->n);
	br_x509_minimal_set_rsa(xc, br_ssl_engine_get_rsavrfy(&cc->eng));
	br_x509_minimal_set_ecdsa(xc, br_ssl_engine_get_ec(&cc->eng), br_ssl_engine_get_ecdsa(&cc->eng));
	for (int i = 0; i < 3; i++) br_x509_minimal_set_hash(xc, hashes[i].id, hashes[i].vt);
	br_ssl_engine_set_x509(&cc->eng, &xc->vtable);
}

static void server_init(br_ssl_server_context *sc, const Identity *id) {
	br_ssl_server_zero(sc);
	engine_init(&sc->eng);
	br_ssl_engine_set_default_ec(&sc->eng);
	if (id->key_type == BR_KEYTYPE_RSA) {
		br_ssl_engine_set_suites(&sc->eng, rsa_suites, sizeof rsa_suites / sizeof rsa_suites[0]);
		br_ssl_server_set_single_rsa(sc, id->chain, id->n, &id->rsa, BR_KEYTYPE_SIGN, br_rsa_private_get_default(),
		                             br_rsa_pkcs1_sign_get_default());
	} else {
		br_ssl_engine_set_suites(&sc->eng, ec_suites, sizeof ec_suites / sizeof ec_suites[0]);
		br_ssl_server_set_single_ec(sc, id->chain, id->n, &id->ec, BR_KEYTYPE_SIGN, id->issuer_type,
		                            br_ssl_engine_get_ec(&sc->eng), br_ecdsa_i31_sign_asn1);
	}
}

// the client side of a connection to host, checked against roots; a handle, or 0
int64_t pmr_tls_state_size(void) { return sizeof(Tls); }

int64_t pmr_tls_client(void *state, int64_t fd, const char *host, int64_t roots) {
	Anchors *a = (Anchors *)(intptr_t)roots;
	Tls *t = state;
	memset(t, 0, sizeof *t);
	t->fd = fd;
	client_init(&t->u.cc, &t->xc, a);
	br_ssl_engine_set_buffer(&t->u.cc.eng, t->iobuf, sizeof t->iobuf, 1);
	t->ipc.iplen = (size_t)parse_ip(host, t->ipc.ip);
	if (t->ipc.iplen) {
		// no name to send or check: the address is checked in ip_end_chain
		t->ipc.vtable = &ip_check_class;
		t->ipc.inner = &t->xc;
		br_ssl_engine_set_x509(&t->u.cc.eng, &t->ipc.vtable);
		host = NULL;
	}
	if (!br_ssl_client_reset(&t->u.cc, host, 0)) {
		set_engine_error(br_ssl_engine_last_error(&t->u.cc.eng));
			return 0;
	}
	return handshake(t);
}

// the server side, with the chain and key of identity; a handle, or 0
int64_t pmr_tls_server(void *state, int64_t fd, int64_t identity) {
	Identity *id = (Identity *)(intptr_t)identity;
	Tls *t = state;
	memset(t, 0, sizeof *t);
	t->fd = fd;
	t->server = 1;
	server_init(&t->u.sc, id);
	br_ssl_engine_set_buffer(&t->u.sc.eng, t->iobuf, sizeof t->iobuf, 1);
	if (!br_ssl_server_reset(&t->u.sc)) {
		set_engine_error(br_ssl_engine_last_error(&t->u.sc.eng));
			return 0;
	}
	return handshake(t);
}

// up to n bytes of application data; 0 at the end, or a negative failure
int64_t pmr_tls_read(int64_t h, uint8_t *buf, int64_t n) {
	Tls *t = (Tls *)(intptr_t)h;
	int r = run_until(t, BR_SSL_RECVAPP);
	if (r == 1) return 0;
	if (r < 0) return r;
	size_t len;
	unsigned char *app = br_ssl_engine_recvapp_buf(engine(t), &len);
	if ((int64_t)len > n) len = (size_t)n;
	memcpy(buf, app, len);
	br_ssl_engine_recvapp_ack(engine(t), len);
	return (int64_t)len;
}

// all n bytes, sent before it returns: 0, or a negative failure
int64_t pmr_tls_write(int64_t h, const uint8_t *buf, int64_t n) {
	Tls *t = (Tls *)(intptr_t)h;
	br_ssl_engine_context *eng = engine(t);
	while (n > 0) {
		int r = run_until(t, BR_SSL_SENDAPP);
		if (r == 1) { snprintf(tls_error, sizeof tls_error, "TLS: the connection closed"); return TLS_FAILED; }
		if (r < 0) return r;
		size_t len;
		unsigned char *app = br_ssl_engine_sendapp_buf(eng, &len);
		if ((int64_t)len > n) len = (size_t)n;
		memcpy(app, buf, len);
		br_ssl_engine_sendapp_ack(eng, len);
		buf += len;
		n -= (int64_t)len;
	}
	br_ssl_engine_flush(eng, 0);
	int r = run_until(t, BR_SSL_SENDAPP | BR_SSL_RECVAPP);
	if (r == 1) { snprintf(tls_error, sizeof tls_error, "TLS: the connection closed"); return TLS_FAILED; }
	return r < 0 ? r : 0;
}

// sends close_notify, without waiting for the other side's, and frees h; the socket stays open
void pmr_tls_close(int64_t h) {
	Tls *t = (Tls *)(intptr_t)h;
	br_ssl_engine_context *eng = engine(t);
	if (!t->dead && !(br_ssl_engine_current_state(eng) & BR_SSL_CLOSED)) {
		br_ssl_engine_close(eng);
		while (br_ssl_engine_current_state(eng) & BR_SSL_SENDREC) {
			size_t len;
			unsigned char *buf = br_ssl_engine_sendrec_buf(eng, &len);
			if (pmr_net_write(t->fd, buf, (int64_t)len) < 0) break;
			br_ssl_engine_sendrec_ack(eng, len);
		}
	}
}
