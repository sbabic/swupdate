/*
 * (C) Copyright 2026
 * Stefano Babic, stefano.babic@swupdate.org.
 *
 * SPDX-License-Identifier:     GPL-2.0-only
 */

/*
 * Suricatta backend for a Bitstort server, native protocol "bitstort.v1".
 *
 * The device keeps one WebSocket open to the server. The server sends a
 * deployment or a cancel at once, nothing is polled. The SWU itself (and
 * the ZCK files of a delta update) are downloaded with the curl channel
 * from the addresses in the deployment.
 *
 * Two threads work here:
 * - the websocket thread owns the libwebsockets context and the
 *   connection. It receives the messages, keeps the connection alive
 *   and reconnects. All calls into libwebsockets are done in this
 *   thread, the only exception is lws_cancel_service() that is thread
 *   safe and tells the thread that there is something to send.
 * - the suricatta thread (main loop in suricatta.c) is woken up when a
 *   deployment arrives and installs it.
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <getopt.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/queue.h>
#include <json-c/json.h>
#include <libwebsockets.h>
#ifdef CONFIG_SSL_IMPL_OPENSSL
#include <openssl/evp.h>
#include <openssl/x509.h>
#endif
#ifdef CONFIG_SURICATTA_BITSTORT_KEY
#include <fcntl.h>
#include <openssl/ec.h>
#include <openssl/pem.h>
#endif
#include <util.h>
#include <network_ipc.h>
#include <progress_ipc.h>
#include <swupdate_status.h>
#include <swupdate_dict.h>
#include <swupdate_settings.h>
#include <swupdate_vars.h>
#include <bootloader.h>
#include <state.h>
#include <pctl.h>
#include <globals.h>
#include "suricatta/suricatta.h"
#include "suricatta/server.h"
#include "channel.h"
#include "channel_curl.h"
#include "server_utils.h"
#include "parselib.h"

#define SERVER_NAME		"bitstort"
#define WS_PROTOCOL		"bitstort.v1"
#define ACTION_VAR		"bitstort_action"

#define MAX_WS_MSG_SIZE		(256 * 1024)	/* a message from the server */
#define MAX_TX_QUEUE		64		/* messages waiting to be sent */
#define MAX_LOG_SIZE		(48 * 1024)	/* log of an installation */
#define PROGRESS_POINTS		5		/* progress is told in such steps */
#define LOG_CHUNK_SIZE		(8 * 1024)	/* escaped, it stays below 64 KiB */
#define DEFAULT_HEARTBEAT	60
#define RECONNECT_MIN		1
#define RECONNECT_MAX		300
#define WS_CLOSE_REVOKED	4001
#define WS_CLOSE_KEY_PENDING	4003	/* the key waits to be accepted */
#define WS_CLOSE_KEY_REJECTED	4004
#define ENROL_PROOF		"bitstort-enrol-v1"
#define REKEY_PROOF		"bitstort-rekey-v1"

/* What the suricatta thread does with the current deployment */
typedef enum {
	PHASE_IDLE,
	PHASE_DOWNLOADING,
	PHASE_INSTALLING,
	PHASE_INSTALLED,
} phase_t;

struct artifact {
	char *filename;
	char *url;
	char *sha1;
	bool zck;
	long long size;
};

struct deployment {
	int id;
	bool soft;
	bool log;		/* the server wants the log of a good installation, too */
	char *name;
	char *version;
	struct artifact *artifacts;
	int count;
};

/* A key of the device, to enrol at the server in place of a token */
struct devkey {
	void *pkey;		/* EVP_PKEY */
	const void *md;		/* EVP_MD of the signatures, by the curve */
	const char *curve;	/* "P-256" or "P-384" */
	char *pub;		/* public key, DER in base64 */
	char fingerprint[65];	/* SHA-256 of the public key, hex */
};

struct txmsg {
	STAILQ_ENTRY(txmsg) next;
	enum lws_write_protocol type;
	size_t len;
	unsigned char buf[];	/* LWS_PRE bytes, then the message */
};
STAILQ_HEAD(txqueue, txmsg);

static struct {
	/* Configuration, written before the threads start */
	char *url;
	char *tenant;
	char *device_id;
	char *targettoken;
	char *gatewaytoken;
	char *keyfile;
	char *newkeyfile;		/* keyfile.new: a key to change to */
	char *keycurve;			/* curve of a key that is created */
	int keycurve_nid;
	char *slotvar;
	char *bootcountvar;
	struct dict identify;
	char *metrics_ns;		/* namespace with the metrics; none: nothing is sent */
	channel_t *channel;

	/*
	 * Deployment state, shared by the two threads: lock.
	 */
	pthread_mutex_t lock;
	update_state_t ustate;		/* state reported in hello */
	struct deployment *pending;	/* received, not started */
	int current_id;			/* in work by the suricatta thread */
	phase_t phase;
	bool cancel;			/* stop the download */
	int done_id;			/* installed: a repeated deploy is ignored */
	int end_id;			/* end to report until the server acks */
	const char *end_state;
	bool end_initial;		/* the end is the result after a restart */
	bool end_reset;			/* acked: the update state is reset */
	int stored_id;			/* installed before the restart, if known */
	bool restart_seen;		/* the state after the restart was dealt with */
	bool reset_state;		/* acked: the suricatta thread resets the state */

	/* Download progress, suricatta thread only */
	long long dwl_size;
	long long dwl_done;
	int dwl_percent;

	/*
	 * How far the deployment in work is, for the server to show it:
	 * the download by the suricatta thread, the installation by the
	 * progress thread, under lock. "sent" is what the server knows.
	 */
	struct progress {
		int dwl;		/* percent of the SWU */
		int inst;		/* percent of all steps */
		unsigned int step;
		unsigned int steps;
		char image[256];	/* what the step installs */
	} prog, prog_sent;

	/* Messages to send: txlock */
	pthread_mutex_t txlock;
	struct txqueue txqueue;
	int txcount;
	bool txopen;			/* there is a connection to send on */

	/* Websocket thread only */
	struct lws_context *context;
	struct lws *wsi;
	bool welcomed;
	int heartbeat;
	time_t last_rx;
	time_t last_ping;
	time_t next_connect;
	int backoff;
	int metrics_interval;		/* 0: the server wants no metrics */
	time_t next_metrics;
	char *rxbuf;
	size_t rxlen;
	bool rxdrop;
	struct devkey key;		/* the device's key */
	struct devkey newkey;		/* read from newkeyfile */
	bool use_newkey;		/* the next connection is tried with newkey */
	struct devkey *conn_key;	/* key of this connection */
	char *nonce;			/* value of the server signed on this connection */
#if LWS_LIBRARY_VERSION_NUMBER >= 4001000
	lws_sorted_usec_list_t sul_wakeup;
#endif
} srv = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
	.txlock = PTHREAD_MUTEX_INITIALIZER,
	.ustate = STATE_NOT_AVAILABLE,
	.heartbeat = DEFAULT_HEARTBEAT,
	.backoff = RECONNECT_MIN,
};

extern channel_op_res_t channel_curl_init(void);

static channel_data_t channel_data_defaults = {.debug = false,
					       .source = SOURCE_SURICATTA,
					       .retries = CHANNEL_DEFAULT_RESUME_TRIES,
					       .retry_sleep =
						   CHANNEL_DEFAULT_RESUME_DELAY,
#ifdef CONFIG_SURICATTA_SSL
					       /* the channel computes the SHA-1 */
					       .usessl = true,
#endif
					       .strictssl = true};

static struct option long_options[] = {
    {"tenant", required_argument, NULL, 't'},
    {"id", required_argument, NULL, 'i'},
    {"confirm", required_argument, NULL, 'c'},
    {"url", required_argument, NULL, 'u'},
    {"nocheckcert", no_argument, NULL, 'x'},
    {"retry", required_argument, NULL, 'r'},
    {"retrywait", required_argument, NULL, 'w'},
    {"targettoken", required_argument, NULL, 'k'},
    {"gatewaytoken", required_argument, NULL, 'g'},
    {"keyfile", required_argument, NULL, 'K'},
    {"interface", required_argument, NULL, 'f'},
    {"identify", required_argument, NULL, '3'},
    {"server", required_argument, NULL, 'S'},
    {NULL, 0, NULL, 0}};

static time_t now_monotonic(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

static void free_deployment(struct deployment *dep)
{
	if (!dep)
		return;
	for (int i = 0; i < dep->count; i++) {
		free(dep->artifacts[i].filename);
		free(dep->artifacts[i].url);
		free(dep->artifacts[i].sha1);
	}
	free(dep->artifacts);
	free(dep->name);
	free(dep->version);
	free(dep);
}

/*
 * Sending. A message is queued and the websocket thread is told to
 * send it. Without connection a message is dropped: what must not be
 * lost (the end of a deployment) is sent again after the next welcome.
 *
 * The queue is open from the server's welcome on. What is sent before
 * (hello, the proof for the device's key) is queued by the websocket
 * thread with force, so that nothing of the other thread gets between.
 */
static void ws_queue(enum lws_write_protocol type, const char *text, size_t len, bool force)
{
	struct txmsg *msg;
	bool queued = false;

	msg = malloc(sizeof(*msg) + LWS_PRE + len);
	if (!msg) {
		ERROR("OOM when sending to the server");
		return;
	}
	msg->type = type;
	msg->len = len;
	if (len)
		memcpy(msg->buf + LWS_PRE, text, len);

	pthread_mutex_lock(&srv.txlock);
	if ((srv.txopen || force) && srv.txcount < MAX_TX_QUEUE) {
		STAILQ_INSERT_TAIL(&srv.txqueue, msg, next);
		srv.txcount++;
		queued = true;
	}
	pthread_mutex_unlock(&srv.txlock);

	if (!queued) {
		free(msg);
		return;
	}
	if (srv.context)
		lws_cancel_service(srv.context);
}

/* Empties the queue and opens or closes it for new messages */
static void ws_reset_queue(bool open)
{
	struct txmsg *msg;

	pthread_mutex_lock(&srv.txlock);
	srv.txopen = open;
	while ((msg = STAILQ_FIRST(&srv.txqueue))) {
		STAILQ_REMOVE_HEAD(&srv.txqueue, next);
		free(msg);
	}
	srv.txcount = 0;
	pthread_mutex_unlock(&srv.txlock);
}

/* Takes over the JSON object */
static void send_json_force(json_object *json, bool force)
{
	const char *text = json_object_to_json_string_ext(json, JSON_C_TO_STRING_PLAIN);

	if (text) {
		TRACE("To server: %s", text);
		ws_queue(LWS_WRITE_TEXT, text, strlen(text), force);
	}
	json_object_put(json);
}

static void send_json(json_object *json)
{
	send_json_force(json, false);
}

#ifdef CONFIG_SSL_IMPL_OPENSSL
static char *base64(const unsigned char *in, int len)
{
	char *out = malloc(4 * ((len + 2) / 3) + 1);

	if (out)
		EVP_EncodeBlock((unsigned char *)out, in, len);
	return out;
}

/*
 * pinnedpubkey names the public key the server must have, as libcurl
 * takes it for the download: "sha256//" and the SHA-256 of the key (its
 * SubjectPublicKeyInfo in DER) in base64, several separated by ';'.
 * libcurl also takes the name of a file there, which is not supported.
 */
static bool pin_wellformed(const char *pins)
{
	if (!*pins)
		return false;
	while (*pins) {
		size_t len = strcspn(pins, ";");

		/* A SHA-256 in base64 has 44 characters */
		if (len != 8 + 44 || strncmp(pins, "sha256//", 8))
			return false;
		pins += len;
		if (*pins == ';')
			pins++;
	}
	return true;
}

/* True if the certificate the server showed has one of the pinned keys */
static bool pin_matches(struct lws *wsi, const char *pins)
{
	union lws_tls_cert_info_results *info;
	unsigned char *der = NULL, md[EVP_MAX_MD_SIZE];
	const unsigned char *p;
	unsigned int mdlen = 0;
	size_t size = 16384;
	X509 *cert = NULL;
	char *hash = NULL;
	bool found = false;
	int len;

	info = malloc(size);
	if (!info)
		return false;
	if (lws_tls_peer_cert_info(wsi, LWS_TLS_CERT_INFO_DER_RAW, info,
				   size - sizeof(*info) + sizeof(info->ns.name)) ||
	    info->ns.len <= 0) {
		ERROR("The certificate of the server cannot be read to check its "
		      "public key");
		goto out;
	}
	p = (const unsigned char *)info->ns.name;
	cert = d2i_X509(NULL, &p, info->ns.len);
	if (!cert)
		goto out;
	len = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert), &der);
	if (len <= 0 || !EVP_Digest(der, len, md, &mdlen, EVP_sha256(), NULL) ||
	    mdlen != 32)
		goto out;
	hash = base64(md, mdlen);
	if (!hash)
		goto out;
	while (*pins && !found) {
		size_t n = strcspn(pins, ";");

		found = n == 8 + strlen(hash) && !strncmp(pins + 8, hash, n - 8);
		pins += n;
		if (*pins == ';')
			pins++;
	}
	if (!found)
		ERROR("The public key of the server (sha256//%s) is not the "
		      "pinned one", hash);
out:
	free(hash);
	OPENSSL_free(der);
	X509_free(cert);
	free(info);
	return found;
}
#endif

#ifdef CONFIG_SURICATTA_BITSTORT_KEY
/*
 * The device's key: ECDSA on P-256 or P-384, the private key in a PEM
 * file. The server gets the public key and a signature over a value it
 * chose, with SHA-256 for P-256 and SHA-384 for P-384.
 */
static void key_free(struct devkey *key)
{
	EVP_PKEY_free(key->pkey);
	free(key->pub);
	memset(key, 0, sizeof(*key));
}

/* NID of the curve of an EC key, NID_undef for any other key */
static int key_curve(EVP_PKEY *pkey)
{
	if (EVP_PKEY_base_id(pkey) != EVP_PKEY_EC)
		return NID_undef;
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
	char name[80];

	if (!EVP_PKEY_get_group_name(pkey, name, sizeof(name), NULL))
		return NID_undef;
	return OBJ_sn2nid(name);
#else
	const EC_KEY *ec = EVP_PKEY_get0_EC_KEY(pkey);

	return ec ? EC_GROUP_get_curve_name(EC_KEY_get0_group(ec)) : NID_undef;
#endif
}

/* Takes over pkey, also when it fails */
static int key_set(struct devkey *key, EVP_PKEY *pkey)
{
	unsigned char *der = NULL, md[EVP_MAX_MD_SIZE];
	unsigned int mdlen = 0;
	int len;

	key_free(key);
	switch (key_curve(pkey)) {
	case NID_X9_62_prime256v1:
		key->md = EVP_sha256();
		key->curve = "P-256";
		break;
	case NID_secp384r1:
		key->md = EVP_sha384();
		key->curve = "P-384";
		break;
	default:
		ERROR("The device key must be an ECDSA key on P-256 or P-384");
		goto err;
	}
	len = i2d_PUBKEY(pkey, &der);
	if (len <= 0 || !EVP_Digest(der, len, md, &mdlen, EVP_sha256(), NULL) ||
	    mdlen != 32)
		goto err;
	for (unsigned int i = 0; i < mdlen; i++)
		snprintf(key->fingerprint + 2 * i, 3, "%02x", md[i]);
	key->pub = base64(der, len);
	OPENSSL_free(der);
	der = NULL;
	if (!key->pub)
		goto err;
	key->pkey = pkey;
	return 0;
err:
	OPENSSL_free(der);
	EVP_PKEY_free(pkey);
	return -EINVAL;
}

/* -ENOENT if there is no such file */
static int key_load(const char *path, struct devkey *key)
{
	FILE *fp = fopen(path, "r");
	EVP_PKEY *pkey;

	if (!fp)
		return errno == ENOENT ? -ENOENT : -EIO;
	pkey = PEM_read_PrivateKey(fp, NULL, NULL, NULL);
	fclose(fp);
	if (!pkey) {
		ERROR("%s does not hold a private key in PEM", path);
		return -EINVAL;
	}
	return key_set(key, pkey);
}

/* Creates a key and stores it, readable by the owner only */
static int key_create(const char *path, struct devkey *key)
{
	EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
	EVP_PKEY *pkey = NULL;
	char *tmp = NULL;
	FILE *fp = NULL;
	int fd, ret = -EIO;

	if (!ctx || EVP_PKEY_keygen_init(ctx) <= 0 ||
	    EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, srv.keycurve_nid) <= 0 ||
	    EVP_PKEY_keygen(ctx, &pkey) <= 0) {
		ERROR("A device key cannot be created");
		goto out;
	}
	if (asprintf(&tmp, "%s.tmp", path) == ENOMEM_ASPRINTF) {
		tmp = NULL;
		goto out;
	}
	unlink(tmp);
	fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0 || !(fp = fdopen(fd, "w"))) {
		ERROR("%s cannot be written: %s", tmp, strerror(errno));
		if (fd >= 0)
			close(fd);
		goto out;
	}
	if (!PEM_write_PrivateKey(fp, pkey, NULL, NULL, 0, NULL, NULL) ||
	    fflush(fp) || fsync(fd)) {
		ERROR("%s cannot be written", tmp);
		goto out;
	}
	fclose(fp);
	fp = NULL;
	if (rename(tmp, path)) {
		ERROR("%s cannot be written: %s", path, strerror(errno));
		goto out;
	}
	ret = key_set(key, pkey);
	pkey = NULL;
out:
	if (fp) {
		fclose(fp);
		unlink(tmp);
	}
	free(tmp);
	EVP_PKEY_free(pkey);
	EVP_PKEY_CTX_free(ctx);
	return ret;
}

/*
 * Signature of the key over "<what>\n<tenant>\n<device id>\n<nonce>",
 * DER in base64. The caller frees it.
 */
static char *key_sign(struct devkey *key, const char *what, const char *nonce)
{
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	unsigned char *sig = NULL;
	char *text = NULL, *out = NULL;
	size_t siglen = 0;

	if (!ctx || asprintf(&text, "%s\n%s\n%s\n%s", what, srv.tenant,
			     srv.device_id, nonce) == ENOMEM_ASPRINTF) {
		text = NULL;
		goto out;
	}
	if (EVP_DigestSignInit(ctx, NULL, key->md, NULL, key->pkey) <= 0 ||
	    EVP_DigestSign(ctx, NULL, &siglen, (unsigned char *)text, strlen(text)) <= 0)
		goto out;
	sig = malloc(siglen);
	if (!sig || EVP_DigestSign(ctx, sig, &siglen, (unsigned char *)text,
				   strlen(text)) <= 0)
		goto out;
	out = base64(sig, siglen);
out:
	if (!out)
		ERROR("Signing with the device key failed");
	free(sig);
	free(text);
	EVP_MD_CTX_free(ctx);
	return out;
}

/* Which key the next connection uses; a key to change to is read */
static void key_select(void)
{
	if (!srv.newkey.pkey && key_load(srv.newkeyfile, &srv.newkey) == 0)
		INFO("New device key found in %s, fingerprint %s",
		     srv.newkeyfile, srv.newkey.fingerprint);
	if (!srv.newkey.pkey)
		srv.use_newkey = false;
	srv.conn_key = srv.use_newkey ? &srv.newkey : &srv.key;
}

/* The server knows the new key: it is the device's key from now on */
static void key_promote(void)
{
	if (!srv.newkey.pkey)
		return;
	if (rename(srv.newkeyfile, srv.keyfile)) {
		ERROR("%s cannot replace %s: %s", srv.newkeyfile, srv.keyfile,
		      strerror(errno));
		return;
	}
	key_free(&srv.key);
	srv.key = srv.newkey;
	memset(&srv.newkey, 0, sizeof(srv.newkey));
	srv.use_newkey = false;
	srv.conn_key = &srv.key;
	INFO("The device key is changed, fingerprint %s", srv.key.fingerprint);
}

static void handle_challenge(json_object *json)
{
	json_object *obj, *proof;
	char *signature;

	if (!srv.conn_key || srv.welcomed ||
	    !json_object_object_get_ex(json, "nonce", &obj) ||
	    !json_object_is_type(obj, json_type_string))
		return;
	free(srv.nonce);
	srv.nonce = strdup(json_object_get_string(obj));
	if (!srv.nonce)
		return;
	signature = key_sign(srv.conn_key, ENROL_PROOF, srv.nonce);
	if (!signature)
		return;
	proof = json_object_new_object();
	json_object_object_add(proof, "type", json_object_new_string("proof"));
	json_object_object_add(proof, "signature", json_object_new_string(signature));
	free(signature);
	send_json_force(proof, true);
}

/* After the welcome: is there a key to change to? */
static void key_welcomed(void)
{
	json_object *json;
	char *signature;

	if (!srv.conn_key || !srv.newkey.pkey)
		return;
	if (srv.conn_key == &srv.newkey) {
		/* The server has changed the key before, the answer was lost */
		key_promote();
		return;
	}
	if (!srv.nonce)
		return;
	signature = key_sign(&srv.newkey, REKEY_PROOF, srv.nonce);
	if (!signature)
		return;
	json = json_object_new_object();
	json_object_object_add(json, "type", json_object_new_string("rekey"));
	json_object_object_add(json, "key", json_object_new_string(srv.newkey.pub));
	json_object_object_add(json, "signature", json_object_new_string(signature));
	free(signature);
	send_json(json);
}

static void handle_rekeyed(json_object *json)
{
	json_object *obj;

	if (!srv.newkey.pkey || srv.conn_key != &srv.key ||
	    !json_object_object_get_ex(json, "fingerprint", &obj) ||
	    !json_object_is_type(obj, json_type_string) ||
	    strcmp(json_object_get_string(obj), srv.newkey.fingerprint))
		return;
	key_promote();
}

/* The server closed the connection because of the key */
static void key_refused(bool rejected)
{
	if (!srv.conn_key)
		return;
	if (rejected) {
		WARN("The server has rejected the device key, fingerprint %s",
		     srv.conn_key->fingerprint);
		srv.backoff = RECONNECT_MAX;
	} else {
		WARN("The device key waits to be accepted at the server, fingerprint %s",
		     srv.conn_key->fingerprint);
	}
	/*
	 * With a key to change to: the server may know the other one,
	 * if the answer to a change got lost.
	 */
	if (srv.newkey.pkey)
		srv.use_newkey = !srv.use_newkey;
}
#else
static void key_select(void) {}
static void key_welcomed(void) {}
static void key_refused(bool __attribute__ ((__unused__)) rejected) {}
#endif

static void send_status(int id, const char *state, int progress, const char *message)
{
	json_object *json = json_object_new_object();

	json_object_object_add(json, "type", json_object_new_string("status"));
	json_object_object_add(json, "deployment", json_object_new_int(id));
	json_object_object_add(json, "state", json_object_new_string(state));
	if (progress >= 0)
		json_object_object_add(json, "progress", json_object_new_int(progress));
	if (message) {
		json_object *messages = json_object_new_array();
		json_object_array_add(messages, json_object_new_string(message));
		json_object_object_add(json, "messages", messages);
	}
	send_json(json);
}

/*
 * The end of a deployment is sent and remembered: it is sent again
 * after each welcome until the server acknowledges it. With reset, the
 * end is the result of an installation that set the update state: once
 * the server has it, the state is reset.
 */
static void send_end(int id, const char *state, bool reset, const char *message)
{
	pthread_mutex_lock(&srv.lock);
	srv.end_id = id;
	srv.end_state = state;
	srv.end_initial = false;
	srv.end_reset = reset;
	pthread_mutex_unlock(&srv.lock);
	send_status(id, state, -1, message);
}

/*
 * Tells the server how far the deployment is, if that changed enough
 * since it was last told: a new step, five points more, or the end of
 * the download or of the installation. Call with the lock held.
 */
static void send_progress_locked(void)
{
	struct progress *now = &srv.prog, *sent = &srv.prog_sent;
	json_object *json;

	if (!srv.current_id)
		return;
	if (now->step == sent->step && now->steps == sent->steps &&
	    now->dwl < sent->dwl + PROGRESS_POINTS && now->inst < sent->inst + PROGRESS_POINTS &&
	    !(now->dwl == 100 && sent->dwl != 100) && !(now->inst == 100 && sent->inst != 100))
		return;
	*sent = *now;

	json = json_object_new_object();
	json_object_object_add(json, "type", json_object_new_string("progress"));
	json_object_object_add(json, "deployment", json_object_new_int(srv.current_id));
	json_object_object_add(json, "download", json_object_new_int(now->dwl));
	json_object_object_add(json, "install", json_object_new_int(now->inst));
	if (now->steps) {
		json_object_object_add(json, "step", json_object_new_int(now->step));
		json_object_object_add(json, "steps", json_object_new_int(now->steps));
		if (now->image[0])
			json_object_object_add(json, "image", json_object_new_string(now->image));
	}
	send_json(json);
}

static void send_log(int id, const char *log)
{
	size_t len = strlen(log);
	int seq = 0;

	for (size_t offs = 0; offs < len; offs += LOG_CHUNK_SIZE, seq++) {
		size_t n = min(len - offs, (size_t)LOG_CHUNK_SIZE);
		json_object *json = json_object_new_object();

		json_object_object_add(json, "type", json_object_new_string("log"));
		json_object_object_add(json, "deployment", json_object_new_int(id));
		json_object_object_add(json, "seq", json_object_new_int(seq));
		json_object_object_add(json, "last",
				       json_object_new_boolean(offs + n >= len));
		json_object_object_add(json, "text",
				       json_object_new_string_len(log + offs, n));
		send_json(json);
	}
}

static void send_hello(void)
{
	json_object *json = json_object_new_object();
	json_object *attributes = json_object_new_object();
	struct dict_entry *entry;
	update_state_t state;

	pthread_mutex_lock(&srv.lock);
	state = srv.ustate;
	pthread_mutex_unlock(&srv.lock);

	json_object_object_add(json, "type", json_object_new_string("hello"));
	json_object_object_add(json, "swupdate", json_object_new_string(
		STR(VERSION) "." STR(VERSION_PATCHLEVEL) SUBLEVEL_STR STR(VERSION_EXTRAVERSION)));
	if (is_valid_state(state))
		json_object_object_add(json, "ustate",
				       json_object_new_string(get_state_string(state)));
	if (srv.slotvar) {
		char *slot = bootloader_env_get(srv.slotvar);
		if (slot) {
			json_object_object_add(json, "slot", json_object_new_string(slot));
			free(slot);
		}
	}
	if (srv.bootcountvar) {
		char *bootcount = bootloader_env_get(srv.bootcountvar);
		if (bootcount) {
			json_object_object_add(json, "bootcount",
					       json_object_new_int(atoi(bootcount)));
			free(bootcount);
		}
	}
	LIST_FOREACH(entry, &srv.identify, next) {
		json_object_object_add(attributes, dict_entry_get_key(entry),
			json_object_new_string(dict_entry_get_value(entry)));
	}
	json_object_object_add(json, "attributes", attributes);
	if (srv.conn_key)
		json_object_object_add(json, "key", json_object_new_string(srv.conn_key->pub));
	/* Before the welcome the queue is closed for anything else */
	send_json_force(json, true);
}

/*
 * Messages of the server, websocket thread
 */
/*
 * Metrics: numbers about the device, sent when the server asks for them
 * in welcome. SWUpdate does not measure anything: it sends the variables
 * of a namespace of libubootenv, which a program on the device fills
 * (fw_setenv -m <namespace>, or the library). Who may write them is
 * ruled there.
 */
#define METRICS_MAX		32	/* values in a sample */
#define METRICS_NAME_MAX	40

static bool metric_name_valid(const char *name)
{
	size_t i, len = strlen(name);

	if (!len || len > METRICS_NAME_MAX || name[0] < 'a' || name[0] > 'z')
		return false;
	for (i = 1; i < len; i++) {
		char c = name[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		      c == '_' || c == '.'))
			return false;
	}
	return true;
}

static void send_metrics(void)
{
	struct uboot_ctx *ctx = NULL;
	json_object *json, *values;
	void *entry = NULL;
	int count = 0;

	if (swupdate_vars_initialize(&ctx, srv.metrics_ns)) {
		if (ctx)
			libuboot_exit(ctx);
		return;
	}

	values = json_object_new_object();
	while ((entry = libuboot_iterator(ctx, entry)) != NULL) {
		const char *name = libuboot_getname(entry);
		const char *value = libuboot_getvalue(entry);
		char *end;
		double number;

		if (!name || !value)
			continue;
		errno = 0;
		number = strtod(value, &end);
		if (!metric_name_valid(name) || end == value || *end != '\0' ||
		    errno == ERANGE || number != number ||
		    number - number != 0) {
			TRACE("Metrics: %s=%s is not a name with a number, not sent",
			      name, value);
			continue;
		}
		if (count == METRICS_MAX) {
			WARN("Metrics: more than %d values in %s, the rest is not sent",
			     METRICS_MAX, srv.metrics_ns);
			break;
		}
		json_object_object_add(values, name, json_object_new_double(number));
		count++;
	}
	libuboot_close(ctx);
	libuboot_exit(ctx);

	if (!count) {
		json_object_put(values);
		return;
	}
	json = json_object_new_object();
	json_object_object_add(json, "type", json_object_new_string("metrics"));
	json_object_object_add(json, "values", values);
	send_json(json);
}

static void handle_welcome(json_object *json)
{
	json_object *obj;
	int open = 0;
	int end_id;
	const char *end_state;

	if (json_object_object_get_ex(json, "heartbeat", &obj)) {
		int heartbeat = json_object_get_int(obj);
		if (heartbeat >= 5 && heartbeat <= 3600)
			srv.heartbeat = heartbeat;
	}
	if (json_object_object_get_ex(json, "open", &obj))
		open = json_object_get_int(obj);
	/* How often the server wants metrics; not at all without it */
	srv.metrics_interval = 0;
	if (srv.metrics_ns && json_object_object_get_ex(json, "metrics", &obj)) {
		int interval = json_object_get_int(obj);
		if (interval >= 10 && interval <= 86400)
			srv.metrics_interval = interval;
	}

	srv.welcomed = true;
	srv.backoff = RECONNECT_MIN;
	srv.last_ping = now_monotonic();
	INFO("Connected to the server, heartbeat %d s", srv.heartbeat);
	pthread_mutex_lock(&srv.txlock);
	srv.txopen = true;
	pthread_mutex_unlock(&srv.txlock);
	key_welcomed();

	pthread_mutex_lock(&srv.lock);
	if (!srv.restart_seen) {
		/*
		 * After a restart the update state tells how a deployment
		 * ended: the one whose number was stored before the
		 * restart, else the one that the server has open. This is
		 * said once: the state is not the result of a deployment
		 * that the server opens later.
		 */
		int id = srv.stored_id > 0 ? srv.stored_id : open;

		srv.restart_seen = true;
		if (id > 0) {
			switch (srv.ustate) {
			case STATE_TESTING:
				srv.end_id = id;
				srv.end_state = "success";
				srv.end_initial = true;
				srv.end_reset = true;
				break;
			case STATE_FAILED:
				srv.end_id = id;
				srv.end_state = "failure";
				srv.end_initial = true;
				srv.end_reset = true;
				break;
			case STATE_INSTALLED:
				/* Installed and waiting for the restart */
				srv.done_id = id;
				break;
			default:
				break;
			}
		}
	}
	end_id = srv.end_id;
	end_state = srv.end_state;
	pthread_mutex_unlock(&srv.lock);

	if (end_id)
		send_status(end_id, end_state, -1, NULL);
}

static struct deployment *parse_deploy(json_object *json)
{
	struct deployment *dep;
	json_object *obj, *release, *artifacts;
	int swus = 0;

	dep = calloc(1, sizeof(*dep));
	if (!dep)
		return NULL;
	if (!json_object_object_get_ex(json, "deployment", &obj) ||
	    (dep->id = json_object_get_int(obj)) <= 0)
		goto malformed;
	if (json_object_object_get_ex(json, "kind", &obj) &&
	    json_object_is_type(obj, json_type_string))
		dep->soft = !strcmp(json_object_get_string(obj), "soft");
	if (json_object_object_get_ex(json, "log", &obj))
		dep->log = json_object_get_boolean(obj);
	if (json_object_object_get_ex(json, "release", &release) &&
	    json_object_is_type(release, json_type_object)) {
		if (json_object_object_get_ex(release, "name", &obj) &&
		    json_object_is_type(obj, json_type_string))
			dep->name = strdup(json_object_get_string(obj));
		if (json_object_object_get_ex(release, "version", &obj) &&
		    json_object_is_type(obj, json_type_string))
			dep->version = strdup(json_object_get_string(obj));
	}
	if (!json_object_object_get_ex(json, "artifacts", &artifacts) ||
	    !json_object_is_type(artifacts, json_type_array))
		goto malformed;

	dep->count = json_object_array_length(artifacts);
	dep->artifacts = calloc(dep->count ? dep->count : 1, sizeof(*dep->artifacts));
	if (!dep->artifacts)
		goto malformed;
	for (int i = 0; i < dep->count; i++) {
		json_object *item = json_object_array_get_idx(artifacts, i);
		json_object *filename, *url, *kind;
		struct artifact *art = &dep->artifacts[i];

		if (!json_object_is_type(item, json_type_object) ||
		    !json_object_object_get_ex(item, "filename", &filename) ||
		    !json_object_object_get_ex(item, "url", &url) ||
		    !json_object_object_get_ex(item, "kind", &kind) ||
		    !json_object_is_type(filename, json_type_string) ||
		    !json_object_is_type(url, json_type_string) ||
		    !json_object_is_type(kind, json_type_string))
			goto malformed;
		art->filename = strdup(json_object_get_string(filename));
		art->url = strdup(json_object_get_string(url));
		art->zck = !strcmp(json_object_get_string(kind), "zck");
		if (!art->zck && strcmp(json_object_get_string(kind), "swu"))
			goto malformed;
		if (!art->zck)
			swus++;
		if (json_object_object_get_ex(item, "sha1", &obj) &&
		    json_object_is_type(obj, json_type_string))
			art->sha1 = strdup(json_object_get_string(obj));
		if (json_object_object_get_ex(item, "size", &obj))
			art->size = json_object_get_int64(obj);
		if (!art->filename || !art->url)
			goto malformed;
	}
	if (swus != 1)
		goto malformed;
	return dep;

malformed:
	ERROR("Malformed deployment from the server");
	free_deployment(dep);
	return NULL;
}

static void handle_deploy(json_object *json)
{
	struct deployment *dep = parse_deploy(json);
	bool known;

	if (!dep)
		return;

	pthread_mutex_lock(&srv.lock);
	known = dep->id == srv.current_id || dep->id == srv.done_id ||
		dep->id == srv.end_id ||
		(srv.pending && srv.pending->id == dep->id);
	if (!known) {
		free_deployment(srv.pending);
		srv.pending = dep;
	}
	pthread_mutex_unlock(&srv.lock);

	if (known) {
		/* Sent again by the server, it is in work or done */
		free_deployment(dep);
		return;
	}
	INFO("Deployment %d received from the server", dep->id);
	send_status(dep->id, "received", -1, NULL);
	suricatta_wakeup();
}

static void handle_cancel(json_object *json)
{
	json_object *obj;
	const char *answer = "canceled";
	int id;

	if (!json_object_object_get_ex(json, "deployment", &obj))
		return;
	id = json_object_get_int(obj);

	/*
	 * The answer is not remembered as the end of a deployment: it must
	 * not replace an end that waits for the server's ack. If it is
	 * lost, the server sends the cancel again when the device connects.
	 */
	pthread_mutex_lock(&srv.lock);
	if (srv.end_id && id == srv.end_id) {
		/*
		 * Ended already, and the server does not know yet: it is
		 * told again how. This is the case of a cancel that comes
		 * while the device restarts into the new software.
		 */
		answer = srv.end_state;
	} else if (srv.pending && srv.pending->id == id) {
		/* Not started: drop it */
		free_deployment(srv.pending);
		srv.pending = NULL;
	} else if (id == srv.current_id && srv.phase == PHASE_DOWNLOADING) {
		/* The suricatta thread stops the download and answers */
		srv.cancel = true;
		answer = NULL;
	} else if (id == srv.current_id || id == srv.done_id) {
		/* Installing or installed: too late */
		answer = "rejected";
	}
	pthread_mutex_unlock(&srv.lock);

	INFO("Server cancels deployment %d: %s", id, answer ? answer : "stopping the download");
	if (!answer)
		return;
	send_status(id, answer, -1, NULL);
}

static void handle_ack(json_object *json)
{
	json_object *obj;
	bool wake = false;
	int id;

	if (!json_object_object_get_ex(json, "deployment", &obj))
		return;
	id = json_object_get_int(obj);

	pthread_mutex_lock(&srv.lock);
	if (srv.end_id && id == srv.end_id) {
		srv.end_id = 0;
		srv.end_state = NULL;
		if (srv.end_initial) {
			/* The result after the restart is on the server */
			srv.end_initial = false;
			srv.done_id = id;
		}
		/*
		 * The server has the result: the update state and the
		 * stored number are reset, so that they are not reported
		 * again after a restart, for a deployment that the server
		 * opens later. Not if another installation started in the
		 * meantime: the state is its own.
		 */
		if (srv.end_reset && srv.phase == PHASE_IDLE && !srv.current_id) {
			srv.reset_state = true;
			wake = true;
		}
		srv.end_reset = false;
	}
	pthread_mutex_unlock(&srv.lock);

	if (wake)
		suricatta_wakeup();
}

/*
 * A message from the server for the log. The addresses of a deployment are
 * signed and valid on their own until they expire: they are logged without
 * their query.
 */
static void trace_message(json_object *json)
{
	json_object *copy = NULL, *artifacts, *url;

	if (json_object_object_get_ex(json, "artifacts", &artifacts) &&
	    json_object_is_type(artifacts, json_type_array) &&
	    !json_object_deep_copy(json, &copy, NULL) &&
	    json_object_object_get_ex(copy, "artifacts", &artifacts)) {
		for (size_t i = 0; i < json_object_array_length(artifacts); i++) {
			json_object *item = json_object_array_get_idx(artifacts, i);
			const char *s;
			char *shown;

			if (!json_object_object_get_ex(item, "url", &url) ||
			    !json_object_is_type(url, json_type_string))
				continue;
			s = json_object_get_string(url);
			if (!strchr(s, '?'))
				continue;
			if (asprintf(&shown, URL_FMT, URL_LOG(s)) == ENOMEM_ASPRINTF)
				shown = NULL;
			json_object_object_add(item, "url",
					       json_object_new_string(shown ? shown : ""));
			free(shown);
		}
		json = copy;
	} else if (json_object_object_get_ex(json, "artifacts", &artifacts)) {
		/* Not copied: nothing of it is logged */
		TRACE("From server: a message with artifacts");
		return;
	}
	TRACE("From server: %s", json_object_to_json_string_ext(json, JSON_C_TO_STRING_PLAIN));
	json_object_put(copy);
}

static void handle_message(const char *text, size_t len)
{
	struct json_tokener *tok = json_tokener_new();
	json_object *json, *obj;
	const char *type;

	if (!tok)
		return;
	json = json_tokener_parse_ex(tok, text, len);
	if (json_tokener_get_error(tok) != json_tokener_success ||
	    !json_object_is_type(json, json_type_object)) {
		ERROR("Message from the server is not a JSON object");
		goto out;
	}
	trace_message(json);
	if (!json_object_object_get_ex(json, "type", &obj) ||
	    !json_object_is_type(obj, json_type_string))
		goto out;
	type = json_object_get_string(obj);

	if (!strcmp(type, "welcome"))
		handle_welcome(json);
	else if (!strcmp(type, "deploy"))
		handle_deploy(json);
	else if (!strcmp(type, "cancel"))
		handle_cancel(json);
	else if (!strcmp(type, "ack"))
		handle_ack(json);
#ifdef CONFIG_SURICATTA_BITSTORT_KEY
	else if (!strcmp(type, "challenge"))
		handle_challenge(json);
	else if (!strcmp(type, "rekeyed"))
		handle_rekeyed(json);
#endif
	/* unknown types are ignored */
out:
	if (json)
		json_object_put(json);
	json_tokener_free(tok);
}

/*
 * The websocket
 */

/*
 * A message can come in several pieces: collect them, true when the
 * message is complete in srv.rxbuf. A message that is too long is
 * dropped up to its end.
 */
static bool ws_collect_message(struct lws *wsi, void *in, size_t len)
{
	bool last = lws_is_final_fragment(wsi) && !lws_remaining_packet_payload(wsi);
	char *buf;

	if (srv.rxdrop)
		goto drop;
	if (srv.rxlen + len > MAX_WS_MSG_SIZE) {
		ERROR("Message from the server too long, dropped");
		goto drop;
	}
	buf = realloc(srv.rxbuf, srv.rxlen + len + 1);
	if (!buf) {
		ERROR("OOM when receiving from the server");
		goto drop;
	}
	srv.rxbuf = buf;
	memcpy(srv.rxbuf + srv.rxlen, in, len);
	srv.rxlen += len;
	srv.rxbuf[srv.rxlen] = '\0';
	return last;
drop:
	srv.rxlen = 0;
	srv.rxdrop = !last;
	return false;
}

/* The connection is gone: when to try again */
static void ws_disconnected(const char *why)
{
	int wait = srv.backoff;

	srv.wsi = NULL;
	srv.welcomed = false;
	srv.rxlen = 0;
	srv.rxdrop = false;
	/* Not sent, and not valid on a new connection */
	ws_reset_queue(false);

	wait += rand() % (wait / 2 + 1);
	srv.next_connect = now_monotonic() + wait;
	srv.backoff = min(srv.backoff * 2, RECONNECT_MAX);
	INFO("No connection to the server (%s), next try in %d s", why, wait);
}

static int callback_bitstort(struct lws *wsi, enum lws_callback_reasons reason,
			     void *user, void *in, size_t len)
{
	switch (reason) {
	case LWS_CALLBACK_CLIENT_APPEND_HANDSHAKE_HEADER: {
		unsigned char **p = (unsigned char **)in, *end = (*p) + len;
		const char *scheme = srv.targettoken ? "TargetToken" : "GatewayToken";
		const char *token = srv.targettoken ? srv.targettoken : srv.gatewaytoken;
		char *value;

#ifdef CONFIG_SSL_IMPL_OPENSSL
		/*
		 * Before anything is sent on the connection: a token must
		 * not reach a server with another key.
		 */
		if (channel_data_defaults.pinnedpubkey &&
		    !pin_matches(wsi, channel_data_defaults.pinnedpubkey))
			return -1;
#endif
		if (srv.conn_key) {
			/* The key is proven after the upgrade */
			scheme = "DeviceKey";
			token = "";
		}
		if (!token)
			break;	/* a client certificate */
		if (asprintf(&value, "%s%s%s", scheme, *token ? " " : "", token) == ENOMEM_ASPRINTF)
			return -1;
		if (lws_add_http_header_by_token(wsi, WSI_TOKEN_HTTP_AUTHORIZATION,
						 (unsigned char *)value, strlen(value), p, end)) {
			free(value);
			return -1;
		}
		free(value);
		break;
	}
	case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
		if (wsi == srv.wsi || !srv.wsi)
			ws_disconnected(in ? (const char *)in : "connection error");
		break;
	case LWS_CALLBACK_CLIENT_ESTABLISHED:
		srv.last_rx = now_monotonic();
		/* hello is the first message on a connection */
		ws_reset_queue(false);
		send_hello();
		break;
	case LWS_CALLBACK_CLIENT_RECEIVE:
		srv.last_rx = now_monotonic();
		if (!ws_collect_message(wsi, in, len))
			break;
		srv.rxlen = 0;
		handle_message(srv.rxbuf, strlen(srv.rxbuf));
		break;
	case LWS_CALLBACK_CLIENT_RECEIVE_PONG:
		srv.last_rx = now_monotonic();
		break;
	case LWS_CALLBACK_WS_PEER_INITIATED_CLOSE:
		if (len >= 2) {
			int code = ((unsigned char *)in)[0] << 8 | ((unsigned char *)in)[1];
			if (code == WS_CLOSE_REVOKED) {
				WARN("The server refuses this device");
				srv.backoff = RECONNECT_MAX;
			} else if (code == WS_CLOSE_KEY_PENDING ||
				   code == WS_CLOSE_KEY_REJECTED) {
				key_refused(code == WS_CLOSE_KEY_REJECTED);
			}
		}
		break;
	case LWS_CALLBACK_CLIENT_CLOSED:
		if (wsi == srv.wsi)
			ws_disconnected("closed");
		break;
	case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
		/* Another thread queued a message */
		if (srv.wsi)
			lws_callback_on_writable(srv.wsi);
		break;
	case LWS_CALLBACK_CLIENT_WRITEABLE: {
		struct txmsg *msg;
		bool more;
		int ret;

		pthread_mutex_lock(&srv.txlock);
		msg = STAILQ_FIRST(&srv.txqueue);
		if (msg) {
			STAILQ_REMOVE_HEAD(&srv.txqueue, next);
			srv.txcount--;
		}
		more = !STAILQ_EMPTY(&srv.txqueue);
		pthread_mutex_unlock(&srv.txlock);
		if (!msg)
			break;
		ret = lws_write(wsi, msg->buf + LWS_PRE, msg->len, msg->type);
		free(msg);
		if (ret < 0)
			return -1;
		if (more)
			lws_callback_on_writable(wsi);
		break;
	}
	default:
		break;
	}
	return lws_callback_http_dummy(wsi, reason, user, in, len);
}

static const struct lws_protocols protocols[] = {
	{ WS_PROTOCOL, callback_bitstort, 0, 0, },
	{ NULL, NULL, 0, 0 }
};

static void ws_connect(void)
{
	struct lws_client_connect_info i;
	const char *prot, *address, *prefix;
	char *url, *path = NULL, *host = NULL;
	int port = 0;
	bool ipv6;

	url = strdup(srv.url);
	if (!url)
		return;
	/* lws_parse_uri changes the string */
	if (lws_parse_uri(url, &prot, &address, &port, &prefix)) {
		ERROR("URL of the server seems wrong: %s", srv.url);
		goto out;
	}
	while (*prefix == '/')
		prefix++;
	if (asprintf(&path, "/%s%s%s/device/v1/%s", prefix,
		     (*prefix && prefix[strlen(prefix) - 1] != '/') ? "/" : "",
		     srv.tenant, srv.device_id) == ENOMEM_ASPRINTF) {
		path = NULL;
		goto out;
	}

	/*
	 * The server builds the download addresses from the Host header,
	 * so the port must be in it. lws_parse_uri removed the brackets of
	 * an IPv6 address: they are needed again in front of the port.
	 */
	ipv6 = strchr(address, ':') != NULL;
	if (asprintf(&host, "%s%s%s:%d", ipv6 ? "[" : "", address,
		     ipv6 ? "]" : "", port) == ENOMEM_ASPRINTF) {
		host = NULL;
		goto out;
	}

	memset(&i, 0, sizeof(i));
	i.context = srv.context;
	i.address = address;
	i.port = port;
	i.path = path;
	i.host = host;
	i.origin = NULL;
	i.protocol = protocols[0].name;
	i.local_protocol_name = protocols[0].name;
	i.pwsi = &srv.wsi;
	if (channel_data_defaults.iface)
		i.iface = channel_data_defaults.iface;
	if (!strcmp(prot, "https") || !strcmp(prot, "wss")) {
		i.ssl_connection = LCCSCF_USE_SSL;
		if (!channel_data_defaults.strictssl)
			i.ssl_connection |= LCCSCF_ALLOW_SELFSIGNED |
					    LCCSCF_SKIP_SERVER_CERT_HOSTNAME_CHECK |
					    LCCSCF_ALLOW_INSECURE;
	}

	if (srv.keyfile)
		key_select();
	TRACE("Connecting to %s://%s%s", prot, host, path);
	if (!lws_client_connect_via_info(&i) && !srv.next_connect) {
		/* Failed at once and no callback told so */
		ws_disconnected("cannot connect");
	}
out:
	free(host);
	free(path);
	free(url);
}

#if LWS_LIBRARY_VERSION_NUMBER >= 4001000
static void ws_wakeup(lws_sorted_usec_list_t *sul)
{
	(void)sul;
}
#endif

static void *ws_thread(void __attribute__ ((__unused__)) *data)
{
	struct lws_context_creation_info info;

	memset(&info, 0, sizeof(info));
	info.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
	info.port = CONTEXT_PORT_NO_LISTEN;
	info.protocols = protocols;
	info.client_ssl_ca_filepath = channel_data_defaults.cafile;
	info.client_ssl_cert_filepath = channel_data_defaults.sslcert;
	info.client_ssl_private_key_filepath = channel_data_defaults.sslkey;

	srv.context = lws_create_context(&info);
	if (!srv.context) {
		ERROR("libwebsockets cannot be initialized, no connection to the server");
		return NULL;
	}

	for (;;) {
		time_t now = now_monotonic();

		if (!srv.wsi && now >= srv.next_connect) {
			/*
			 * If the connection fails without any callback,
			 * do not try again at once
			 */
			srv.next_connect = 0;
			ws_connect();
			if (!srv.wsi && !srv.next_connect)
				srv.next_connect = now + srv.backoff;
		}

		if (srv.wsi && srv.welcomed) {
			if (now - srv.last_rx > 2 * srv.heartbeat + 10) {
				WARN("Server is silent, closing the connection");
				lws_set_timeout(srv.wsi, PENDING_TIMEOUT_USER_OK,
						LWS_TO_KILL_ASYNC);
				srv.last_rx = now;
			} else if (now - srv.last_ping >= srv.heartbeat) {
				srv.last_ping = now;
				ws_queue(LWS_WRITE_PING, NULL, 0, false);
			}
			/*
			 * The time of the next sample outlives a connection: a
			 * device that reconnects often does not send more.
			 */
			if (srv.metrics_interval && now >= srv.next_metrics) {
				srv.next_metrics = now + srv.metrics_interval;
				send_metrics();
			}
		}

#if LWS_LIBRARY_VERSION_NUMBER >= 4001000
		/*
		 * lws_service() ignores its timeout since lws 3.2 and sleeps
		 * until the next lws event: schedule one to return in time.
		 */
		lws_sul_schedule(srv.context, 0, &srv.sul_wakeup, ws_wakeup,
				 (lws_usec_t)1000 * LWS_US_PER_MS);
#endif
		if (lws_service(srv.context, 1000) < 0) {
			ERROR("libwebsockets failed, no connection to the server");
			sleep(RECONNECT_MIN);
		}
	}

	return NULL;
}

/*
 * Installing, suricatta thread
 */
static char *install_log;
static size_t install_log_len;

static int server_update_status_callback(ipc_message *msg)
{
	const char *desc = msg->data.status.desc;
	size_t len = strlen(desc);

	/* Collect what the installer says, for the log the server gets */
	if (!len || !install_log || install_log_len + len + 2 > MAX_LOG_SIZE)
		return 0;
	memcpy(install_log + install_log_len, desc, len);
	install_log_len += len;
	install_log[install_log_len++] = '\n';
	install_log[install_log_len] = '\0';

	return 0;
}

/*
 * Thread that listens to SWUpdate's progress interface, as the progress
 * tools do, for the steps of the installation. The SWU is installed
 * while it is downloaded, so both go on at the same time.
 */
static void *progress_thread(void __attribute__ ((__unused__)) *data)
{
	struct progress_msg msg;
	int fd = -1;

	while (1) {
		if (fd < 0)
			fd = progress_ipc_connect(true);
		if (fd < 0) {
			sleep(1);
			continue;
		}
		if (progress_ipc_receive(&fd, &msg) <= 0)
			continue;

		pthread_mutex_lock(&srv.lock);
		if (srv.current_id && msg.nsteps > 0) {
			struct progress *p = &srv.prog;
			unsigned int step = min(msg.cur_step, msg.nsteps);
			unsigned int percent = min(msg.cur_percent, 100u);

			p->steps = msg.nsteps;
			p->step = step;
			p->inst = (int)(((step ? step - 1 : 0) * 100 + percent) / msg.nsteps);
			if (msg.status == SUCCESS)
				p->inst = 100;
			strlcpy(p->image, msg.cur_image, sizeof(p->image));
			send_progress_locked();
		}
		pthread_mutex_unlock(&srv.lock);
	}

	return NULL;
}

/* Called by the channel for each piece of the SWU */
static size_t server_check_during_dwl(char  __attribute__ ((__unused__)) *streamdata,
				      size_t size,
				      size_t nmemb,
				      void  __attribute__ ((__unused__)) *data)
{
	bool cancel;
	int id;

	pthread_mutex_lock(&srv.lock);
	cancel = srv.cancel;
	id = srv.current_id;
	pthread_mutex_unlock(&srv.lock);
	if (cancel)
		return 0;	/* stops the download */

	srv.dwl_done += size * nmemb;
	if (srv.dwl_size > 0) {
		int percent = (int)(srv.dwl_done * 100 / srv.dwl_size);

		if (percent > 100)
			percent = 100;
		if (percent >= srv.dwl_percent + 10) {
			srv.dwl_percent = percent - percent % 10;
			send_status(id, "downloading", srv.dwl_percent, NULL);
		}
		pthread_mutex_lock(&srv.lock);
		srv.prog.dwl = percent;
		send_progress_locked();
		pthread_mutex_unlock(&srv.lock);
	}
	return size * nmemb;
}

static server_op_res_t server_has_pending_action(int *action_id)
{
	bool reset, pending;

	pthread_mutex_lock(&srv.lock);
	reset = srv.reset_state;
	srv.reset_state = false;
	pending = srv.pending != NULL;
	if (pending)
		*action_id = srv.pending->id;
	pthread_mutex_unlock(&srv.lock);

	if (reset) {
		/*
		 * The server has the result of the update. As the hawkBit
		 * backend does, the state is set to STATE_OK and not removed:
		 * it can be required by the bootloader.
		 */
		swupdate_vars_set(ACTION_VAR, NULL, NULL);
		if (save_state(STATE_OK) != SERVER_OK)
			ERROR("Error while resetting update state on persistent storage.");
		pthread_mutex_lock(&srv.lock);
		srv.ustate = STATE_OK;
		pthread_mutex_unlock(&srv.lock);
	}

	return pending ? SERVER_UPDATE_AVAILABLE : SERVER_OK;
}

static server_op_res_t server_install_update(void)
{
	struct deployment *dep;
	struct artifact *swu = NULL;
	channel_data_t channel_data = channel_data_defaults;
	server_op_res_t result = SERVER_EERR;
	const char *failure = NULL;
	char idstr[16];
	bool cancelled, toolate;

	pthread_mutex_lock(&srv.lock);
	dep = srv.pending;
	srv.pending = NULL;
	if (dep) {
		srv.current_id = dep->id;
		srv.phase = PHASE_DOWNLOADING;
		srv.cancel = false;
		memset(&srv.prog, 0, sizeof(srv.prog));
		memset(&srv.prog_sent, 0, sizeof(srv.prog_sent));
		srv.prog_sent.dwl = srv.prog_sent.inst = -PROGRESS_POINTS;
	}
	pthread_mutex_unlock(&srv.lock);
	if (!dep)
		return SERVER_OK;	/* cancelled in the meantime */

	snprintf(idstr, sizeof(idstr), "%d", dep->id);
	if (swupdate_vars_set(ACTION_VAR, idstr, NULL))
		WARN("The deployment's number cannot be stored");

	install_log = calloc(1, MAX_LOG_SIZE);
	install_log_len = 0;

	/*
	 * The ZCK files of a delta update are not downloaded here: the
	 * delta handler asks for them by name and gets the address.
	 */
	for (int i = 0; i < dep->count; i++) {
		struct artifact *art = &dep->artifacts[i];

		if (!art->zck) {
			swu = art;
			continue;
		}
		if (swupdate_dwl_url(art->filename, art->url)) {
			failure = "The address of a ZCK file cannot be passed to the downloader";
			goto end;
		}
	}

	channel_data.url = swu->url;
	/* The addresses are signed, the token is for the server only */
	channel_data.auth_token = NULL;
	channel_data.dwlwrdata = server_check_during_dwl;
	if (asprintf(&channel_data.info,
		     "{\"server\": \"%s\", \"update\": \"%s\", \"part\": \"os\", "
		     "\"version\": \"%s\", \"name\": \"%s\", \"id\": \"%d\"}",
		     SERVER_NAME, dep->soft ? "attempt" : "forced",
		     dep->version ? dep->version : "", dep->name ? dep->name : "",
		     dep->id) == ENOMEM_ASPRINTF) {
		channel_data.info = NULL;
		failure = "Out of memory";
		goto end;
	}

	srv.dwl_size = swu->size;
	srv.dwl_done = 0;
	srv.dwl_percent = 0;
	send_status(dep->id, "downloading", 0, NULL);

	/*
	 * The SWU is streamed into the installer, so it is installed while
	 * it is downloaded: the installer has the last word.
	 */
	channel_op_res_t cresult = srv.channel->get_file(srv.channel, (void *)&channel_data);

	pthread_mutex_lock(&srv.lock);
	cancelled = srv.cancel;
	srv.phase = PHASE_INSTALLING;
	pthread_mutex_unlock(&srv.lock);

	if (map_channel_retcode(cresult) != SERVER_OK) {
		/* this is called to collect the errors */
		ipc_wait_for_complete(server_update_status_callback);
		if (!cancelled)
			failure = "Download of the SWU failed";
		goto end;
	}

#ifdef CONFIG_SURICATTA_SSL
	if (swu->sha1 && strncmp((char *)&channel_data.sha1hash, swu->sha1,
				 SWUPDATE_SHA_DIGEST_LENGTH * 2) != 0) {
		ERROR("Checksum does not match: Should be '%s', but actually is '%s'.",
		      swu->sha1, channel_data.sha1hash);
		ipc_wait_for_complete(server_update_status_callback);
		failure = "Checksum of the SWU does not match";
		goto end;
	}
#endif

	send_status(dep->id, "installing", -1, NULL);
	switch (ipc_wait_for_complete(server_update_status_callback)) {
	case FAILURE:
		failure = "Installation failed";
		break;
	default:
		result = SERVER_OK;
		break;
	}

end:
	pthread_mutex_lock(&srv.lock);
	cancelled = srv.cancel && result != SERVER_OK;
	toolate = srv.cancel && result == SERVER_OK;
	srv.cancel = false;
	srv.current_id = 0;
	if (result == SERVER_OK) {
		srv.phase = PHASE_INSTALLED;
		srv.done_id = dep->id;
	} else {
		srv.phase = PHASE_IDLE;
	}
	pthread_mutex_unlock(&srv.lock);

	if (result == SERVER_OK) {
		/* A cancel that came when the download was through */
		if (toolate)
			send_status(dep->id, "rejected", -1, NULL);
		/* What the installer said, if the server asked for it */
		if (dep->log && install_log && install_log_len)
			send_log(dep->id, install_log);
		send_status(dep->id, "installed", -1, "Installed, waiting for the restart");
	} else if (cancelled) {
		INFO("Deployment %d cancelled by the server", dep->id);
		send_end(dep->id, "canceled", true, NULL);
	} else {
		ERROR("Deployment %d failed: %s", dep->id, failure ? failure : "");
		/*
		 * The installer set the update state to failed. It and the
		 * stored number are kept until the server acknowledges the
		 * failure: after a restart in the meantime, the failure is
		 * reported again for this deployment.
		 */
		if (install_log && install_log_len)
			send_log(dep->id, install_log);
		send_end(dep->id, "failure", true, failure);
	}

	free(install_log);
	install_log = NULL;
	free(channel_data.info);
	free_deployment(dep);

	if (result == SERVER_OK) {
		ipc_message msg;

		INFO("Update successful, executing post-update actions.");
		memset(&msg, 0, sizeof(msg));
		if (ipc_postupdate(&msg) != 0) {
			result = SERVER_EERR;
		} else {
			result = msg.type == ACK ? SERVER_OK : SERVER_EERR;
			DEBUG("%s", msg.data.msg);
		}
	}
	return result;
}

static server_op_res_t server_send_target_data(void)
{
	/* The attributes are sent in hello */
	return SERVER_OK;
}

static unsigned int server_get_polling_interval(void)
{
	/*
	 * Nothing is polled: the websocket thread wakes suricatta up.
	 * This is just how long suricatta sleeps without news.
	 */
	return 3600;
}

static void server_print_help(void)
{
	fprintf(
	    stdout,
	    "\t  -t, --tenant        * Set the tenant.\n"
	    "\t  -u, --url           * Host and port of the Bitstort server, e.g.,\n"
	    "\t                        https://bitstort.example.com\n"
	    "\t  -i, --id            * The device ID to communicate to the server.\n"
	    "\t  -c, --confirm         Confirm update status to server: 1=AGAIN,\n"
	    "\t                        2=SUCCESS, 3=FAILED\n"
	    "\t  -x, --nocheckcert     Do not abort on flawed server certificates.\n"
	    "\t  -r, --retry           Resume and retry interrupted downloads\n"
	    "\t                        (default: %d tries).\n"
	    "\t  -w, --retrywait       Time to wait prior to retry and resume a\n"
	    "\t                        download (default: %ds).\n"
	    "\t  -k, --targettoken     Set target token.\n"
	    "\t  -g, --gatewaytoken    Set gateway token.\n"
	    "\t  -K, --keyfile         File with the device's key, to enrol at the\n"
	    "\t                        server without a token. Created if missing.\n"
	    "\t  -f, --interface       Set the network interface to connect to the server.\n"
	    "\t  --identify <name> <value> Set an attribute sent to the server.\n",
	    channel_data_defaults.retries,
	    channel_data_defaults.retry_sleep);
}

static int server_bitstort_settings(void *elem, void  __attribute__ ((__unused__)) *data)
{
	char tmp[SWUPDATE_GENERAL_STRING_SIZE];

	GET_FIELD_STRING_RESET(LIBCFG_PARSER, elem, "tenant", tmp);
	if (strlen(tmp))
		SETSTRING(srv.tenant, tmp);
	GET_FIELD_STRING_RESET(LIBCFG_PARSER, elem, "id", tmp);
	if (strlen(tmp))
		SETSTRING(srv.device_id, tmp);
	GET_FIELD_STRING_RESET(LIBCFG_PARSER, elem, "url", tmp);
	if (strlen(tmp))
		SETSTRING(srv.url, tmp);
	GET_FIELD_STRING_RESET(LIBCFG_PARSER, elem, "targettoken", tmp);
	if (strlen(tmp))
		SETSTRING(srv.targettoken, tmp);
	GET_FIELD_STRING_RESET(LIBCFG_PARSER, elem, "gatewaytoken", tmp);
	if (strlen(tmp))
		SETSTRING(srv.gatewaytoken, tmp);
	GET_FIELD_STRING_RESET(LIBCFG_PARSER, elem, "keyfile", tmp);
	if (strlen(tmp))
		SETSTRING(srv.keyfile, tmp);
	GET_FIELD_STRING_RESET(LIBCFG_PARSER, elem, "keycurve", tmp);
	if (strlen(tmp))
		SETSTRING(srv.keycurve, tmp);
	/* Variables of the bootloader with the running slot and the boot counter */
	/* Namespace of libubootenv with the metrics to send */
	GET_FIELD_STRING_RESET(LIBCFG_PARSER, elem, "metrics-namespace", tmp);
	if (strlen(tmp))
		SETSTRING(srv.metrics_ns, tmp);
	GET_FIELD_STRING_RESET(LIBCFG_PARSER, elem, "slot-variable", tmp);
	if (strlen(tmp))
		SETSTRING(srv.slotvar, tmp);
	GET_FIELD_STRING_RESET(LIBCFG_PARSER, elem, "bootcount-variable", tmp);
	if (strlen(tmp))
		SETSTRING(srv.bootcountvar, tmp);

	channel_settings(elem, &channel_data_defaults);

	return 0;
}

static server_op_res_t server_start(const char *fname, int argc, char *argv[])
{
	update_state_t update_state = STATE_NOT_AVAILABLE;
	int choice = 0;

	LIST_INIT(&srv.identify);
	STAILQ_INIT(&srv.txqueue);

	if (fname) {
		swupdate_cfg_handle handle;
		swupdate_cfg_init(&handle);
		if (swupdate_cfg_read_file(&handle, fname) == 0) {
			read_module_settings(&handle, "suricatta", server_bitstort_settings, NULL);
			read_module_settings(&handle, "bitstort", server_bitstort_settings, NULL);
			read_module_settings(&handle, "identify", settings_into_dict, &srv.identify);
		}
		swupdate_cfg_destroy(&handle);
	}

	if (loglevel >= DEBUGLEVEL)
		channel_data_defaults.debug = true;

	optind = 1;
	opterr = 0;
	while ((choice = getopt_long(argc, argv, "t:i:c:u:xr:w:k:g:K:f:S:",
				     long_options, NULL)) != -1) {
		switch (choice) {
		case 't':
			SETSTRING(srv.tenant, optarg);
			break;
		case 'i':
			SETSTRING(srv.device_id, optarg);
			break;
		case 'k':
			SETSTRING(srv.targettoken, optarg);
			break;
		case 'g':
			SETSTRING(srv.gatewaytoken, optarg);
			break;
		case 'K':
			SETSTRING(srv.keyfile, optarg);
			break;
		case 'c':
			update_state = (unsigned int)*optarg;
			switch (update_state) {
			case STATE_INSTALLED:
			case STATE_TESTING:
			case STATE_FAILED:
				break;
			default:
				ERROR("Error: Invalid update status given.");
				suricatta_print_help();
				exit(EXIT_FAILURE);
			}
			break;
		case 'u':
			SETSTRING(srv.url, optarg);
			break;
		case 'x':
			channel_data_defaults.strictssl = false;
			break;
		case 'r':
			channel_data_defaults.retries =
			    (unsigned char)strtoul(optarg, NULL, 10);
			break;
		case 'w':
			channel_data_defaults.retry_sleep =
			    (unsigned int)strtoul(optarg, NULL, 10);
			break;
		case 'f':
			SETSTRING(channel_data_defaults.iface, optarg);
			break;
		case '3':
			if (optind >= argc)
				return SERVER_EINIT;
			if (dict_insert_value(&srv.identify, optarg, argv[optind++]) < 0)
				return SERVER_EINIT;
			break;
		case 'S':
		case '?':
			break;
		}
	}

	if (!srv.tenant || !srv.device_id || !srv.url) {
		ERROR("Mandatory arguments missing!");
		suricatta_print_help();
		return SERVER_EINIT;
	}
	if (optind < argc) {
		ERROR("Unused argument(s) given to suricatta (-u), see --help.");
		suricatta_print_help();
		return SERVER_EINIT;
	}
	/*
	 * libwebsockets takes the name to check in the server's certificate
	 * from the Host header, up to the first colon: an IPv6 address
	 * cannot be checked. Refused, rather than connecting without the
	 * check.
	 */
	if (channel_data_defaults.strictssl &&
	    (!strncmp(srv.url, "https://[", 9) || !strncmp(srv.url, "wss://[", 7))) {
		ERROR("The certificate of a server given by an IPv6 address cannot be "
		      "checked: use a host name in the URL, or -x");
		return SERVER_EINIT;
	}
	if (channel_data_defaults.pinnedpubkey) {
#ifdef CONFIG_SSL_IMPL_OPENSSL
		if (!pin_wellformed(channel_data_defaults.pinnedpubkey)) {
			ERROR("pinnedpubkey must be sha256// and the SHA-256 of the "
			      "server's public key in base64, several separated by ';'");
			return SERVER_EINIT;
		}
		if (strncmp(srv.url, "https://", 8) && strncmp(srv.url, "wss://", 6)) {
			ERROR("pinnedpubkey is set, but the URL is not https://");
			return SERVER_EINIT;
		}
#else
		ERROR("pinnedpubkey needs SWUpdate built with OpenSSL");
		return SERVER_EINIT;
#endif
	}
	if (srv.metrics_ns && !swupdate_vars_namespace_exists(srv.metrics_ns)) {
		ERROR("metrics-namespace %s is not in %s, no metrics are sent",
		      srv.metrics_ns, get_fwenv_config());
		free(srv.metrics_ns);
		srv.metrics_ns = NULL;
	}
	if (srv.targettoken && srv.gatewaytoken) {
		ERROR("both target and gateway tokens have been provided, "
		      "but just one at a time is supported.");
		return SERVER_EINIT;
	}
	if (srv.keyfile) {
#ifdef CONFIG_SURICATTA_BITSTORT_KEY
		int ret;

		if (srv.targettoken || srv.gatewaytoken) {
			ERROR("a token and a key file have been provided, "
			      "but just one at a time is supported.");
			return SERVER_EINIT;
		}
		if (!srv.keycurve || !strcasecmp(srv.keycurve, "P-384")) {
			srv.keycurve_nid = NID_secp384r1;
		} else if (!strcasecmp(srv.keycurve, "P-256")) {
			srv.keycurve_nid = NID_X9_62_prime256v1;
		} else {
			ERROR("keycurve must be P-256 or P-384, not %s", srv.keycurve);
			return SERVER_EINIT;
		}
		if (asprintf(&srv.newkeyfile, "%s.new", srv.keyfile) == ENOMEM_ASPRINTF)
			return SERVER_EINIT;
		ret = key_load(srv.keyfile, &srv.key);
		if (ret == -ENOENT) {
			INFO("No device key in %s, creating one", srv.keyfile);
			ret = key_create(srv.keyfile, &srv.key);
		}
		if (ret)
			return SERVER_EINIT;
		INFO("Device key: ECDSA %s, fingerprint (SHA-256) %s",
		     srv.key.curve, srv.key.fingerprint);
#else
		ERROR("a key file needs CONFIG_SURICATTA_BITSTORT_KEY");
		return SERVER_EINIT;
#endif
	}

	/* The channel downloads the SWU */
	if (channel_curl_init() != CHANNEL_OK)
		return SERVER_EINIT;
	srv.channel = channel_new();
	if (!srv.channel)
		return SERVER_EINIT;
	if (srv.channel->open(srv.channel, &channel_data_defaults) != CHANNEL_OK) {
		(void)srv.channel->close(srv.channel);
		free(srv.channel);
		return SERVER_EINIT;
	}

	/*
	 * The update state is told to the server in hello. As for the
	 * hawkBit backend, it can be given on the command line.
	 */
	if (update_state == STATE_NOT_AVAILABLE)
		update_state = get_state();
	srv.ustate = update_state;
	if (update_state == STATE_INSTALLED || update_state == STATE_TESTING ||
	    update_state == STATE_FAILED) {
		/* The deployment that was installed before the restart */
		char *stored = swupdate_vars_get(ACTION_VAR, NULL);

		if (stored) {
			srv.stored_id = atoi(stored);
			free(stored);
		}
	}

	srand(time(NULL) ^ getpid());
	start_thread(ws_thread, NULL);
	start_thread(progress_thread, NULL);

	return SERVER_OK;
}

static server_op_res_t server_stop(void)
{
	(void)srv.channel->close(srv.channel);
	free(srv.channel);
	return SERVER_OK;
}

static server_op_res_t server_ipc(ipc_message __attribute__ ((__unused__)) *msg)
{
	return SERVER_OK;
}

static server_t server = {
	.has_pending_action = &server_has_pending_action,
	.install_update = &server_install_update,
	.send_target_data = &server_send_target_data,
	.get_polling_interval = &server_get_polling_interval,
	.start = &server_start,
	.stop = &server_stop,
	.ipc = &server_ipc,
	.help = &server_print_help,
};

__attribute__((constructor))
static void register_server_bitstort(void)
{
	register_server(SERVER_NAME, &server);
}
