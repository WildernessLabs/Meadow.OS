/*
 * pal_ssl_mbedtls.c -- CryptoNative_* SSL shim backed by mbedTLS
 *
 * Implements the OpenSSL-compatible P/Invoke interface that .NET 10's
 * SslStreamPal.Unix.cs / Interop.OpenSsl.cs expects, using mbedTLS
 * as the underlying TLS library.
 *
 * The managed code uses a BIO (memory buffer) model:
 *   - InputBio: managed writes received ciphertext here, SSL reads from it
 *   - OutputBio: SSL writes outgoing ciphertext here, managed reads from it
 *   - SslDoHandshake/SslRead/SslWrite use BIOs for all I/O
 *
 * We implement BIOs as ring buffers and configure mbedTLS send/recv
 * callbacks to read/write from them.
 */

#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>

#include "mbedtls/ssl.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/pk.h"
#include "mbedtls/error.h"

/* Diagnostic logging.
 *   PAL_LOG  -- per-record/IO trace, very chatty; compiled out in production.
 *   PAL_NOTE -- significant events (errors, unexpected states); always on. */
#define PAL_LOG(...) do {} while(0)
#define PAL_NOTE(...) do { printf(__VA_ARGS__); } while(0)
/* ---------- Error codes matching pal_ssl.h ---------- */
typedef enum {
    PAL_SSL_ERROR_NONE       = 0,
    PAL_SSL_ERROR_SSL        = 1,
    PAL_SSL_ERROR_WANT_READ  = 2,
    PAL_SSL_ERROR_WANT_WRITE = 3,
    PAL_SSL_ERROR_SYSCALL    = 5,
    PAL_SSL_ERROR_ZERO_RETURN = 6,
} PalSslErrorCode;

/* ---------- BIO: linear slab (drain-resets-to-zero) ----------
 *
 * Replaces the previous ring buffer. Inspired by legacy mono-mbedtls.c which
 * used pinned per-connection buffers and direct socket I/O. We can't bypass
 * the BIO indirection (.NET 10 SslStream PAL requires it), but we can keep
 * the BIO simple: one contiguous slab, append-on-write, drain-from-front,
 * reset both indices when fully drained.
 *
 * Invariants:
 *   0 <= read_pos <= fill <= BIO_SLAB_SIZE
 *   readable bytes = fill - read_pos
 *   writable bytes = BIO_SLAB_SIZE - fill   (compacted on full drain)
 *
 * Sized to hold one maximum TLS record on the wire: IN/OUT_CONTENT_LEN (16384)
 * + record header/IV/AEAD-tag overhead (~256B) ~= 16.6KB. 20KB gives one full
 * record plus ~3.4KB slack; mbedTLS tolerates partial bio_write/bio_read (it
 * retries on WANT_READ/WANT_WRITE) so a single-record ring is sufficient.
 * Was 32768 (2x a record). Saves ~12KB per BIO (24KB/connection: in + out).
 */
/* Initial BIO capacity (one max TLS record + slack). The BIO GROWS on demand
 * rather than truncating -- see bio_write. OpenSSL's memory BIO, which the .NET
 * SslStream is written against, NEVER drops bytes; a fixed truncating buffer
 * silently loses received TLS data (e.g. a server handshake flight / large cert
 * chain that exceeds the slab in one socket read) and corrupts the stream,
 * producing intermittent SSL_UNEXPECTED_MESSAGE / net_http_ssl_connection_failed.
 * Capacity is realloc'd up to hold the data and shrunk back to the initial slab
 * once fully drained, so steady-state RAM stays at the slab size. */
#define BIO_SLAB_SIZE 20480
#define BIO_MAX_SIZE  (256 * 1024)   /* hard cap against runaway growth */
#define BIO_SPILL_MIN_SIZE 1024      /* first allocation of a managed span BIO's spill */

/* .NET 11 uses "managed span" BIOs: SslHandshake, SslEncrypt and SslDecrypt lend
 * them the caller's buffers for the length of the call.  Reads come only from the
 * read window.  Writes go to the write window, and what does not fit goes to
 * 'data' (the spill), which managed code collects with BioDrainSpill.  A span BIO
 * allocates 'data' only when something spills. */
typedef struct {
    uint8_t *data;
    int      capacity;  /* allocated bytes in 'data' */
    int      read_pos;  /* next byte to read */
    int      fill;      /* next byte to write (== count + read_pos) */
    bool           is_span;
    const uint8_t *read_window;
    int            read_window_len;
    int            read_window_pos;
    uint8_t       *write_window;
    int            write_window_len;
    int            write_window_pos;
} MemBio;

static MemBio *bio_create(void)
{
    MemBio *bio = (MemBio *)calloc(1, sizeof(MemBio));
    if (!bio) return NULL;
    bio->data = (uint8_t *)malloc(BIO_SLAB_SIZE);
    if (!bio->data) { free(bio); return NULL; }
    bio->capacity = BIO_SLAB_SIZE;
    return bio;
}

static MemBio *bio_create_span(void)
{
    MemBio *bio = (MemBio *)calloc(1, sizeof(MemBio));
    if (bio) bio->is_span = true;
    return bio;
}

static void bio_free(MemBio *bio)
{
    if (bio) { free(bio->data); free(bio); }
}

/* Compact: if fully drained, reset to start (and shrink back to the initial slab
 * if we had grown, to bound steady-state RAM). */
static inline void bio_compact(MemBio *bio)
{
    if (bio->read_pos == bio->fill) {
        bio->read_pos = 0;
        bio->fill = 0;
        if (bio->is_span) {
            free(bio->data);
            bio->data = NULL;
            bio->capacity = 0;
        } else if (bio->capacity > BIO_SLAB_SIZE) {
            uint8_t *p = (uint8_t *)realloc(bio->data, BIO_SLAB_SIZE);
            if (p) { bio->data = p; bio->capacity = BIO_SLAB_SIZE; }
        }
    }
}

/* Append to the heap buffer (all of a memory BIO, the spill of a span BIO). */
static int bio_heap_write(MemBio *bio, const void *data, int len)
{
    if (!bio || !data || len <= 0) return 0;

    bio_compact(bio);

    /* Reclaim front space by sliding pending bytes back to the origin. */
    int space = bio->capacity - bio->fill;
    if (len > space && bio->read_pos > 0) {
        int pending = bio->fill - bio->read_pos;
        if (pending > 0)
            memmove(bio->data, bio->data + bio->read_pos, (size_t)pending);
        bio->read_pos = 0;
        bio->fill = pending;
        space = bio->capacity - bio->fill;
    }

    /* GROW to fit rather than truncate: dropping bytes here corrupts the TLS
     * stream. Fall back to a partial write only if growth fails or hits the cap. */
    if (len > space) {
        int need   = bio->fill + len;
        int newcap = bio->capacity > 0 ? bio->capacity : BIO_SPILL_MIN_SIZE;
        while (newcap < need && newcap < BIO_MAX_SIZE) newcap *= 2;
        if (newcap >= need) {
            uint8_t *p = (uint8_t *)realloc(bio->data, (size_t)newcap);
            if (p) { bio->data = p; bio->capacity = newcap; space = newcap - bio->fill; }
        }
        if (len > space) len = space;
    }

    if (len <= 0) return 0;

    memcpy(bio->data + bio->fill, data, (size_t)len);
    bio->fill += len;
    return len;
}

static int bio_write(MemBio *bio, const void *data, int len)
{
    if (!bio || !data || len <= 0) return 0;
    if (!bio->is_span) return bio_heap_write(bio, data, len);

    /* Once something has spilled, everything after it must spill too, to keep
     * the bytes in order. */
    int written = 0;
    if (bio->fill == bio->read_pos) {
        written = bio->write_window_len - bio->write_window_pos;
        if (written > len) written = len;
        if (written > 0) {
            memcpy(bio->write_window + bio->write_window_pos, data, (size_t)written);
            bio->write_window_pos += written;
        }
    }
    if (written < len)
        written += bio_heap_write(bio, (const uint8_t *)data + written, len - written);
    return written;
}

static int bio_heap_read(MemBio *bio, void *data, int len)
{
    if (!bio || !data || len <= 0) return 0;

    int pending = bio->fill - bio->read_pos;
    if (len > pending) len = pending;
    if (len == 0) return 0;

    memcpy(data, bio->data + bio->read_pos, (size_t)len);
    bio->read_pos += len;
    bio_compact(bio);
    return len;
}

static int bio_heap_pending(MemBio *bio)
{
    return bio ? (bio->fill - bio->read_pos) : 0;
}

static int bio_pending(MemBio *bio)
{
    if (bio && bio->is_span) return bio->read_window_len - bio->read_window_pos;
    return bio_heap_pending(bio);
}

static int bio_read(MemBio *bio, void *data, int len)
{
    if (!bio || !data || len <= 0) return 0;
    if (!bio->is_span) return bio_heap_read(bio, data, len);

    int pending = bio_pending(bio);
    if (len > pending) len = pending;
    if (len <= 0) return 0;

    memcpy(data, bio->read_window + bio->read_window_pos, (size_t)len);
    bio->read_window_pos += len;
    return len;
}

/* Lend the caller's buffers to a span BIO; NULL and 0 take them back. */
static void bio_set_read_window(MemBio *bio, const uint8_t *data, int len)
{
    if (!bio || !bio->is_span) return;
    bio->read_window = data;
    bio->read_window_len = (data && len > 0) ? len : 0;
    bio->read_window_pos = 0;
}

static void bio_set_write_window(MemBio *bio, uint8_t *data, int len)
{
    if (!bio || !bio->is_span) return;
    bio->write_window = data;
    bio->write_window_len = (data && len > 0) ? len : 0;
    bio->write_window_pos = 0;
}

/* ---------- SSL Context Wrapper ---------- */

/* Wraps mbedtls_ssl_config + associated objects (maps to OpenSSL SSL_CTX*) */
typedef struct {
    uint32_t            magic;    /* 0x4D425443 = "MBTC" */
    mbedtls_ssl_config  config;
    bool                initialized;
    /* Protocol limits */
    int                 min_version;
    int                 max_version;
    /* Quiet shutdown mode */
    int                 quiet_shutdown;
    /* App data pointer */
    void               *app_data;
} MbedSslCtx;

#define MBED_SSL_CTX_MAGIC 0x4D425443

/* Wraps mbedtls_ssl_context (maps to OpenSSL SSL*) */
typedef struct {
    uint32_t              magic;    /* 0x4D425353 = "MBSS" */
    mbedtls_ssl_context   ssl;
    MbedSslCtx           *ctx;       /* parent config */
    MemBio               *input_bio; /* ciphertext in (from network) */
    MemBio               *output_bio;/* ciphertext out (to network) */
    bool                  is_server;
    bool                  handshake_complete;
    int                   last_error;
    char                 *hostname;
    /* App data pointer */
    void                 *app_data;
} MbedSsl;

#define MBED_SSL_MAGIC 0x4D425353

/* ---------- External: mono_mbedtls.c accessors ---------- */
extern bool mono_mbedtls_is_initialized(void);
extern int mono_mbedtls_init(void);
extern mbedtls_ssl_config *mono_mbedtls_get_config(void);
extern mbedtls_entropy_context *mono_mbedtls_get_entropy(void);
extern mbedtls_ctr_drbg_context *mono_mbedtls_get_ctr_drbg(void);
extern mbedtls_x509_crt *mono_mbedtls_get_cacert(void);

/* ---------- mbedTLS BIO callbacks ---------- */

/*
 * mbedTLS send callback: writes encrypted data to the output BIO.
 * The managed layer will read from OutputBio and send over the network.
 */
static int mbed_bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    MbedSsl *ssl = (MbedSsl *)ctx;
    if (!ssl || !ssl->output_bio) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;

    int written = bio_write(ssl->output_bio, buf, (int)len);
    PAL_LOG("pal_ssl: bio_send len=%d written=%d\n", (int)len, written);
    if (written == 0)
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    return written;
}

/*
 * mbedTLS recv callback: reads ciphertext from the input BIO.
 * The managed layer writes received network data into InputBio.
 */
static int mbed_bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    MbedSsl *ssl = (MbedSsl *)ctx;
    if (!ssl || !ssl->input_bio) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;

    int available = bio_pending(ssl->input_bio);
    if (available == 0) {
        PAL_LOG("pal_ssl: bio_recv WANT_READ (requested %d)\n", (int)len);
        return MBEDTLS_ERR_SSL_WANT_READ;
    }

    int nread = bio_read(ssl->input_bio, buf, (int)len);
    PAL_LOG("pal_ssl: bio_recv len=%d avail=%d read=%d\n", (int)len, available, nread);
    return nread;
}

/* ====================================================================
 * CryptoNative_* Implementation -- BIO functions
 * ==================================================================== */

void *CryptoNative_CreateMemoryBio(void)
{
    return bio_create();
}

int CryptoNative_BioDestroy(void *bio)
{
    bio_free((MemBio *)bio);
    return 1;
}

int CryptoNative_BioWrite(void *bio, const void *data, int len)
{
    int w = bio_write((MemBio *)bio, data, len);
    return w;
}

int CryptoNative_BioRead(void *bio, void *data, int len)
{
    int r = bio_read((MemBio *)bio, data, len);
    return r;
}

int CryptoNative_BioCtrlPending(void *bio)
{
    return bio_pending((MemBio *)bio);
}

int CryptoNative_GetMemoryBioSize(void *bio)
{
    return bio_pending((MemBio *)bio);
}

void *CryptoNative_BioNewManagedSpan(void)
{
    return bio_create_span();
}

void CryptoNative_BioGetWriteResult(void *bio_ptr, int32_t *writtenToWindow, int32_t *spillLen)
{
    MemBio *bio = (MemBio *)bio_ptr;
    bool span = bio && bio->is_span;

    if (writtenToWindow) *writtenToWindow = span ? bio->write_window_pos : 0;
    if (spillLen) *spillLen = span ? bio_heap_pending(bio) : 0;
}

int32_t CryptoNative_BioDrainSpill(void *bio_ptr, void *dst, int32_t dstLen)
{
    MemBio *bio = (MemBio *)bio_ptr;
    if (!bio || !bio->is_span) return 0;
    return bio_heap_read(bio, dst, dstLen);
}

/* ====================================================================
 * CryptoNative_* Implementation -- SSL_CTX functions
 * ==================================================================== */

/* Dummy "method" pointer -- OpenSSL SSLv23_method() equivalent */
static int ssl_method_dummy = 1;

void *CryptoNative_SslV2_3Method(void)
{
    return &ssl_method_dummy;
}

void *CryptoNative_SslCtxCreate(void *method)
{
    (void)method;

    /* Ensure mono_mbedtls_init() has been called */
    if (!mono_mbedtls_is_initialized()) {
        int ret = mono_mbedtls_init();
        if (ret != 0) {
            PAL_LOG("pal_ssl_mbedtls: mono_mbedtls_init failed: %d\n", ret);
            return NULL;
        }
    }

    MbedSslCtx *ctx = calloc(1, sizeof(MbedSslCtx));
    if (!ctx) return NULL;

    ctx->magic = MBED_SSL_CTX_MAGIC;

    /*
     * Copy the global config from mono_mbedtls_init() as our baseline.
     * This gives us root CAs, entropy, RNG, client certs for free.
     * We use the shared global config directly since mbedtls_ssl_config
     * is designed to be shared across SSL sessions.
     */
    ctx->initialized = true;
    ctx->min_version = MBEDTLS_SSL_VERSION_TLS1_2;
    ctx->max_version = MBEDTLS_SSL_VERSION_TLS1_2;

    return ctx;
}

void CryptoNative_SslCtxSetProtocolOptions(void *ctx_ptr, int protocols)
{
    /* Protocol negotiation is handled by the shared global config.
     * On embedded NuttX we only support TLS 1.2 via mbedTLS. */
    (void)ctx_ptr;
    (void)protocols;
}

void CryptoNative_SslCtxDestroy(void *ctx_ptr)
{
    if (!ctx_ptr) return;
    MbedSslCtx *ctx = (MbedSslCtx *)ctx_ptr;
    if (ctx->magic != MBED_SSL_CTX_MAGIC) return;
    ctx->magic = 0;
    free(ctx);
}

/* ====================================================================
 * CryptoNative_* Implementation -- SSL functions
 * ==================================================================== */

void *CryptoNative_SslCreate(void *ctx_ptr)
{
    MbedSslCtx *ctx = (MbedSslCtx *)ctx_ptr;
    if (!ctx || ctx->magic != MBED_SSL_CTX_MAGIC) return NULL;

    MbedSsl *ssl = calloc(1, sizeof(MbedSsl));
    if (!ssl) return NULL;

    ssl->magic = MBED_SSL_MAGIC;
    ssl->ctx = ctx;

    mbedtls_ssl_init(&ssl->ssl);

    /* Use the global shared config from mono_mbedtls_init().
     * This has root CAs, entropy, RNG, and client certs pre-configured. */
    int ret = mbedtls_ssl_setup(&ssl->ssl, mono_mbedtls_get_config());
    if (ret != 0) {
        PAL_LOG("pal_ssl_mbedtls: mbedtls_ssl_setup failed: -0x%04x\n", -ret);
        mbedtls_ssl_free(&ssl->ssl);
        free(ssl);
        return NULL;
    }

    /* Set BIO callbacks to use our ring buffers.
     * BIOs aren't assigned yet (SslSetBio comes later), but we set
     * the callback context to `ssl` so the callbacks can find the BIOs. */
    mbedtls_ssl_set_bio(&ssl->ssl, ssl, mbed_bio_send, mbed_bio_recv, NULL);

    return ssl;
}

void CryptoNative_SslDestroy(void *ssl_ptr)
{
    if (!ssl_ptr) return;
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (ssl->magic != MBED_SSL_MAGIC) return;

    mbedtls_ssl_free(&ssl->ssl);
    if (ssl->hostname) free(ssl->hostname);
    /* Free the input/output BIOs. Following OpenSSL SSL_set_bio semantics, the
     * managed SslStream PAL transfers BIO ownership to the SSL on SslSetBio (it
     * invalidates its SafeBioHandle and never calls BioDestroy), so SSL_free --
     * i.e. SslDestroy -- must free them. Without this each connection leaked two
     * 32KB MemBio slabs (64KB native SDRAM); across Meadow.Cloud auth retries
     * that exhausted SDRAM and OOM'd the GC during response processing. */
    if (ssl->input_bio)  { bio_free(ssl->input_bio);  ssl->input_bio = NULL; }
    if (ssl->output_bio) { bio_free(ssl->output_bio); ssl->output_bio = NULL; }
    ssl->magic = 0;
    free(ssl);
}

void CryptoNative_SslSetBio(void *ssl_ptr, void *rbio, void *wbio)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) return;

    ssl->input_bio = (MemBio *)rbio;
    ssl->output_bio = (MemBio *)wbio;
    PAL_LOG("pal_ssl: SslSetBio ssl=%p rbio=%p wbio=%p\n", ssl_ptr, rbio, wbio);
    /* BIO callbacks already set in SslCreate -- they reference ssl->input_bio/output_bio */
}

void CryptoNative_SslSetConnectState(void *ssl_ptr)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) return;
    ssl->is_server = false;
    /* mbedTLS client mode is the default from ssl_config defaults */
}

void CryptoNative_SslSetAcceptState(void *ssl_ptr)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) return;
    ssl->is_server = true;
    /* Note: server mode requires separate ssl_config with MBEDTLS_SSL_IS_SERVER.
     * For now, we only support client mode on embedded Meadow. */
}

int CryptoNative_SslDoHandshake(void *ssl_ptr, int *error)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) {
        if (error) *error = PAL_SSL_ERROR_SSL;
        return -1;
    }

    int ret = mbedtls_ssl_handshake(&ssl->ssl);

    if (ret == 0) {
        ssl->handshake_complete = true;
        if (error) *error = PAL_SSL_ERROR_NONE;
        return 1;
    } else if (ret == MBEDTLS_ERR_SSL_WANT_READ) {
        if (error) *error = PAL_SSL_ERROR_WANT_READ;
        return -1;  /* managed expects -1 for WANT_READ, not 0 */
    } else if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
        if (error) *error = PAL_SSL_ERROR_WANT_WRITE;
        return -1;  /* managed expects -1 for WANT_WRITE, not 0 */
    } else {
        char errbuf[128];
        mbedtls_strerror(ret, errbuf, sizeof(errbuf));
        printf("pal_ssl: SslDoHandshake error -0x%04x: %s\n", -ret, errbuf);
        if (ret == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
            uint32_t flags = mbedtls_ssl_get_verify_result(&ssl->ssl);
            char verifybuf[256];
            mbedtls_x509_crt_verify_info(verifybuf, sizeof(verifybuf), "pal_ssl:   ", flags);
            printf("pal_ssl: certificate verify flags 0x%08lx\n%s", (unsigned long)flags, verifybuf);
        }
        ssl->last_error = ret;
        if (error) *error = PAL_SSL_ERROR_SSL;
        return -1;
    }
}

int32_t CryptoNative_SslRead(void *ssl_ptr, void *buf, int32_t num, int32_t *error)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) {
        if (error) *error = PAL_SSL_ERROR_SSL;
        return -1;
    }

    int ret = mbedtls_ssl_read(&ssl->ssl, (unsigned char *)buf, num);

    if (ret > 0) {
        if (error) *error = PAL_SSL_ERROR_NONE;
        return ret;
    } else if (ret == 0) {
        if (error) *error = PAL_SSL_ERROR_ZERO_RETURN;
        return 0;
    } else if (ret == MBEDTLS_ERR_SSL_WANT_READ) {
        if (error) *error = PAL_SSL_ERROR_WANT_READ;
        return -1;
    } else if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
        if (error) *error = PAL_SSL_ERROR_WANT_WRITE;
        return -1;
    } else if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
        /* close_notify = graceful EOF. OpenSSL maps this to SSL_ERROR_ZERO_RETURN. */
        if (error) *error = PAL_SSL_ERROR_ZERO_RETURN;
        return 0;
    } else {
        char errbuf[128];
        mbedtls_strerror(ret, errbuf, sizeof(errbuf));
        printf("pal_ssl: SslRead error -0x%04x: %s\n", -ret, errbuf);
        ssl->last_error = ret;
        if (error) *error = PAL_SSL_ERROR_SSL;
        return -1;
    }
}

int32_t CryptoNative_SslWrite(void *ssl_ptr, const void *buf, int32_t num, int32_t *error)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) {
        if (error) *error = PAL_SSL_ERROR_SSL;
        return -1;
    }

    /*
     * .NET 10 Encrypt() requires SSL_write to return exactly `num` on success
     * (or an error). mbedTLS may return short writes when MAX_FRAGMENT_LENGTH
     * is enabled or after a transient WANT_WRITE. Loop here so the managed
     * caller never sees a partial -- mirrors legacy mono_mbedtls_write.
     */
    int written = 0;
    int ret = 0;
    int retries = 0;
    while (written < num) {
        ret = mbedtls_ssl_write(&ssl->ssl,
                                (const unsigned char *)buf + written,
                                (size_t)(num - written));
        if (ret > 0) {
            written += ret;
            continue;
        }
        if (ret == MBEDTLS_ERR_SSL_WANT_READ) {
            /* Outbound write blocked on inbound data (rare -- alert / renegotiation).
             * Surface to caller; managed retries on Read drain. */
            PAL_NOTE("pal_ssl: SslWrite WANT_READ at offset=%d/%d retries=%d\n",
                     written, (int)num, retries);
            if (error) *error = PAL_SSL_ERROR_WANT_READ;
            return -1;
        }
        if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            /* Output BIO full -- extremely unlikely given 32KB slab + small
             * records, but defend anyway. Cap retries so we don't busy-loop. */
            if (++retries > 16) {
                PAL_NOTE("pal_ssl: SslWrite WANT_WRITE stuck at %d/%d after 16 retries\n",
                         written, (int)num);
                if (error) *error = PAL_SSL_ERROR_WANT_WRITE;
                return -1;
            }
            continue;
        }
        /* Hard error from mbedTLS -- record-MAC mismatch from peer, internal
         * fatal, etc. Print the actual code so we can triage the reuse bug. */
        char errbuf[128];
        mbedtls_strerror(ret, errbuf, sizeof(errbuf));
        PAL_NOTE("pal_ssl: SslWrite FATAL -0x%04x at offset=%d/%d: %s\n",
                 -ret, written, (int)num, errbuf);
        ssl->last_error = ret;
        if (error) *error = PAL_SSL_ERROR_SSL;
        return -1;
    }

    if (error) *error = PAL_SSL_ERROR_NONE;
    return written;
}

/* ---------- .NET 11 entry points ----------
 *
 * One call per step, with the caller's buffers lent to the span BIOs.  They wrap
 * the functions above; the results match the OpenSSL versions in the runtime's
 * pal_ssl.c. */

int32_t CryptoNative_SslHandshake(void *ssl_ptr, const uint8_t *input, int32_t inputLen, int32_t *consumed,
                                  uint8_t *output, int32_t outputCap, int32_t *outputWritten,
                                  int32_t *outputPending, int32_t *error)
{
    if (consumed) *consumed = 0;
    if (outputWritten) *outputWritten = 0;
    if (outputPending) *outputPending = 0;

    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) {
        if (error) *error = PAL_SSL_ERROR_SSL;
        return -1;
    }

    bio_set_read_window(ssl->input_bio, input, inputLen);
    bio_set_write_window(ssl->output_bio, output, outputCap);

    int handshakeError = PAL_SSL_ERROR_NONE;
    int32_t result = CryptoNative_SslDoHandshake(ssl_ptr, &handshakeError);
    if (error) *error = handshakeError;

    CryptoNative_BioGetWriteResult(ssl->output_bio, outputWritten, outputPending);
    bio_set_write_window(ssl->output_bio, NULL, 0);
    if (consumed) *consumed = inputLen - bio_pending(ssl->input_bio);
    bio_set_read_window(ssl->input_bio, NULL, 0);
    return result;
}

int32_t CryptoNative_SslEncrypt(void *ssl_ptr, const uint8_t *plaintext, int32_t plaintextLen,
                                uint8_t *output, int32_t outputCap, int32_t *outputWritten,
                                int32_t *outputPending, int32_t *error)
{
    if (outputWritten) *outputWritten = 0;
    if (outputPending) *outputPending = 0;

    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) {
        if (error) *error = PAL_SSL_ERROR_SSL;
        return -1;
    }

    bio_set_write_window(ssl->output_bio, output, outputCap);

    int32_t result = CryptoNative_SslWrite(ssl_ptr, plaintext, plaintextLen, error);

    CryptoNative_BioGetWriteResult(ssl->output_bio, outputWritten, outputPending);
    bio_set_write_window(ssl->output_bio, NULL, 0);
    return result;
}

int32_t CryptoNative_SslDecrypt(void *ssl_ptr, uint8_t *input, int32_t inputLen, int32_t *consumed,
                                uint8_t *output, int32_t outputCap, int32_t *leftoverOffset,
                                int32_t *leftoverLength, int32_t *error)
{
    if (consumed) *consumed = 0;
    if (leftoverOffset) *leftoverOffset = 0;
    if (leftoverLength) *leftoverLength = 0;

    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) {
        if (error) *error = PAL_SSL_ERROR_SSL;
        return -1;
    }

    bio_set_read_window(ssl->input_bio, input, inputLen);

    int32_t result = 0;
    int32_t leftover = 0;
    if (outputCap > 0)
        result = CryptoNative_SslRead(ssl_ptr, output, outputCap, error);

    /* The rest of the record would stay inside mbedTLS, where managed code cannot
     * see it.  Put it in the input buffer: mbedTLS copied the record out of there
     * before decrypting it. */
    if (result > 0 ? mbedtls_ssl_get_bytes_avail(&ssl->ssl) > 0 : outputCap <= 0) {
        int32_t leftoverError = PAL_SSL_ERROR_NONE;
        leftover = CryptoNative_SslRead(ssl_ptr, input, inputLen, &leftoverError);
        if (result <= 0 && error) *error = leftoverError;
    }
    if (leftover > 0 && leftoverLength) *leftoverLength = leftover;

    if (consumed) *consumed = inputLen - bio_pending(ssl->input_bio);
    bio_set_read_window(ssl->input_bio, NULL, 0);
    return result;
}

int32_t CryptoNative_SslShutdown(void *ssl_ptr)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) return -1;

    int ret = mbedtls_ssl_close_notify(&ssl->ssl);
    if (ret == 0) return 1;
    if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE)
        return 0;
    return -1;
}

int32_t CryptoNative_SslGetError(void *ssl_ptr, int32_t ret)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) return PAL_SSL_ERROR_SSL;

    if (ret > 0) return PAL_SSL_ERROR_NONE;
    if (ret == 0) return PAL_SSL_ERROR_ZERO_RETURN;

    /* Map from stored last_error */
    int err = ssl->last_error;
    if (err == MBEDTLS_ERR_SSL_WANT_READ) return PAL_SSL_ERROR_WANT_READ;
    if (err == MBEDTLS_ERR_SSL_WANT_WRITE) return PAL_SSL_ERROR_WANT_WRITE;
    return PAL_SSL_ERROR_SSL;
}

int32_t CryptoNative_IsSslStateOK(void *ssl_ptr)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) return 0;
    return ssl->handshake_complete ? 1 : 0;
}

const char *CryptoNative_SslGetVersion(void *ssl_ptr)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) return "unknown";
    return mbedtls_ssl_get_version(&ssl->ssl);
}

int32_t CryptoNative_SslSetTlsExtHostName(void *ssl_ptr, const char *name)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) return 0;

    /* Store hostname for later reference */
    if (ssl->hostname) free(ssl->hostname);
    ssl->hostname = name ? strdup(name) : NULL;

    int ret = mbedtls_ssl_set_hostname(&ssl->ssl, name);
    return (ret == 0) ? 1 : 0;
}

void *CryptoNative_SslGetPeerCertificate(void *ssl_ptr)
{
    /* mbedTLS doesn't expose peer certs in OpenSSL X509* format.
     * Returning NULL tells the managed layer there's no peer cert.
     * Use CryptoNative_SslGetPeerCertVerifyResult to check whether
     * native mbedTLS already verified the cert chain. */
    (void)ssl_ptr;
    return NULL;
}

int32_t CryptoNative_SslGetPeerCertVerifyResult(void *ssl_ptr)
{
    /* Returns 0 if the TLS handshake completed (meaning the native layer
     * handled cert validation per its authmode -- REQUIRED, OPTIONAL, or NONE).
     * Returns -1 if no context or handshake incomplete.
     *
     * Managed code uses this to skip RemoteCertificateNotAvailable when
     * the peer cert can't be extracted into X509Certificate2 but the
     * native TLS layer already completed successfully. */
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) return -1;
    if (!ssl->handshake_complete) return -1;
    return 0;
}

void *CryptoNative_SslGetCertificate(void *ssl_ptr)
{
    /* Return our own certificate -- not commonly needed on client side */
    (void)ssl_ptr;
    return NULL;
}

void *CryptoNative_SslGetPeerCertChain(void *ssl_ptr)
{
    /* Returns the full peer chain. On mbedTLS, get_peer_cert returns the
     * first cert, and its ->next links form the chain. Return as-is. */
    return CryptoNative_SslGetPeerCertificate(ssl_ptr);
}

void CryptoNative_EnsureLibSslInitialized(void)
{
    if (!mono_mbedtls_is_initialized()) {
        mono_mbedtls_init();
    }
}

/* ====================================================================
 * Stubs -- functions that are called by managed code but not critical
 * for basic TLS client operation. Return success/no-op.
 * ==================================================================== */

int32_t CryptoNative_SslCtxSetCiphers(void *ctx, const char *list, const char *suites)
{
    (void)ctx; (void)list; (void)suites;
    return 1; /* success */
}

int32_t CryptoNative_SetCiphers(void *ssl, const char *list, const char *suites)
{
    (void)ssl; (void)list; (void)suites;
    return 1;
}

int32_t CryptoNative_SslCtxSetEncryptionPolicy(void *ctx, int policy)
{
    (void)ctx; (void)policy;
    return 1;
}

void CryptoNative_SslCtxSetQuietShutdown(void *ctx)
{
    if (ctx) {
        MbedSslCtx *c = (MbedSslCtx *)ctx;
        if (c->magic == MBED_SSL_CTX_MAGIC) c->quiet_shutdown = 1;
    }
}

void CryptoNative_SslSetQuietShutdown(void *ssl, int mode)
{
    (void)ssl; (void)mode;
}

int32_t CryptoNative_Tls13Supported(void)
{
    return 0; /* mbedTLS 3.x can support TLS 1.3, but not enabled on embedded */
}

void CryptoNative_SslSetClientCertCallback(void *ssl, int set)
{
    (void)ssl; (void)set;
}

void CryptoNative_SslSetPostHandshakeAuth(void *ssl, int val)
{
    (void)ssl; (void)val;
}

int CryptoNative_SslCtxSetCaching(void *ctx, int mode, int cacheSize,
    int contextIdLen, void *contextId, void *newCb, void *removeCb)
{
    (void)ctx; (void)mode; (void)cacheSize;
    (void)contextIdLen; (void)contextId; (void)newCb; (void)removeCb;
    return 1;
}

int CryptoNative_SslCtxRemoveSession(void *ctx, void *session)
{
    (void)ctx; (void)session;
    return 1;
}

void CryptoNative_SslCtxSetAlpnSelectCb(void *ctx, void *cb, void *arg)
{
    (void)ctx; (void)cb; (void)arg;
}

int32_t CryptoNative_SslSetAlpnProtos(void *ssl, const void *protos, uint32_t len)
{
    (void)ssl; (void)protos; (void)len;
    return 0; /* success -- ALPN not supported but don't fail */
}

void CryptoNative_SslGet0AlpnSelected(void *ssl, const void **protocol, uint32_t *len)
{
    if (protocol) *protocol = NULL;
    if (len) *len = 0;
}

int32_t CryptoNative_SslGetCurrentCipherId(void *ssl_ptr, int32_t *cipherId)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC || !cipherId) return 0;

    int id = mbedtls_ssl_get_ciphersuite_id_from_ssl(&ssl->ssl);
    if (id == 0) return 0;

    *cipherId = id;  /* mbedTLS uses IANA values */
    return 1;  /* success */
}

int32_t CryptoNative_SslGetFinished(void *ssl, void *buf, int32_t count)
{
    (void)ssl; (void)buf; (void)count;
    return 0;
}

int32_t CryptoNative_SslGetPeerFinished(void *ssl, void *buf, int32_t count)
{
    (void)ssl; (void)buf; (void)count;
    return 0;
}

int32_t CryptoNative_SslSessionReused(void *ssl)
{
    (void)ssl;
    return 0;
}

int32_t CryptoNative_SslRenegotiate(void *ssl, int32_t *error)
{
    if (error) *error = PAL_SSL_ERROR_SSL;
    return 0;
}

int32_t CryptoNative_IsSslRenegotiatePending(void *ssl)
{
    (void)ssl;
    return 0;
}

void CryptoNative_SslSetVerifyPeer(void *ssl, int32_t failIfNoPeerCert)
{
    /* Verification is already configured in mono_mbedtls_init() via
     * mbedtls_ssl_conf_authmode(). No per-SSL override needed. */
    (void)ssl; (void)failIfNoPeerCert;
}

void CryptoNative_SslCtxSetCertVerifyCallback(void *ctx, void *callback)
{
    /* Never called back: the callback needs the peer certificates as OpenSSL
     * X509 objects.  mbedTLS verifies the chain and the host name itself, per its
     * authmode, and SslStream then runs its own validation (and the app's
     * callback) after the handshake because it has seen no certificate. */
    (void)ctx; (void)callback;
}

int32_t CryptoNative_SslSetData(void *ssl_ptr, void *ptr)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) return 0;
    ssl->app_data = ptr;
    return 1;
}

void *CryptoNative_SslGetData(void *ssl_ptr)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) return NULL;
    return ssl->app_data;
}

int32_t CryptoNative_SslCtxSetData(void *ctx_ptr, void *ptr)
{
    MbedSslCtx *ctx = (MbedSslCtx *)ctx_ptr;
    if (!ctx || ctx->magic != MBED_SSL_CTX_MAGIC) return 0;
    ctx->app_data = ptr;
    return 1;
}

void *CryptoNative_SslCtxGetData(void *ctx_ptr)
{
    MbedSslCtx *ctx = (MbedSslCtx *)ctx_ptr;
    if (!ctx || ctx->magic != MBED_SSL_CTX_MAGIC) return NULL;
    return ctx->app_data;
}

void *CryptoNative_SslGetClientCAList(void *ssl)
{
    (void)ssl;
    return NULL;
}

int32_t CryptoNative_SslUseCertificate(void *ssl, void *x509)
{
    (void)ssl; (void)x509;
    return 1;
}

int32_t CryptoNative_SslUsePrivateKey(void *ssl, void *pkey)
{
    (void)ssl; (void)pkey;
    return 1;
}

int32_t CryptoNative_SslCtxUseCertificate(void *ctx, void *x509)
{
    (void)ctx; (void)x509;
    return 1;
}

int32_t CryptoNative_SslCtxUsePrivateKey(void *ctx, void *pkey)
{
    (void)ctx; (void)pkey;
    return 1;
}

int32_t CryptoNative_SslCtxCheckPrivateKey(void *ctx)
{
    (void)ctx;
    return 1;
}

int32_t CryptoNative_SslCtxAddExtraChainCert(void *ctx, void *x509)
{
    (void)ctx; (void)x509;
    return 1;
}

int32_t CryptoNative_SslAddExtraChainCert(void *ssl, void *x509)
{
    (void)ssl; (void)x509;
    return 1;
}

int32_t CryptoNative_SslAddClientCAs(void *ssl, void **x509s, uint32_t count)
{
    (void)ssl; (void)x509s; (void)count;
    return 1;
}

void CryptoNative_SslCtxSetDefaultOcspCallback(void *ctx)
{
    (void)ctx;
}

void CryptoNative_SslStapleOcsp(void *ssl, void *buf, int32_t len)
{
    (void)ssl; (void)buf; (void)len;
}

void CryptoNative_SslCtxSetKeylogCallback(void *ctx, void *cb)
{
    (void)ctx; (void)cb;
}

const char *CryptoNative_SslGetServerName(void *ssl_ptr)
{
    MbedSsl *ssl = (MbedSsl *)ssl_ptr;
    if (!ssl || ssl->magic != MBED_SSL_MAGIC) return NULL;
    return ssl->hostname;
}

void *CryptoNative_SslGetSession(void *ssl_ptr)
{
    (void)ssl_ptr;
    return NULL;
}

int32_t CryptoNative_SslSetSession(void *ssl, void *session)
{
    (void)ssl; (void)session;
    return 1;
}

void CryptoNative_SslSessionFree(void *session)
{
    (void)session;
}

const char *CryptoNative_SslSessionGetHostname(void *session)
{
    (void)session;
    return NULL;
}

int CryptoNative_SslSessionSetHostname(void *session, const char *hostname)
{
    (void)session; (void)hostname;
    return 1;
}

void CryptoNative_SslSessionSetData(void *session, void *val)
{
    (void)session; (void)val;
}

void *CryptoNative_SslSessionGetData(void *session)
{
    (void)session;
    return NULL;
}

const char *CryptoNative_GetOpenSslCipherSuiteName(void *ssl, int32_t suite, int32_t *isTls12)
{
    (void)ssl;
    if (isTls12) *isTls12 = 1;  /* we only support TLS 1.2 */
    const char *name = mbedtls_ssl_get_ciphersuite_name(suite);
    return name ? name : "UNKNOWN";
}

int32_t CryptoNative_GetDefaultSignatureAlgorithms(uint16_t *buffer, int32_t *count)
{
    if (count) *count = 0;
    return 0;
}

int32_t CryptoNative_OpenSslGetProtocolSupport(int protocol)
{
    /* We support TLS 1.2 */
    if (protocol == 3072) return 1; /* PAL_SSL_TLS12 */
    return 0;
}

int32_t CryptoNative_SslSetSigalgs(void *ssl, void *str)
{
    (void)ssl; (void)str;
    return 1;
}

int32_t CryptoNative_SslSetClientSigalgs(void *ssl, void *str)
{
    (void)ssl; (void)str;
    return 1;
}

/* ====================================================================
 * Crypto error queue stubs -- managed code calls these for error details
 * ==================================================================== */

uint64_t CryptoNative_ErrPeekError(void)     { return 0; }
uint64_t CryptoNative_ErrPeekLastError(void)  { return 0; }
uint64_t CryptoNative_ErrGetErrorAlloc(void **msg) { if (msg) *msg = NULL; return 0; }
void     CryptoNative_ErrClearError(void)     { }

/* .NET's Interop.ERR.GetSslError calls this to extract the OpenSSL error-queue
 * code when building an exception. mbedTLS has no OpenSSL-style error queue, so
 * report "no queued error" (0) and not-alloc-failure. .NET then throws based on
 * the SSL_ERROR / handshake return instead (the real reason is logged in
 * CryptoNative_SslDoHandshake). Was unmapped -> DllNotFoundException that masked
 * the actual handshake failure. */
uint64_t CryptoNative_ErrGetExceptionError(int32_t *isAllocFailure)
{
    if (isAllocFailure) *isAllocFailure = 0;
    return 0;
}
const char *CryptoNative_ErrReasonErrorString(uint64_t err)
{
    (void)err;
    return "mbedTLS error";
}
