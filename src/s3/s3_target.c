/* Copyright (c) Advanced Micro Devices, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * s3_target.c — in-process S3-over-RDMA object store
 *
 * Implements the subset of the S3 REST API that an RDMA object client
 * exercises: PUT, GET, HEAD and DELETE of an object, ranged GET,
 * ListObjectsV2, and the three-call multipart upload sequence.  The
 * semantics -- status codes, error codes, ETag shape, the XML element
 * names -- follow versitygw, which is the closest thing to a readable
 * reference implementation of what real clients actually depend on.
 *
 * What makes this an S3-over-RDMA target rather than an S3 target is the
 * x-amz-rdma-token header.  When a request carries one, the object bytes
 * do not travel in the HTTP message at all: the token describes a buffer
 * the client has registered, and the target moves the payload straight
 * into or out of it through the DMA callbacks, then answers with an
 * x-amz-rdma-reply header saying how it went.  A request without a token
 * is served the ordinary way, with the payload in the body, so the same
 * store is reachable from curl.
 *
 * Objects live in malloc'd buffers.  This is an emulator backend sized
 * for tests and microbenchmarks, not a filesystem, and a flat array with
 * a linear scan keeps the whole module free of any dependency beyond
 * libc -- which is what lets the tests link it directly.
 */

#include <arpa/inet.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "byteorder.h"
#include "ernic_err.h"
#include "ernic_gid.h"
#include "parse_int.h"
#include "s3/s3_http.h"
#include "s3/s3_target.h"
#include "s3/s3_token.h"

#define S3_DEFAULT_BUCKET   "ernic"
#define S3_DEFAULT_CAPACITY (UINT64_C(256) << 20)
#define S3_DEFAULT_OBJECTS  256U
#define S3_DEFAULT_TRADDR   0xc0a8c801U /* 192.168.200.1 */
#define S3_DEFAULT_PORT     9000
#define S3_DEFAULT_MAX_PART (UINT64_C(256) << 20)

#define S3_MAX_UPLOADS   16U
#define S3_MAX_PARTS     1024U
#define S3_LIST_MAX_KEYS 1000U
#define S3_ETAG_MAX      48
/* Room for an upload id, 16 hex digits, and its NUL */
#define S3_UPLOAD_ID_MAX 24
/* Room for a query's number, any uint64_t, and its NUL */
#define S3_NUMBER_MAX 24

#define S3_RDMA_TOKEN_HDR "x-amz-rdma-token"
#define S3_RDMA_REPLY_HDR "x-amz-rdma-reply"

struct s3_object {
    bool in_use;
    char key[S3_KEY_MAX];
    uint8_t *data;
    size_t len;
    char etag[S3_ETAG_MAX]; /* including the quotes S3 puts round it */
    time_t mtime;
};

struct s3_part {
    uint32_t number;
    uint8_t *data;
    size_t len;
    uint8_t md5[16];
};

struct s3_upload {
    bool in_use;
    char id[S3_UPLOAD_ID_MAX];
    char key[S3_KEY_MAX];
    struct s3_part parts[S3_MAX_PARTS];
    unsigned nparts;
    size_t bytes;
};

struct s3_target {
    struct s3_target_cfg cfg;
    struct s3_target_stats stats;

    struct s3_object *objs;
    unsigned obj_cap;

    struct s3_upload uploads[S3_MAX_UPLOADS];
    uint64_t upload_base; /* random offset for upload ids; upload_alloc() */
    uint64_t next_upload;

    uint64_t used;
};

/* ------------------------------------------------------------------ */
/* MD5, for ETags                                                     */
/* ------------------------------------------------------------------ */

/*
 * S3 clients compare ETags, so the digest has to be the real MD5 of the
 * object and not merely something stable.  This is the reference
 * algorithm from RFC 1321, written out rather than pulled from a crypto
 * library: the target must link into a unit test with no dependencies,
 * and this is the only hash it needs.
 */

#define MD5_HEX_LEN 32 /* the digest's 16 bytes in hex */


struct md5_ctx {
    uint32_t state[4];
    uint64_t count;
    uint8_t buf[64];
    size_t buflen;
};

static const uint32_t MD5_K[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a,
    0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
    0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340,
    0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
    0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
    0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
    0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92,
    0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
    0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};

static const uint8_t MD5_S[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

static uint32_t rotl32(uint32_t v, unsigned n)
{
    return (v << n) | (v >> (32 - n));
}

/* The message schedule, the initial state, and the padding are RFC 1321's. */
/* NOLINTBEGIN(*-magic-numbers) */
static void md5_block(struct md5_ctx *c, const uint8_t *p)
{
    uint32_t m[16];
    for (size_t i = 0; i < 16; i++) {
        m[i] = ernic_get_le32(p + (i * 4));
    }

    uint32_t a = c->state[0];
    uint32_t b = c->state[1];
    uint32_t d = c->state[3];
    uint32_t cc = c->state[2];

    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16) {
            f = (b & cc) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & cc);
            g = ((5 * i) + 1) & 15;
        } else if (i < 48) {
            f = b ^ cc ^ d;
            g = ((3 * i) + 5) & 15;
        } else {
            f = cc ^ (b | ~d);
            g = (7 * i) & 15;
        }
        uint32_t tmp = d;
        d = cc;
        cc = b;
        b = b + rotl32(a + f + MD5_K[i] + m[g], MD5_S[i]);
        a = tmp;
    }

    c->state[0] += a;
    c->state[1] += b;
    c->state[2] += cc;
    c->state[3] += d;
}

static void md5_init(struct md5_ctx *c)
{
    c->state[0] = 0x67452301;
    c->state[1] = 0xefcdab89;
    c->state[2] = 0x98badcfe;
    c->state[3] = 0x10325476;
    c->count = 0;
    c->buflen = 0;
}

static void md5_update(struct md5_ctx *c, const void *data, size_t len)
{
    const uint8_t *p = data;

    c->count += len;
    if (c->buflen > 0) {
        size_t need = 64 - c->buflen;
        size_t take = len < need ? len : need;
        memcpy(c->buf + c->buflen, p, take);
        c->buflen += take;
        p += take;
        len -= take;
        if (c->buflen < 64) {
            return;
        }
        md5_block(c, c->buf);
        c->buflen = 0;
    }
    while (len >= 64) {
        md5_block(c, p);
        p += 64;
        len -= 64;
    }
    if (len > 0) {
        memcpy(c->buf, p, len);
        c->buflen = len;
    }
}

static void md5_final(struct md5_ctx *c, uint8_t out[16])
{
    uint64_t bits = c->count * 8;
    static const uint8_t pad[64] = {0x80};
    size_t padlen = (c->buflen < 56) ? (56 - c->buflen) : (120 - c->buflen);

    md5_update(c, pad, padlen);

    uint8_t tail[8];
    for (int i = 0; i < 8; i++) {
        tail[i] = (uint8_t)(bits >> (8 * i));
    }
    md5_update(c, tail, 8);

    for (size_t i = 0; i < 4; i++) {
        ernic_put_le32(out + (i * 4), c->state[i]);
    }
}
/* NOLINTEND(*-magic-numbers) */

static void md5_buf(const void *data, size_t len, uint8_t out[16])
{
    struct md5_ctx c;
    md5_init(&c);
    md5_update(&c, data, len);
    md5_final(&c, out);
}

static void md5_hex(const uint8_t md5[16], char *out)
{
    static const char HEX[] = "0123456789abcdef";
    for (size_t i = 0; i < 16; i++) {
        out[i * 2] = HEX[md5[i] >> 4];
        out[(i * 2) + 1] = HEX[md5[i] & 0xf];
    }
    out[MD5_HEX_LEN] = '\0';
}

static void etag_of(const void *data, size_t len, char *out)
{
    uint8_t md5[16];
    char hex[MD5_HEX_LEN + 1];

    md5_buf(data, len, md5);
    md5_hex(md5, hex);
    /* 32 hex digits and the quotes. */
    (void)snprintf(out, S3_ETAG_MAX, "\"%s\"", hex);
}

/* ------------------------------------------------------------------ */
/* Configuration                                                      */
/* ------------------------------------------------------------------ */

void s3_target_cfg_defaults(struct s3_target_cfg *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    (void)snprintf(cfg->bucket, sizeof(cfg->bucket), "%s", S3_DEFAULT_BUCKET);
    cfg->capacity = S3_DEFAULT_CAPACITY;
    cfg->max_objects = S3_DEFAULT_OBJECTS;
    cfg->traddr = S3_DEFAULT_TRADDR;
    cfg->trsvcid = S3_DEFAULT_PORT;
    cfg->max_part = S3_DEFAULT_MAX_PART;
}

static bool parse_ipv4(const char *s, uint32_t *out)
{
    struct in_addr a;

    if (inet_pton(AF_INET, s, &a) != 1) {
        return false;
    }
    *out = ntohl(a.s_addr);
    return true;
}

/* Bucket names are DNS labels: lowercase, digits, dot and dash. */
static bool bucket_name_ok(const char *s)
{
    size_t len = strlen(s);

    if (len < 3 || len >= S3_BUCKET_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
              c == '.')) {
            return false;
        }
    }
    return s[0] != '-' && s[0] != '.' && s[len - 1] != '-' && s[len - 1] != '.';
}

bool s3_target_cfg_parse(struct s3_target_cfg *cfg, const char *opts, char *err,
                         size_t errlen)
{
    if (opts == NULL || *opts == '\0') {
        return true;
    }

    char *dup = strdup(opts);
    if (dup == NULL) {
        ernic_set_err(err, errlen, "out of memory");
        return false;
    }

    bool ok = true;
    char *save = NULL;
    for (char *tok = strtok_r(dup, ",", &save); tok != NULL && ok;
         tok = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(tok, '=');
        if (eq == NULL) {
            ernic_set_err(err, errlen, "option '%s' is not key=value", tok);
            ok = false;
            break;
        }
        *eq = '\0';
        const char *key = tok;
        const char *val = eq + 1;

        if (strcmp(key, "bucket") == 0) {
            if (!bucket_name_ok(val)) {
                ernic_set_err(
                    err, errlen,
                    "bucket '%s' must be 3..%d characters of [a-z0-9.-] "
                    "not starting or ending in '.' or '-'",
                    val, S3_BUCKET_MAX - 1);
                ok = false;
            } else {
                (void)snprintf(cfg->bucket, sizeof(cfg->bucket), "%s", val);
            }
        } else if (strcmp(key, "size") == 0) {
            if (!ernic_parse_size(val, &cfg->capacity) || cfg->capacity == 0) {
                ernic_set_err(err, errlen, "bad size '%s'", val);
                ok = false;
            }
        } else if (strcmp(key, "objects") == 0) {
            uint32_t v;
            if (!ernic_parse_u32(val, &v) || v == 0 || v > 65536) {
                ernic_set_err(err, errlen,
                              "objects must be 1..65536 (got '%s')", val);
                ok = false;
            } else {
                cfg->max_objects = v;
            }
        } else if (strcmp(key, "ip") == 0) {
            if (!parse_ipv4(val, &cfg->traddr)) {
                ernic_set_err(err, errlen, "bad IPv4 address '%s'", val);
                ok = false;
            }
        } else if (strcmp(key, "port") == 0) {
            uint32_t v;
            if (!ernic_parse_u32(val, &v) || v == 0 || v > 65535) {
                ernic_set_err(err, errlen, "bad port '%s'", val);
                ok = false;
            } else {
                cfg->trsvcid = (uint16_t)v;
            }
        } else if (strcmp(key, "maxpart") == 0) {
            uint64_t v;
            if (!ernic_parse_size(val, &v) || v == 0 || v > UINT32_MAX) {
                ernic_set_err(err, errlen, "bad maxpart '%s'", val);
                ok = false;
            } else {
                cfg->max_part = (uint32_t)v;
            }
        } else {
            ernic_set_err(err, errlen, "unknown s3 option '%s'", key);
            ok = false;
        }
    }

    free(dup);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

struct s3_target *s3_target_create(const struct s3_target_cfg *cfg, char *err,
                                   size_t errlen)
{
    struct s3_target *t = calloc(1, sizeof(*t));
    if (t == NULL) {
        ernic_set_err(err, errlen, "out of memory");
        return NULL;
    }

    t->cfg = *cfg;
    if (t->cfg.max_objects == 0) {
        t->cfg.max_objects = S3_DEFAULT_OBJECTS;
    }
    if (t->cfg.max_part == 0) {
        t->cfg.max_part = S3_DEFAULT_MAX_PART;
    }

    t->obj_cap = t->cfg.max_objects;
    t->objs = calloc(t->obj_cap, sizeof(*t->objs));
    if (t->objs == NULL) {
        ernic_set_err(err, errlen, "out of memory");
        free(t);
        return NULL;
    }
    /* Without entropy the ids are still unique within this target, just
     * no longer distinct from a previous run's, which is no reason to
     * refuse to start. */
    if (getentropy(&t->upload_base, sizeof(t->upload_base)) != 0) {
        t->upload_base = 0;
    }
    t->next_upload = 1;
    return t;
}

static void upload_reset(struct s3_upload *u)
{
    for (unsigned i = 0; i < u->nparts; i++) {
        free(u->parts[i].data);
    }
    memset(u, 0, sizeof(*u));
}

void s3_target_destroy(struct s3_target *t)
{
    if (t == NULL) {
        return;
    }
    for (unsigned i = 0; i < t->obj_cap; i++) {
        free(t->objs[i].data);
    }
    for (unsigned i = 0; i < S3_MAX_UPLOADS; i++) {
        if (t->uploads[i].in_use) {
            upload_reset(&t->uploads[i]);
        }
    }
    free(t->objs);
    free(t);
}

const struct s3_target_cfg *s3_target_config(const struct s3_target *t)
{
    return &t->cfg;
}

const struct s3_target_stats *s3_target_statistics(const struct s3_target *t)
{
    return &t->stats;
}

unsigned s3_target_object_count(const struct s3_target *t)
{
    unsigned n = 0;
    for (unsigned i = 0; i < t->obj_cap; i++) {
        if (t->objs[i].in_use) {
            n++;
        }
    }
    return n;
}

uint64_t s3_target_bytes_used(const struct s3_target *t)
{
    return t->used;
}

void s3_target_peer_token(const struct s3_target *t, uint32_t rkey,
                          uint64_t addr, uint64_t length, struct s3_token *out)
{
    memset(out, 0, sizeof(*out));
    out->transport = S3_TRANSPORT_RC;
    out->qp_num = S3_TARGET_QPN_BASE | 1U;

    uint8_t traddr[ERNIC_GID_V4_LEN];

    ernic_put_be32(traddr, t->cfg.traddr);
    ernic_gid_from_ipv4(out->gid, traddr);
    out->rkey = rkey;
    out->remote_addr = addr;
    out->length = length;
    out->port_num = 1;
}

/* ------------------------------------------------------------------ */
/* Object table                                                       */
/* ------------------------------------------------------------------ */

static struct s3_object *obj_find(struct s3_target *t, const char *key)
{
    for (unsigned i = 0; i < t->obj_cap; i++) {
        if (t->objs[i].in_use && strcmp(t->objs[i].key, key) == 0) {
            return &t->objs[i];
        }
    }
    return NULL;
}

static struct s3_object *obj_alloc(struct s3_target *t)
{
    for (unsigned i = 0; i < t->obj_cap; i++) {
        if (!t->objs[i].in_use) {
            return &t->objs[i];
        }
    }
    return NULL;
}

static void obj_release(struct s3_target *t, struct s3_object *o)
{
    t->used -= o->len;
    free(o->data);
    memset(o, 0, sizeof(*o));
}

/*
 * Install @data (ownership transferred) at @key, replacing whatever was
 * there.  Returns NULL when there is no room, having freed nothing: the
 * caller still owns @data and reports the right S3 error.
 */
static struct s3_object *obj_store(struct s3_target *t, const char *key,
                                   uint8_t *data, size_t len, const char *etag)
{
    struct s3_object *o = obj_find(t, key);
    uint64_t freed = (o != NULL) ? o->len : 0;

    /* Against what is left rather than adding len, which could wrap. The
     * object being replaced is part of used, so the first subtraction
     * can't. */
    if (len > t->cfg.capacity - (t->used - freed)) {
        return NULL;
    }
    if (o == NULL) {
        o = obj_alloc(t);
        if (o == NULL) {
            return NULL;
        }
        /* route() refuses a key too long for the field. */
        (void)snprintf(o->key, sizeof(o->key), "%s", key);
    } else {
        free(o->data);
    }

    t->used = t->used - freed + len;
    o->in_use = true;
    o->data = data;
    o->len = len;
    o->mtime = time(NULL);
    if (etag != NULL) {
        /* From a buffer of the same size. */
        (void)snprintf(o->etag, sizeof(o->etag), "%s", etag);
    } else {
        etag_of(data, len, o->etag);
    }
    return o;
}

/* ------------------------------------------------------------------ */
/* Multipart uploads                                                  */
/* ------------------------------------------------------------------ */

static struct s3_upload *upload_find(struct s3_target *t, const char *id)
{
    for (unsigned i = 0; i < S3_MAX_UPLOADS; i++) {
        if (t->uploads[i].in_use && strcmp(t->uploads[i].id, id) == 0) {
            return &t->uploads[i];
        }
    }
    return NULL;
}

/*
 * An uploadId too long for @out is a wrong one, not an absent one, but
 * s3_http_query_get() reports both as false.  Taken for absent, an
 * UploadPart would fall through to a plain PUT over the key, so ask for
 * presence separately and leave an id that will not fit empty: no
 * upload has an empty id, so it matches none.
 */
static bool upload_id_get(const struct s3_http_request *req, char *out,
                          size_t outlen)
{
    if (!s3_http_query_get(req, "uploadId", NULL, 0)) {
        return false;
    }
    if (!s3_http_query_get(req, "uploadId", out, outlen)) {
        out[0] = '\0';
    }
    return true;
}

static struct s3_upload *upload_alloc(struct s3_target *t, const char *key)
{
    for (unsigned i = 0; i < S3_MAX_UPLOADS; i++) {
        struct s3_upload *u = &t->uploads[i];
        if (u->in_use) {
            continue;
        }
        memset(u, 0, sizeof(*u));
        u->in_use = true;
        /*
         * The id goes back to the client, so nothing of the host's goes
         * into it.  The counter makes it unique among this target's
         * uploads (the sum may wrap, but adding a fixed base still maps
         * distinct counts to distinct ids), and the random base makes an
         * id a client kept from before a restart all but certain to name
         * no upload in the new run.
         */
        (void)snprintf(u->id, sizeof(u->id), "%016" PRIx64,
                       t->upload_base + t->next_upload++);
        /* route() refuses a key too long for the field. */
        (void)snprintf(u->key, sizeof(u->key), "%s", key);
        return u;
    }
    return NULL;
}

static struct s3_part *part_slot(struct s3_upload *u, uint32_t number)
{
    for (unsigned i = 0; i < u->nparts; i++) {
        if (u->parts[i].number == number) {
            return &u->parts[i];
        }
    }
    if (u->nparts >= S3_MAX_PARTS) {
        return NULL;
    }
    struct s3_part *p = &u->parts[u->nparts++];
    p->number = number;
    return p;
}

static int part_cmp(const void *a, const void *b)
{
    const struct s3_part *pa = a;
    const struct s3_part *pb = b;
    return (pa->number > pb->number) - (pa->number < pb->number);
}

/* ------------------------------------------------------------------ */
/* Responses                                                          */
/* ------------------------------------------------------------------ */

/* Write a string literal, without its NUL */
#define WRITE_LITERAL(resp, s) \
    s3_http_response_write((resp), (s), sizeof(s) - 1)

static void xml_escape(struct s3_http_response *resp, const char *s)
{
    for (const char *p = s; *p != '\0'; p++) {
        switch (*p) {
        case '&':
            WRITE_LITERAL(resp, "&amp;");
            break;
        case '<':
            WRITE_LITERAL(resp, "&lt;");
            break;
        case '>':
            WRITE_LITERAL(resp, "&gt;");
            break;
        case '"':
            WRITE_LITERAL(resp, "&quot;");
            break;
        default:
            s3_http_response_write(resp, p, 1);
            break;
        }
    }
}

static void iso8601(time_t t, char *out, size_t outlen)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    /* 24 characters while the year has four digits. */
    (void)strftime(out, outlen, "%Y-%m-%dT%H:%M:%S.000Z", &tm);
}

static void s3_error(struct s3_target *t, struct s3_http_response *resp,
                     int status, const char *code, const char *message,
                     const char *resource)
{
    t->stats.errors++;
    resp->status = status;
    resp->body_len = 0;
    s3_http_response_header(resp, "Content-Type", "application/xml");
    s3_http_response_printf(
        resp,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<Error><Code>%s"
        "</Code><Message>",
        code);
    xml_escape(resp, message);
    WRITE_LITERAL(resp, "</Message><Resource>");
    xml_escape(resp, resource != NULL ? resource : "/");
    WRITE_LITERAL(resp, "</Resource></Error>\n");
}

/*
 * Every RDMA-carrying request answers in x-amz-rdma-reply, success or
 * not: a client that posted a token is waiting on that header to learn
 * whether its buffer was touched, and gets no other signal.
 */
static void rdma_reply(const struct s3_target *t, struct s3_http_response *resp,
                       int code, const struct s3_token *req_tok, uint64_t bytes)
{
    struct s3_token peer;
    char buf[S3_REPLY_MAX];

    s3_target_peer_token(t, req_tok->rkey, req_tok->remote_addr, bytes, &peer);
    s3_reply_format(code, &peer, buf);
    s3_http_response_header(resp, S3_RDMA_REPLY_HDR, "%s", buf);
    s3_http_response_header(resp, "x-amz-rdma-bytes", "%" PRIu64, bytes);
}

/* ------------------------------------------------------------------ */
/* Request routing                                                    */
/* ------------------------------------------------------------------ */

/*
 * Split "/bucket/key/with/slashes" into its two parts.  @bucket is empty
 * for "/" and @key is empty for "/bucket" -- the caller distinguishes a
 * service request from a bucket request from an object request on that
 * basis alone, which is exactly how the S3 API is specified.
 *
 * False when the bucket name does not fit @bucket.  Cut short instead, a
 * name that only begins with the configured bucket's would match it.
 */
static bool split_path(const char *path, char *bucket, size_t bucketlen,
                       const char **key)
{
    const char *p = path;

    while (*p == '/') {
        p++;
    }
    const char *slash = strchr(p, '/');
    size_t blen = slash ? (size_t)(slash - p) : strlen(p);
    if (blen >= bucketlen) {
        return false;
    }
    memcpy(bucket, p, blen);
    bucket[blen] = '\0';
    *key = slash ? slash + 1 : "";
    return true;
}

/* "bytes=<first>-<last>", the only Range form S3 answers. */
static bool parse_range(const char *v, size_t size, size_t *off, size_t *len)
{
    uint64_t first;
    uint64_t last;

    static const char unit[] = "bytes=";

    if (strncasecmp(v, unit, sizeof(unit) - 1) != 0) {
        return false;
    }
    v += sizeof(unit) - 1;

    const char *dash = strchr(v, '-');
    if (dash == NULL) {
        return false;
    }
    const char *tail = dash + 1;

    if (dash == v) { /* suffix range: the final N bytes */
        if (!ernic_parse_u64(tail, &last) || last == 0) {
            return false;
        }
        if (last > size) {
            last = size;
        }
        if (last == 0) { /* empty object: nothing can satisfy a suffix */
            return false;
        }
        *off = size - (size_t)last;
        *len = (size_t)last;
        return true;
    }

    if (!ernic_parse_u64_span(v, (size_t)(dash - v), &first)) {
        return false;
    }
    if (first >= size) {
        return false;
    }
    if (*tail == '\0') {
        last = size - 1;
    } else {
        if (!ernic_parse_u64(tail, &last)) {
            return false;
        }
        if (last >= size) {
            last = size - 1;
        }
        if (last < first) {
            return false;
        }
    }
    *off = (size_t)first;
    *len = (size_t)(last - first + 1);
    return true;
}

static bool have_token(const struct s3_http_request *req, struct s3_token *tok,
                       bool *malformed)
{
    const char *v = s3_http_header_get(req, S3_RDMA_TOKEN_HDR);

    *malformed = false;
    if (v == NULL) {
        return false;
    }
    if (!s3_token_parse_header(v, tok)) {
        *malformed = true;
        return false;
    }
    return true;
}

static void handle_list_buckets(const struct s3_target *t,
                                struct s3_http_response *resp)
{
    char when[32];
    iso8601(0, when, sizeof(when));

    s3_http_response_header(resp, "Content-Type", "application/xml");
    s3_http_response_printf(
        resp,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<ListAllMyBucketsResult "
        "xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">"
        "<Owner><ID>ernic</ID><DisplayName>rocm-ernic</DisplayName></Owner>"
        "<Buckets><Bucket><Name>%s</Name><CreationDate>%s</CreationDate>"
        "</Bucket></Buckets></ListAllMyBucketsResult>\n",
        t->cfg.bucket, when);
}

static void handle_list_objects(const struct s3_target *t,
                                const struct s3_http_request *req,
                                struct s3_http_response *resp)
{
    char prefix[S3_KEY_MAX] = "";
    char maxkeys[S3_NUMBER_MAX] = "";
    uint32_t limit = S3_LIST_MAX_KEYS;

    s3_http_query_get(req, "prefix", prefix, sizeof(prefix));
    if (s3_http_query_get(req, "max-keys", maxkeys, sizeof(maxkeys))) {
        uint32_t v;
        if (ernic_parse_u32(maxkeys, &v) && v < limit) {
            limit = v;
        }
    }

    /* Two passes: KeyCount and IsTruncated have to precede Contents. */
    unsigned matched = 0;
    for (unsigned i = 0; i < t->obj_cap; i++) {
        struct s3_object *o = &t->objs[i];
        if (o->in_use && strncmp(o->key, prefix, strlen(prefix)) == 0) {
            matched++;
        }
    }
    unsigned listed = matched < limit ? matched : (unsigned)limit;

    s3_http_response_header(resp, "Content-Type", "application/xml");
    s3_http_response_printf(
        resp,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<ListBucketResult xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">"
        "<Name>%s</Name><Prefix>",
        t->cfg.bucket);
    xml_escape(resp, prefix);
    s3_http_response_printf(resp,
                            "</Prefix><KeyCount>%u</KeyCount>"
                            "<MaxKeys>%" PRIu32 "</MaxKeys>"
                            "<IsTruncated>%s</IsTruncated>",
                            listed, limit, matched > listed ? "true" : "false");

    unsigned n = 0;
    for (unsigned i = 0; i < t->obj_cap && n < listed; i++) {
        struct s3_object *o = &t->objs[i];
        if (!o->in_use || strncmp(o->key, prefix, strlen(prefix)) != 0) {
            continue;
        }
        char when[32];
        iso8601(o->mtime, when, sizeof(when));
        WRITE_LITERAL(resp, "<Contents><Key>");
        xml_escape(resp, o->key);
        s3_http_response_printf(resp,
                                "</Key><LastModified>%s</LastModified>"
                                "<ETag>&quot;%.*s&quot;</ETag>"
                                "<Size>%zu</Size>"
                                "<StorageClass>STANDARD</StorageClass>"
                                "</Contents>",
                                when, (int)strlen(o->etag) - 2, o->etag + 1,
                                o->len);
        n++;
    }
    WRITE_LITERAL(resp, "</ListBucketResult>\n");
}

static void handle_head(struct s3_target *t, const char *key,
                        struct s3_http_response *resp)
{
    struct s3_object *o = obj_find(t, key);

    if (o == NULL) {
        s3_error(t, resp, S3_HTTP_NOT_FOUND, "NoSuchKey",
                 "The specified key does not exist.", key);
        return; /* s3_target_exec() drops the body, as for every HEAD */
    }
    char when[32];
    iso8601(o->mtime, when, sizeof(when));
    s3_http_response_header(resp, "Content-Type", "application/octet-stream");
    s3_http_response_header(resp, "ETag", "%s", o->etag);
    s3_http_response_header(resp, "Last-Modified", "%s", when);
    s3_http_response_header(resp, "x-amz-content-length", "%zu", o->len);
    s3_http_response_header(resp, "Accept-Ranges", "bytes");
}

static void handle_get(struct s3_target *t, const struct s3_http_request *req,
                       const char *key, const struct s3_dma_ops *dma,
                       void *dma_ctx, struct s3_http_response *resp)
{
    struct s3_token tok;
    bool malformed;
    bool rdma = have_token(req, &tok, &malformed);

    if (malformed) {
        s3_error(t, resp, S3_HTTP_BAD_REQUEST, "InvalidArgument",
                 "x-amz-rdma-token is not a valid RDMA token.", key);
        return;
    }

    struct s3_object *o = obj_find(t, key);
    if (o == NULL) {
        s3_error(t, resp, S3_HTTP_NOT_FOUND, "NoSuchKey",
                 "The specified key does not exist.", key);
        if (rdma) {
            rdma_reply(t, resp, S3_HTTP_NOT_FOUND, &tok, 0);
        }
        return;
    }

    size_t off = 0;
    size_t len = o->len;
    bool ranged = false;
    const char *range = s3_http_header_get(req, "range");
    if (range != NULL) {
        if (!parse_range(range, o->len, &off, &len)) {
            s3_error(t, resp, S3_HTTP_RANGE_NOT_SATISFIABLE, "InvalidRange",
                     "The requested range is not satisfiable.", key);
            if (rdma) {
                rdma_reply(t, resp, S3_HTTP_RANGE_NOT_SATISFIABLE, &tok, 0);
            }
            return;
        }
        ranged = true;
    }

    if (!rdma) {
        resp->status = ranged ? S3_HTTP_PARTIAL_CONTENT : S3_HTTP_OK;
        s3_http_response_header(resp, "Content-Type",
                                "application/octet-stream");
        s3_http_response_header(resp, "ETag", "%s", o->etag);
        s3_http_response_header(resp, "Accept-Ranges", "bytes");
        if (ranged) {
            s3_http_response_header(resp, "Content-Range", "bytes %zu-%zu/%zu",
                                    off, off + len - 1, o->len);
        }
        s3_http_response_write(resp, o->data + off, len);
        t->stats.gets++;
        t->stats.read_bytes += len;
        return;
    }

    if (dma == NULL || dma->to_host == NULL) {
        s3_error(t, resp, S3_HTTP_NOT_IMPLEMENTED, "NotImplemented",
                 "This endpoint has no RDMA data plane attached.", key);
        rdma_reply(t, resp, S3_HTTP_NOT_IMPLEMENTED, &tok, 0);
        return;
    }

    /* The token's length is the client's buffer, not a request for that
     * many bytes: a short object is a short transfer, not an error. */
    if (tok.length != 0 && len > tok.length) {
        len = (size_t)tok.length;
    }
    if (len > t->cfg.max_part) {
        s3_error(t, resp, S3_HTTP_BAD_REQUEST, "EntityTooLarge",
                 "The transfer exceeds the configured maximum.", key);
        rdma_reply(t, resp, S3_HTTP_BAD_REQUEST, &tok, 0);
        return;
    }

    uint32_t moved = 0;
    if (len > 0) {
        moved = dma->to_host(dma_ctx, tok.rkey, tok.remote_addr, o->data + off,
                             (uint32_t)len);
    }
    if (moved != len) {
        s3_error(t, resp, S3_HTTP_INTERNAL_ERROR, "InternalError",
                 "The RDMA write to the client buffer did not complete.", key);
        rdma_reply(t, resp, S3_HTTP_INTERNAL_ERROR, &tok, moved);
        return;
    }

    resp->status = ranged ? S3_HTTP_PARTIAL_CONTENT : S3_HTTP_OK;
    s3_http_response_header(resp, "ETag", "%s", o->etag);
    s3_http_response_header(resp, "Accept-Ranges", "bytes");
    if (ranged) {
        s3_http_response_header(resp, "Content-Range", "bytes %zu-%zu/%zu", off,
                                off + len - 1, o->len);
    }
    rdma_reply(t, resp, resp->status, &tok, len);
    t->stats.gets++;
    t->stats.read_bytes += len;
}

static void handle_put(struct s3_target *t, const struct s3_http_request *req,
                       const char *key, const struct s3_dma_ops *dma,
                       void *dma_ctx, struct s3_http_response *resp)
{
    struct s3_token tok;
    bool malformed;
    bool rdma = have_token(req, &tok, &malformed);

    if (malformed) {
        s3_error(t, resp, S3_HTTP_BAD_REQUEST, "InvalidArgument",
                 "x-amz-rdma-token is not a valid RDMA token.", key);
        return;
    }

    size_t len;
    uint8_t *buf;

    if (rdma) {
        if (dma == NULL || dma->from_host == NULL) {
            s3_error(t, resp, S3_HTTP_NOT_IMPLEMENTED, "NotImplemented",
                     "This endpoint has no RDMA data plane attached.", key);
            rdma_reply(t, resp, S3_HTTP_NOT_IMPLEMENTED, &tok, 0);
            return;
        }
        /* Content-Length wins when the client set one, because a token
         * minted over a large reusable buffer says nothing about how much
         * of it this particular object occupies. */
        len =
            req->content_length > 0 ? req->content_length : (size_t)tok.length;
        if (len == 0) {
            s3_error(t, resp, S3_HTTP_LENGTH_REQUIRED, "MissingContentLength",
                     "An RDMA PUT needs a length in the token or the header.",
                     key);
            rdma_reply(t, resp, S3_HTTP_LENGTH_REQUIRED, &tok, 0);
            return;
        }
        if (len > t->cfg.max_part || (tok.length != 0 && len > tok.length)) {
            s3_error(t, resp, S3_HTTP_BAD_REQUEST, "EntityTooLarge",
                     "The transfer exceeds the client buffer or the "
                     "configured maximum.",
                     key);
            rdma_reply(t, resp, S3_HTTP_BAD_REQUEST, &tok, 0);
            return;
        }
        buf = malloc(len);
        if (buf == NULL) {
            s3_error(t, resp, S3_HTTP_INTERNAL_ERROR, "InternalError",
                     "Out of memory.", key);
            rdma_reply(t, resp, S3_HTTP_INTERNAL_ERROR, &tok, 0);
            return;
        }
        uint32_t moved = dma->from_host(dma_ctx, tok.rkey, tok.remote_addr, buf,
                                        (uint32_t)len);
        if (moved != len) {
            free(buf);
            s3_error(t, resp, S3_HTTP_INTERNAL_ERROR, "InternalError",
                     "The RDMA read from the client buffer did not complete.",
                     key);
            rdma_reply(t, resp, S3_HTTP_INTERNAL_ERROR, &tok, moved);
            return;
        }
    } else {
        len = req->body_len;
        buf = malloc(len > 0 ? len : 1);
        if (buf == NULL) {
            s3_error(t, resp, S3_HTTP_INTERNAL_ERROR, "InternalError",
                     "Out of memory.", key);
            return;
        }
        if (len > 0) {
            memcpy(buf, req->body, len);
        }
    }

    /* A part upload holds its bytes aside until the upload completes, but
     * they are the store's bytes from the moment they arrive. */
    char upload_id[32] = "";
    char part_str[16] = "";
    if (upload_id_get(req, upload_id, sizeof(upload_id))) {
        struct s3_upload *u = upload_find(t, upload_id);
        uint32_t number = 0;

        if (!s3_http_query_get(req, "partNumber", part_str, sizeof(part_str)) ||
            !ernic_parse_u32(part_str, &number) || number == 0 ||
            number > S3_MAX_PARTS) {
            free(buf);
            s3_error(t, resp, S3_HTTP_BAD_REQUEST, "InvalidPart",
                     "partNumber must be 1..1024.", key);
            if (rdma) {
                rdma_reply(t, resp, S3_HTTP_BAD_REQUEST, &tok, 0);
            }
            return;
        }
        if (u == NULL || strcmp(u->key, key) != 0) {
            free(buf);
            s3_error(t, resp, S3_HTTP_NOT_FOUND, "NoSuchUpload",
                     "The specified multipart upload does not exist.", key);
            if (rdma) {
                rdma_reply(t, resp, S3_HTTP_NOT_FOUND, &tok, 0);
            }
            return;
        }
        unsigned nparts_before = u->nparts;
        struct s3_part *p = part_slot(u, number);
        if (p == NULL || len > t->cfg.capacity - (t->used - p->len)) {
            /* part_slot() has already committed the slot, and a part
             * the store cannot take must not count towards the ETag. */
            u->nparts = nparts_before;
            free(buf);
            s3_error(t, resp, S3_HTTP_INSUFFICIENT_STORAGE, "EntityTooLarge",
                     "The store has no room for this part.", key);
            if (rdma) {
                rdma_reply(t, resp, S3_HTTP_INSUFFICIENT_STORAGE, &tok, 0);
            }
            return;
        }
        t->used = t->used - p->len + len;
        u->bytes = u->bytes - p->len + len;
        free(p->data);
        p->data = buf;
        p->len = len;
        md5_buf(buf, len, p->md5);

        char hex[MD5_HEX_LEN + 1];
        md5_hex(p->md5, hex);
        s3_http_response_header(resp, "ETag", "\"%s\"", hex);
        if (rdma) {
            rdma_reply(t, resp, S3_HTTP_OK, &tok, len);
        }
        t->stats.puts++;
        t->stats.write_bytes += len;
        return;
    }

    struct s3_object *o = obj_store(t, key, buf, len, NULL);
    if (o == NULL) {
        free(buf);
        s3_error(t, resp, S3_HTTP_INSUFFICIENT_STORAGE, "EntityTooLarge",
                 "The store is full or has no free object slot.", key);
        if (rdma) {
            rdma_reply(t, resp, S3_HTTP_INSUFFICIENT_STORAGE, &tok, 0);
        }
        return;
    }

    s3_http_response_header(resp, "ETag", "%s", o->etag);
    if (rdma) {
        rdma_reply(t, resp, S3_HTTP_OK, &tok, len);
    }
    t->stats.puts++;
    t->stats.write_bytes += len;
}

static void handle_delete(struct s3_target *t,
                          const struct s3_http_request *req, const char *key,
                          struct s3_http_response *resp)
{
    char upload_id[32] = "";

    if (upload_id_get(req, upload_id, sizeof(upload_id))) {
        struct s3_upload *u = upload_find(t, upload_id);
        if (u == NULL) {
            s3_error(t, resp, S3_HTTP_NOT_FOUND, "NoSuchUpload",
                     "The specified multipart upload does not exist.", key);
            return;
        }
        t->used -= u->bytes;
        upload_reset(u);
        resp->status = S3_HTTP_NO_CONTENT;
        return;
    }

    struct s3_object *o = obj_find(t, key);
    if (o != NULL) {
        obj_release(t, o);
        t->stats.deletes++;
    }
    /* S3 deletes are idempotent: a missing key is still a 204. */
    resp->status = S3_HTTP_NO_CONTENT;
}

static void handle_initiate(struct s3_target *t, const char *key,
                            struct s3_http_response *resp)
{
    struct s3_upload *u = upload_alloc(t, key);

    if (u == NULL) {
        s3_error(t, resp, S3_HTTP_SERVICE_UNAVAILABLE, "SlowDown",
                 "Too many multipart uploads are in flight.", key);
        return;
    }
    s3_http_response_header(resp, "Content-Type", "application/xml");
    s3_http_response_printf(resp,
                            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                            "<InitiateMultipartUploadResult "
                            "xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">"
                            "<Bucket>%s</Bucket><Key>",
                            t->cfg.bucket);
    xml_escape(resp, key);
    s3_http_response_printf(resp,
                            "</Key><UploadId>%s</UploadId>"
                            "</InitiateMultipartUploadResult>\n",
                            u->id);
}

static void handle_complete(struct s3_target *t, const char *key,
                            const char *upload_id,
                            struct s3_http_response *resp)
{
    struct s3_upload *u = upload_find(t, upload_id);

    if (u == NULL || strcmp(u->key, key) != 0) {
        s3_error(t, resp, S3_HTTP_NOT_FOUND, "NoSuchUpload",
                 "The specified multipart upload does not exist.", key);
        return;
    }
    if (u->nparts == 0) {
        s3_error(t, resp, S3_HTTP_BAD_REQUEST, "InvalidRequest",
                 "A multipart upload must have at least one part.", key);
        return;
    }

    qsort(u->parts, u->nparts, sizeof(u->parts[0]), part_cmp);

    uint8_t *buf = malloc(u->bytes > 0 ? u->bytes : 1);
    if (buf == NULL) {
        s3_error(t, resp, S3_HTTP_INTERNAL_ERROR, "InternalError",
                 "Out of memory.", key);
        return;
    }

    /* The ETag of a multipart object is the digest of the concatenated
     * part digests, suffixed with the part count.  Clients check it. */
    struct md5_ctx outer;
    md5_init(&outer);
    size_t at = 0;
    for (unsigned i = 0; i < u->nparts; i++) {
        memcpy(buf + at, u->parts[i].data, u->parts[i].len);
        at += u->parts[i].len;
        md5_update(&outer, u->parts[i].md5, 16);
    }

    uint8_t digest[16];
    char hex[MD5_HEX_LEN + 1];
    char etag[S3_ETAG_MAX];
    md5_final(&outer, digest);
    md5_hex(digest, hex);
    /* 32 hex digits, a part count, and the quotes. */
    (void)snprintf(etag, sizeof(etag), "\"%s-%u\"", hex, u->nparts);

    /* The parts are already charged against capacity, so hand their bytes
     * back before obj_store charges the assembled object -- and take them
     * again if it had no room. */
    t->used -= u->bytes;

    struct s3_object *o = obj_store(t, key, buf, at, etag);
    if (o == NULL) {
        t->used += u->bytes;
        free(buf);
        s3_error(t, resp, S3_HTTP_INSUFFICIENT_STORAGE, "EntityTooLarge",
                 "The store is full or has no free object slot.", key);
        return;
    }
    upload_reset(u);

    s3_http_response_header(resp, "Content-Type", "application/xml");
    s3_http_response_printf(resp,
                            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                            "<CompleteMultipartUploadResult "
                            "xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">"
                            "<Bucket>%s</Bucket><Key>",
                            t->cfg.bucket);
    xml_escape(resp, key);
    s3_http_response_printf(resp,
                            "</Key><ETag>&quot;%.*s&quot;</ETag>"
                            "</CompleteMultipartUploadResult>\n",
                            (int)strlen(o->etag) - 2, o->etag + 1);
}

/* Route @req to its handler, which fills in @resp. */
static void route(struct s3_target *t, const struct s3_http_request *req,
                  const struct s3_dma_ops *dma, void *dma_ctx,
                  struct s3_http_response *resp)
{
    char bucket[S3_BUCKET_MAX];
    const char *key;

    /* No bucket has a name too long for the buffer: bucket_name_ok()
     * refuses one at configuration. */
    if (!split_path(req->path, bucket, sizeof(bucket), &key)) {
        s3_error(t, resp, S3_HTTP_NOT_FOUND, "NoSuchBucket",
                 "The specified bucket does not exist.", req->path);
        return;
    }

    if (strlen(key) >= S3_KEY_MAX) {
        s3_error(t, resp, S3_HTTP_BAD_REQUEST, "KeyTooLongError",
                 "The key is too long.", req->path);
        return;
    }

    bool is_get = strcmp(req->method, "GET") == 0;
    bool is_head = strcmp(req->method, "HEAD") == 0;

    if (bucket[0] == '\0') {
        if (is_get || is_head) {
            handle_list_buckets(t, resp);
        } else {
            s3_error(t, resp, S3_HTTP_METHOD_NOT_ALLOWED, "MethodNotAllowed",
                     "That method is not allowed on the service endpoint.",
                     "/");
        }
        return;
    }

    if (strcmp(bucket, t->cfg.bucket) != 0) {
        s3_error(t, resp, S3_HTTP_NOT_FOUND, "NoSuchBucket",
                 "The specified bucket does not exist.", bucket);
        return;
    }

    if (key[0] == '\0') {
        if (is_head) {
            return; /* bucket exists; HEAD says so with an empty 200 */
        }
        if (is_get) {
            handle_list_objects(t, req, resp);
            return;
        }
        s3_error(t, resp, S3_HTTP_METHOD_NOT_ALLOWED, "MethodNotAllowed",
                 "That method is not allowed on a bucket.", bucket);
        return;
    }

    if (is_get) {
        handle_get(t, req, key, dma, dma_ctx, resp);
    } else if (is_head) {
        handle_head(t, key, resp);
    } else if (strcmp(req->method, "PUT") == 0) {
        handle_put(t, req, key, dma, dma_ctx, resp);
    } else if (strcmp(req->method, "DELETE") == 0) {
        handle_delete(t, req, key, resp);
    } else if (strcmp(req->method, "POST") == 0) {
        char upload_id[32] = "";
        if (s3_http_query_get(req, "uploads", NULL, 0)) {
            handle_initiate(t, key, resp);
        } else if (upload_id_get(req, upload_id, sizeof(upload_id))) {
            handle_complete(t, key, upload_id, resp);
        } else {
            s3_error(t, resp, S3_HTTP_BAD_REQUEST, "InvalidRequest",
                     "POST needs ?uploads or ?uploadId.", key);
        }
    } else {
        s3_error(t, resp, S3_HTTP_METHOD_NOT_ALLOWED, "MethodNotAllowed",
                 "That method is not allowed on an object.", key);
    }
}

void s3_target_exec(struct s3_target *t, const struct s3_http_request *req,
                    const struct s3_dma_ops *dma, void *dma_ctx,
                    struct s3_http_response *resp)
{
    s3_http_response_init(resp, S3_HTTP_OK);
    resp->keep_alive = req->keep_alive;
    s3_http_response_header(resp, "Server", "rocm-ernic/s3");
    s3_http_response_header(resp, "x-amz-request-id", "%016" PRIx64,
                            ++t->stats.requests);

    route(t, req, dma, dma_ctx, resp);

    /*
     * A HEAD response has no body, not even an error document, whatever
     * path answered it.  The client reads none, so on a kept-alive
     * connection a body's bytes would be taken for the next response.
     */
    if (strcmp(req->method, "HEAD") == 0) {
        resp->body_len = 0;
    }
}
