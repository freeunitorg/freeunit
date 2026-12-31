
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>


static nxt_bool_t nxt_fd_event_remove(nxt_event_engine_t *engine,
    nxt_fd_event_t *ev);
static nxt_int_t nxt_fd_event_hash_test(nxt_lvlhsh_query_t *lhq, void *data);
static void nxt_fd_event_hash_error(nxt_task_t *task, nxt_fd_t fd);


static const nxt_lvlhsh_proto_t  nxt_event_set_fd_hash_proto  nxt_aligned(64) =
{
    NXT_LVLHSH_LARGE_MEMALIGN,
    nxt_fd_event_hash_test,
    nxt_lvlhsh_alloc,
    nxt_lvlhsh_free,
};


nxt_bool_t
nxt_fd_event_forget(nxt_event_engine_t *engine, nxt_fd_event_t *ev)
{
    nxt_bool_t  gone;

    if (ev->changing) {
        nxt_fd_event_cancel_changes(engine, ev);
    }

    gone = !engine->inherited && nxt_fd_event_remove(engine, ev);

    ev->read = NXT_EVENT_INACTIVE;
    ev->write = NXT_EVENT_INACTIVE;

    /*
     * The caller closes the descriptor in any case.  Nothing can use the
     * number after it is given to others: not a handler which waits here, not
     * one which a forked child has copied, and not a send.
     */
    ev->fd = -1;
    ev->write_ready = 0;

    return gone;
}


static nxt_bool_t
nxt_fd_event_remove(nxt_event_engine_t *engine, nxt_fd_event_t *ev)
{
#if (NXT_HAVE_EPOLL)
    /* The edge-triggered engine has the same function. */
    if (engine->event.poll == nxt_epoll_level_engine.poll) {
        return nxt_epoll_fd_delete(engine, ev, 1);
    }
#endif

#if (NXT_HAVE_DEVPOLL)
    if (engine->event.poll == nxt_devpoll_engine.poll) {
        nxt_devpoll_fd_delete(engine, ev);
    }
#endif

#if (NXT_HAVE_POLLSET)
    if (engine->event.poll == nxt_pollset_engine.poll) {
        nxt_pollset_fd_delete(engine, ev);
    }
#endif

    if (engine->event.poll == nxt_poll_engine.poll) {
        nxt_poll_fd_delete(engine, ev);
    }

    if (engine->event.poll == nxt_select_engine.poll) {
        nxt_fd_event_disable(engine, ev);
    }

    /* The close removes the descriptor from a kqueue and an event port. */

    return 1;
}


/* nxt_murmur_hash2() is unique for 4 bytes. */

static nxt_int_t
nxt_fd_event_hash_test(nxt_lvlhsh_query_t *lhq, void *data)
{
    return NXT_OK;
}


nxt_int_t
nxt_fd_event_hash_add(nxt_lvlhsh_t *lvlhsh, nxt_fd_t fd, nxt_fd_event_t *ev)
{
    nxt_int_t           ret;
    nxt_lvlhsh_query_t  lhq;

    lhq.key_hash = nxt_murmur_hash2(&fd, sizeof(nxt_fd_t));
    lhq.replace = 0;
    lhq.value = ev;
    lhq.proto = &nxt_event_set_fd_hash_proto;

    ret = nxt_lvlhsh_insert(lvlhsh, &lhq);

    if (nxt_fast_path(ret == NXT_OK)) {
        return NXT_OK;
    }

    nxt_alert(ev->task, "fd event %d is already in hash", ev->fd);

    return NXT_ERROR;
}


void *
nxt_fd_event_hash_get(nxt_task_t *task, nxt_lvlhsh_t *lvlhsh, nxt_fd_t fd)
{
    nxt_int_t           ret;
    nxt_lvlhsh_query_t  lhq;

    lhq.key_hash = nxt_murmur_hash2(&fd, sizeof(nxt_fd_t));
    lhq.proto = &nxt_event_set_fd_hash_proto;

    ret = nxt_lvlhsh_find(lvlhsh, &lhq);

    if (nxt_fast_path(ret == NXT_OK)) {
        return lhq.value;
    }

    nxt_fd_event_hash_error(task, fd);

    return NULL;
}


void
nxt_fd_event_hash_delete(nxt_task_t *task, nxt_lvlhsh_t *lvlhsh, nxt_fd_t fd,
    nxt_bool_t ignore)
{
    nxt_int_t           ret;
    nxt_lvlhsh_query_t  lhq;

    lhq.key_hash = nxt_murmur_hash2(&fd, sizeof(nxt_fd_t));
    lhq.proto = &nxt_event_set_fd_hash_proto;

    ret = nxt_lvlhsh_delete(lvlhsh, &lhq);

    if (nxt_slow_path(ret != NXT_OK)) {
        if (!ignore) {
            nxt_fd_event_hash_error(task, fd);
        }
    }
}


void
nxt_fd_event_hash_destroy(nxt_lvlhsh_t *lvlhsh)
{
    nxt_fd_event_t  *ev;

    do {
        ev = nxt_lvlhsh_retrieve(lvlhsh, &nxt_event_set_fd_hash_proto, NULL);

    } while (ev != NULL);
}


static void
nxt_fd_event_hash_error(nxt_task_t *task, nxt_fd_t fd)
{
    nxt_alert(task, "fd event %d not found in hash", fd);
}
