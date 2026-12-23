
/*
 * Copyright (C) Zhidao HONG
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_http_target.h>


nxt_int_t
nxt_http_rewrite_init(nxt_router_conf_t *rtcf, nxt_http_action_t *action,
    nxt_http_action_conf_t *acf)
{
    nxt_str_t  str;

    nxt_conf_get_string(acf->rewrite, &str);

    /*
     * The result is parsed as an encoded request target.  A variable such as
     * $uri is already decoded: it is written encoded, so that the parse does
     * not decode it a second time.
     */
    action->rewrite = nxt_tstr_compile(rtcf->tstr_state, &str,
                                       NXT_TSTR_URI_ENCODE);
    if (nxt_slow_path(action->rewrite == NULL)) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


nxt_int_t
nxt_http_rewrite(nxt_task_t *task, nxt_http_request_t *r)
{
    nxt_int_t          ret;
    nxt_str_t          str;
    nxt_router_conf_t  *rtcf;
    nxt_http_action_t  *action;
    nxt_http_target_t  target;

    action = r->action;

    if (action == NULL || action->rewrite == NULL) {
        return NXT_OK;
    }

    if (nxt_tstr_is_const(action->rewrite)) {
        nxt_tstr_str(action->rewrite, &str);

    } else {
        rtcf = r->conf->socket_conf->router_conf;

        ret = nxt_tstr_query_init(&r->tstr_query, rtcf->tstr_state,
                                  &r->tstr_cache, r, r->mem_pool);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }

        ret = nxt_tstr_query(task, r->tstr_query, action->rewrite, &str);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }
    }

    nxt_memzero(&target, sizeof(nxt_http_target_t));

    target.mem_pool = r->mem_pool;

    target.start = str.start;
    target.end = str.start + str.length;

    ret = nxt_http_parse_complex_target(&target);
    if (nxt_slow_path(ret != NXT_OK)) {
        return NXT_ERROR;
    }

    /*
     * The parser resolves "." and ".." segments only after a "/".  The
     * route rules and the actions expect a path that starts with "/".  So a
     * result that does not start with "/" is an error.
     */

    if (nxt_slow_path(target.path.length == 0
                      || target.path.start[0] != '/'))
    {
        nxt_log(task, NXT_LOG_ERR, "\"rewrite\" result \"%V\" does not start "
                "with \"/\"", &str);
        return NXT_ERROR;
    }

    r->path = nxt_mp_alloc(r->mem_pool, sizeof(nxt_str_t));
    if (nxt_slow_path(r->path == NULL)) {
        return NXT_ERROR;
    }

    *r->path = target.path;

    r->uri_changed = 1;

    if (nxt_slow_path(r->log_route)) {
        nxt_log(task, NXT_LOG_NOTICE, "URI rewritten to \"%V\"", r->path);
    }

    return NXT_OK;
}
