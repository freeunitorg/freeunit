
/*
 * Copyright (C) FreeUnit contributors
 */

#ifndef _NXT_H2PROTO_H_INCLUDED_
#define _NXT_H2PROTO_H_INCLUDED_


#include <nxt_main.h>
#include <nxt_http.h>
#include <nxt_router.h>

#include <nghttp2/nghttp2.h>


/*
 * HTTP/2 over TLS with nghttp2 (ADR 0005, phase 1).
 *
 * Two objects with two lifetimes.  nxt_h2proto_t is one per connection and
 * lives in c->mem_pool as c->socket.data.  nxt_h2p_stream_t is one per
 * HTTP/2 stream, allocated from c->mem_pool too, never from the request
 * pool: nghttp2 keeps it as stream user data until on_stream_close, which
 * may run after the request has finished and its pool has been released.
 * The request's close hook sets stream->s.request = NULL; whichever of the two
 * ("request closed", "stream closed") comes last frees the stream.
 *
 * The limits below are constants in this release (ADR 0005, "one knob":
 * the listener option is only "tls": {"http2": true}).
 */

#define NXT_H2P_MAX_CONCURRENT_STREAMS  128
#define NXT_H2P_STREAM_WINDOW           (256 * 1024)
#define NXT_H2P_CONN_WINDOW             (1024 * 1024)
#define NXT_H2P_HEADER_TABLE_SIZE       4096
#define NXT_H2P_MAX_REQUESTS            1000

/*
 * nghttp2's limit of RST_STREAM frames from the client: a burst, then so
 * many a second.  Over it nghttp2 sends GOAWAY and serves no new stream.
 * The burst is well below NXT_H2P_MAX_REQUESTS: with a burst as large as
 * the request cap, a "rapid reset" flood got 1000 requests into the router
 * on every connection and the limit was never reached.  nghttp2 stops
 * counting once any GOAWAY has been submitted, a shutdown notice too; the
 * request cap and the drain timeout still bound such a connection.
 */
#define NXT_H2P_RST_BURST               200
#define NXT_H2P_RST_RATE                33
#define NXT_H2P_MAX_CONTINUATIONS       8
#define NXT_H2P_MAX_SETTINGS            32

#define NXT_H2P_READ_BUFFER_SIZE        16384

/*
 * A buffer is written as one TLS record, which holds 16384 bytes.  A DATA
 * frame with its 9-byte header fits.
 */
#define NXT_H2P_WRITE_BUFFER_SIZE       16384
#define NXT_H2P_DATA_SIZE               (NXT_H2P_WRITE_BUFFER_SIZE - 9)

/* Frames are not pulled from nghttp2 while this many bytes wait in c->write. */
#define NXT_H2P_WRITE_LIMIT             (64 * 1024)


typedef struct nxt_h2proto_s  nxt_h2proto_t;


typedef struct {
    /* The part that is common to the protocols with streams. */
    nxt_http_stream_t           s;

    nxt_h2proto_t               *h2c;
    nxt_queue_link_t            link;      /* nxt_h2proto_t.streams */

    /*
     * engine->timers.now when the stream's own flow-control window ran
     * out with response data to send; the connection window has its own
     * start time in nxt_h2proto_t.
     */
    nxt_msec_t                  window_start;

    /* engine->timers.now when a frame last advanced the stream. */
    nxt_msec_t                  progress;

    int32_t                     id;

    uint8_t                     deferred;      /* 1 bit */
    uint8_t                     closed;        /* 1 bit */
    uint8_t                     no_provider;   /* 1 bit */
    uint8_t                     window_wait;   /* 1 bit */
} nxt_h2p_stream_t;


struct nxt_h2proto_s {
    nghttp2_session             *session;
    nxt_conn_t                  *conn;

    /*
     * The listener configuration the connection started with, referenced
     * until the connection is freed.  Another joint on the listener means
     * the configuration has changed, and the connection drains.
     */
    nxt_socket_conf_joint_t     *joint;

    nxt_queue_t                 streams;   /* of nxt_h2p_stream_t */

    /* Bytes of nghttp2 output waiting in c->write. */
    size_t                      write_size;

    uint32_t                    stream_count;
    uint32_t                    requests_total;

    /* RST_STREAM frames sent because of an error. */
    uint32_t                    resets;

    /* engine->timers.now when the last request has finished. */
    nxt_msec_t                  idle_start;

    /* engine->timers.now when the shutdown notice was submitted. */
    nxt_msec_t                  drain_start;

    /*
     * engine->timers.now when the connection flow-control window ran out
     * while some response had data to send.
     */
    nxt_msec_t                  conn_window_start;

    uint8_t                     posted;         /* 1 bit */
    uint8_t                     goaway_sent;    /* 1 bit */
    /* No reads; closes after the last request and the last write. */
    uint8_t                     closing;        /* 1 bit */
    /* The session must not be used. */
    uint8_t                     failed;         /* 1 bit */
    uint8_t                     draining;       /* 1 bit */
    uint8_t                     window_wait;    /* 1 bit */
};


nxt_inline nxt_h2p_stream_t *
nxt_h2p_request_stream(nxt_http_proto_t proto)
{
    return nxt_container_of(proto.stream, nxt_h2p_stream_t, s);
}


#endif  /* _NXT_H2PROTO_H_INCLUDED_ */
