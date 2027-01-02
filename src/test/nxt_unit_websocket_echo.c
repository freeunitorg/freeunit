
/*
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_port.h>

#include <string.h>
#include <stdlib.h>

#include <nxt_unit.h>
#include <nxt_unit_request.h>
#include <nxt_clang.h>
#include <nxt_websocket.h>
#include <nxt_unit_websocket.h>
#include <nxt_unit_response.h>


/* With the argument "early": the first acknowledgement is not sent yet. */
static int  ws_echo_early;

/* The request of the early upgrade: the router has answered it. */
static int  ws_echo_refused;


/*
 * libunit acknowledges a request before the request handler runs.  This
 * callback sends a 101 response in place of the first acknowledgement.  It
 * has to send something: libunit has told the router to wait for a datagram.
 */

static ssize_t
ws_echo_port_send(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port, const void *buf,
    size_t buf_size, const void *oob, size_t oob_size)
{
    int                  early;
    ssize_t              n;
    struct iovec         iov[2];
    struct msghdr        mh;
    nxt_port_msg_t       msg;
    nxt_unit_response_t  resp;

    memset(&mh, 0, sizeof(struct msghdr));

    iov[0].iov_base = (void *) buf;
    iov[0].iov_len = buf_size;

    mh.msg_iov = iov;
    mh.msg_iovlen = 1;
    mh.msg_control = (void *) (oob_size != 0 ? oob : NULL);
    mh.msg_controllen = oob_size;

    early = 0;

    if (ws_echo_early && buf_size == sizeof(nxt_port_msg_t)) {
        memcpy(&msg, buf, sizeof(nxt_port_msg_t));

        if (msg.type == _NXT_PORT_MSG_REQ_HEADERS_ACK) {
            early = 1;

            msg.type = _NXT_PORT_MSG_DATA;

            memset(&resp, 0, sizeof(nxt_unit_response_t));
            resp.status = 101;

            iov[0].iov_base = &msg;
            iov[1].iov_base = &resp;
            iov[1].iov_len = sizeof(nxt_unit_response_t);

            mh.msg_iovlen = 2;
        }
    }

    do {
        n = sendmsg(port->out_fd, &mh, nxt_unit_port_send_flags(ctx));
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        return (errno == EAGAIN) ? 0 : -1;
    }

    if (early) {
        ws_echo_early = 0;
        ws_echo_refused = 1;
    }

    return buf_size;
}


static void
ws_echo_request_handler(nxt_unit_request_info_t *req)
{
    int         rc;
    const char  *target;

    if (ws_echo_refused) {
        ws_echo_refused = 0;

        nxt_unit_request_done(req, NXT_UNIT_ERROR);
        return;
    }

    rc = NXT_UNIT_OK;
    target = nxt_unit_sptr_get(&req->request->target);

    if (strcmp(target, "/") == 0) {
        if (!nxt_unit_request_is_websocket_handshake(req)) {
            goto notfound;
        }

        rc = nxt_unit_response_init(req, 101, 0, 0);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            goto fail;
        }

        nxt_unit_response_upgrade(req);
        nxt_unit_response_send(req);

        return;
    }

notfound:

    rc = nxt_unit_response_init(req, 404, 0, 0);

fail:

    nxt_unit_request_done(req, rc);
}


static void
ws_echo_websocket_handler(nxt_unit_websocket_frame_t *ws)
{
    uint8_t                  opcode;
    ssize_t                  size;
    nxt_unit_request_info_t  *req;

    static size_t            buf_size = 0;
    static uint8_t           *buf = NULL;

    if (buf_size < ws->content_length) {
        buf = realloc(buf, ws->content_length);
        buf_size = ws->content_length;
    }

    req = ws->req;
    opcode = ws->header->opcode;

    if (opcode == NXT_WEBSOCKET_OP_PONG) {
        nxt_unit_websocket_done(ws);
        return;
    }

    size = nxt_unit_websocket_read(ws, buf, ws->content_length);

    nxt_unit_websocket_send(req, opcode, ws->header->fin, buf, size);
    nxt_unit_websocket_done(ws);

    if (opcode == NXT_WEBSOCKET_OP_CLOSE) {
        nxt_unit_request_done(req, NXT_UNIT_OK);
    }
}


int
main(int argc, char **argv)
{
    nxt_unit_ctx_t   *ctx;
    nxt_unit_init_t  init;

    memset(&init, 0, sizeof(nxt_unit_init_t));

    init.callbacks.request_handler = ws_echo_request_handler;
    init.callbacks.websocket_handler = ws_echo_websocket_handler;

    if (argc > 1 && strcmp(argv[1], "early") == 0) {
        ws_echo_early = 1;
        init.callbacks.port_send = ws_echo_port_send;
    }

    ctx = nxt_unit_init(&init);
    if (ctx == NULL) {
        return 1;
    }

    nxt_unit_run(ctx);
    nxt_unit_done(ctx);

    return 0;
}
