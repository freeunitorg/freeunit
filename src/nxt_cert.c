
/*
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_conf.h>
#include <nxt_cert.h>
#include <nxt_main_process.h>
#include <nxt_checked.h>
#include <nxt_span.h>

#include <dirent.h>


struct nxt_cert_info_s {
    nxt_str_t         name;
    nxt_conf_value_t  *value;
    nxt_mp_t          *mp;

    /* See nxt_cert_digest(). */
    u_char            digest[NXT_CERT_DIGEST_LENGTH];

    /*
     * The disk or the router may not hold this bundle: the router refused
     * the configuration with it, or a store failed and the file may hold
     * either bundle.  See nxt_cert_info_equal().  The flag is only in the
     * memory of the controller.  A new controller reads the bundles from
     * disk with the flag clear, and a file changed by hand is not seen.  In
     * these cases an equal upload is skipped until a different bundle is
     * stored.
     */
    uint8_t           unapplied;  /* 1 bit */
};


typedef struct {
    nxt_str_t         name;
    nxt_fd_t          fd;
} nxt_cert_item_t;


static const nxt_tls_lib_t *nxt_cert_tls_lib(void);
static nxt_cert_t *nxt_cert_fd(nxt_task_t *task, nxt_fd_t fd);
static nxt_int_t nxt_cert_digest(nxt_cert_t *cert, u_char *digest);
static nxt_cert_info_t *nxt_cert_info_find(nxt_str_t *name);
static nxt_conf_value_t *nxt_cert_details(nxt_mp_t *mp, nxt_cert_t *cert);
static void nxt_cert_buf_completion(nxt_task_t *task, void *obj, void *data);
static nxt_int_t nxt_cert_store_name(nxt_buf_t *b, nxt_span_t *span,
    nxt_str_t *name);


static nxt_lvlhsh_t  nxt_cert_info;


/*
 * The TLS backend reads the certificates.  NULL means that this process has
 * no backend: no bundle can be read then.
 */
static const nxt_tls_lib_t *
nxt_cert_tls_lib(void)
{
    nxt_thread_t  *thread;

    thread = nxt_thread();

    return thread->runtime->tls;
}


nxt_cert_t *
nxt_cert_mem(nxt_task_t *task, nxt_buf_mem_t *mbuf)
{
    const nxt_tls_lib_t  *lib;

    lib = nxt_cert_tls_lib();

    return (lib != NULL) ? lib->cert_mem(task, mbuf) : NULL;
}


static nxt_cert_t *
nxt_cert_fd(nxt_task_t *task, nxt_fd_t fd)
{
    const nxt_tls_lib_t  *lib;

    lib = nxt_cert_tls_lib();

    return (lib != NULL) ? lib->cert_fd(task, fd) : NULL;
}


void
nxt_cert_destroy(nxt_cert_t *cert)
{
    const nxt_tls_lib_t  *lib;

    lib = nxt_cert_tls_lib();

    if (lib != NULL) {
        lib->cert_destroy(cert);
    }
}


static nxt_int_t
nxt_cert_digest(nxt_cert_t *cert, u_char *digest)
{
    const nxt_tls_lib_t  *lib;

    lib = nxt_cert_tls_lib();

    return (lib != NULL) ? lib->cert_digest(cert, digest) : NXT_ERROR;
}


static nxt_conf_value_t *
nxt_cert_details(nxt_mp_t *mp, nxt_cert_t *cert)
{
    const nxt_tls_lib_t  *lib;

    lib = nxt_cert_tls_lib();

    return (lib != NULL) ? lib->cert_details(mp, cert) : NULL;
}


static nxt_int_t
nxt_cert_info_hash_test(nxt_lvlhsh_query_t *lhq, void *data)
{
    nxt_cert_info_t  *info;

    info = data;

    if (nxt_strcasestr_eq(&lhq->key, &info->name)) {
        return NXT_OK;
    }

    return NXT_DECLINED;
}


static const nxt_lvlhsh_proto_t  nxt_cert_info_hash_proto
    nxt_aligned(64) =
{
    NXT_LVLHSH_DEFAULT,
    nxt_cert_info_hash_test,
    nxt_lvlhsh_alloc,
    nxt_lvlhsh_free,
};


void
nxt_cert_info_init(nxt_task_t *task, nxt_array_t *certs)
{
    uint32_t         i;
    nxt_cert_t       *cert;
    nxt_cert_item_t  *items;

    for (items = certs->elts, i = 0; i < certs->nelts; i++) {
        cert = nxt_cert_fd(task, items[i].fd);

        if (nxt_slow_path(cert == NULL)) {
            continue;
        }

        (void) nxt_cert_info_save(&items[i].name, cert);

        nxt_cert_destroy(cert);
    }
}


nxt_int_t
nxt_cert_info_save(nxt_str_t *name, nxt_cert_t *cert)
{
    nxt_cert_info_t  *info, *old;

    info = nxt_cert_info_create(name, cert);
    if (nxt_slow_path(info == NULL)) {
        return NXT_ERROR;
    }

    if (nxt_slow_path(nxt_cert_info_replace(info, &old) != NXT_OK)) {
        nxt_cert_info_release(info);
        return NXT_ERROR;
    }

    nxt_cert_info_release(old);

    return NXT_OK;
}


/*
 * Make the metadata of a bundle without publishing it.  The controller calls
 * this and nxt_cert_info_replace() before main replaces the file, so that a
 * failed allocation does not change the stored bundle.
 */
nxt_cert_info_t *
nxt_cert_info_create(nxt_str_t *name, nxt_cert_t *cert)
{
    nxt_mp_t          *mp;
    nxt_cert_info_t   *info;
    nxt_conf_value_t  *value;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NULL;
    }

    info = nxt_mp_get(mp, sizeof(nxt_cert_info_t));
    if (nxt_slow_path(info == NULL)) {
        goto fail;
    }

    name = nxt_str_dup(mp, &info->name, name);
    if (nxt_slow_path(name == NULL)) {
        goto fail;
    }

    value = nxt_cert_details(mp, cert);
    if (nxt_slow_path(value == NULL)) {
        goto fail;
    }

    if (nxt_slow_path(nxt_cert_digest(cert, info->digest) != NXT_OK)) {
        goto fail;
    }

    info->mp = mp;
    info->value = value;
    info->unapplied = 0;

    return info;

fail:

    nxt_mp_destroy(mp);
    return NULL;
}


/*
 * Whether "cert" holds the same certificates as the stored bundle "name",
 * and the router has that bundle.  The controller then stores nothing and
 * applies nothing.  After a store whose configuration the router refused,
 * this is false until the same name is stored and applied once more, so a
 * repeated upload of that bundle is a full one.
 */
nxt_bool_t
nxt_cert_info_equal(nxt_str_t *name, nxt_cert_t *cert)
{
    u_char           digest[NXT_CERT_DIGEST_LENGTH];
    nxt_cert_info_t  *info;

    info = nxt_cert_info_find(name);

    if (info == NULL || info->unapplied) {
        return 0;
    }

    if (nxt_slow_path(nxt_cert_digest(cert, digest) != NXT_OK)) {
        return 0;
    }

    return (memcmp(digest, info->digest, NXT_CERT_DIGEST_LENGTH) == 0);
}


/* The controller records whether the router took the stored bundle. */
void
nxt_cert_info_applied(nxt_str_t *name, nxt_bool_t applied)
{
    nxt_cert_info_t  *info;

    info = nxt_cert_info_find(name);

    if (info != NULL) {
        info->unapplied = !applied;
    }
}


/*
 * Put the metadata in the hash.  "old" gets the old metadata of the same
 * name, or NULL when the name is new.  The caller keeps "old" until it calls
 * nxt_cert_info_release() or nxt_cert_info_restore().  On failure, the hash
 * does not change.
 */
nxt_int_t
nxt_cert_info_replace(nxt_cert_info_t *info, nxt_cert_info_t **old)
{
    nxt_int_t           ret;
    nxt_lvlhsh_query_t  lhq;

    lhq.key_hash = nxt_djb_hash(info->name.start, info->name.length);
    lhq.replace = 1;
    lhq.key = info->name;
    lhq.value = info;
    lhq.proto = &nxt_cert_info_hash_proto;

    ret = nxt_lvlhsh_insert(&nxt_cert_info, &lhq);
    if (nxt_slow_path(ret != NXT_OK)) {
        return NXT_ERROR;
    }

    *old = (lhq.value != info) ? lhq.value : NULL;

    return NXT_OK;
}


/*
 * Undo nxt_cert_info_replace() after a failed store: put the old metadata
 * back, or remove the name when it was new.  Both only free memory, so this
 * cannot fail.  Releases "info".
 *
 * Main can fail or die after it renamed the new file over the old one, so
 * the file can hold either bundle.  The old metadata is thus marked as not
 * applied, and the next upload of either bundle is a full store.
 */
void
nxt_cert_info_restore(nxt_cert_info_t *info, nxt_cert_info_t *old)
{
    nxt_lvlhsh_query_t  lhq;

    lhq.key_hash = nxt_djb_hash(info->name.start, info->name.length);
    lhq.key = info->name;
    lhq.proto = &nxt_cert_info_hash_proto;

    if (old != NULL) {
        old->unapplied = 1;

        lhq.replace = 1;
        lhq.value = old;

        (void) nxt_lvlhsh_insert(&nxt_cert_info, &lhq);

    } else {
        (void) nxt_lvlhsh_delete(&nxt_cert_info, &lhq);
    }

    nxt_cert_info_release(info);
}


void
nxt_cert_info_release(nxt_cert_info_t *info)
{
    if (info != NULL) {
        nxt_mp_destroy(info->mp);
    }
}


static nxt_cert_info_t *
nxt_cert_info_find(nxt_str_t *name)
{
    nxt_int_t           ret;
    nxt_lvlhsh_query_t  lhq;

    lhq.key_hash = nxt_djb_hash(name->start, name->length);
    lhq.key = *name;
    lhq.proto = &nxt_cert_info_hash_proto;

    ret = nxt_lvlhsh_find(&nxt_cert_info, &lhq);
    if (ret != NXT_OK) {
        return NULL;
    }

    return lhq.value;
}


nxt_conf_value_t *
nxt_cert_info_get(nxt_str_t *name)
{
    nxt_cert_info_t  *info;

    info = nxt_cert_info_find(name);

    return (info != NULL) ? info->value : NULL;
}


nxt_conf_value_t *
nxt_cert_info_get_all(nxt_mp_t *mp)
{
    uint32_t           i;
    nxt_cert_info_t    *info;
    nxt_conf_value_t   *all;
    nxt_lvlhsh_each_t  lhe;

    nxt_lvlhsh_each_init(&lhe, &nxt_cert_info_hash_proto);

    i = 0;

    for ( ;; ) {
        info = nxt_lvlhsh_each(&nxt_cert_info, &lhe);

        if (info == NULL) {
            break;
        }

        i++;
    }

    all = nxt_conf_create_object(mp, i);
    if (nxt_slow_path(all == NULL)) {
        return NULL;
    }

    nxt_lvlhsh_each_init(&lhe, &nxt_cert_info_hash_proto);

    i = 0;

    for ( ;; ) {
        info = nxt_lvlhsh_each(&nxt_cert_info, &lhe);

        if (info == NULL) {
            break;
        }

        nxt_conf_set_member(all, &info->name, info->value, i);

        i++;
    }

    return all;
}


nxt_int_t
nxt_cert_info_delete(nxt_str_t *name)
{
    nxt_int_t           ret;
    nxt_cert_info_t     *info;
    nxt_lvlhsh_query_t  lhq;

    lhq.key_hash = nxt_djb_hash(name->start, name->length);
    lhq.key = *name;
    lhq.proto = &nxt_cert_info_hash_proto;

    ret = nxt_lvlhsh_delete(&nxt_cert_info, &lhq);

    if (ret == NXT_OK) {
        info = lhq.value;
        nxt_mp_destroy(info->mp);
    }

    return ret;
}



nxt_array_t *
nxt_cert_store_load(nxt_task_t *task, nxt_mp_t *mp)
{
    DIR              *dir;
    size_t           size, alloc;
    u_char           *buf, *p;
    nxt_str_t        name;
    nxt_int_t        ret;
    nxt_file_t       file;
    nxt_array_t      *certs;
    nxt_runtime_t    *rt;
    struct dirent    *de;
    nxt_cert_item_t  *item;

    rt = task->thread->runtime;

    if (nxt_slow_path(rt->certs.start == NULL)) {
        nxt_alert(task, "no certificates storage directory");
        return NULL;
    }

    certs = nxt_array_create(mp, 16, sizeof(nxt_cert_item_t));
    if (nxt_slow_path(certs == NULL)) {
        return NULL;
    }

    buf = NULL;
    alloc = 0;

    dir = opendir((char *) rt->certs.start);
    if (nxt_slow_path(dir == NULL)) {
        nxt_alert(task, "opendir(\"%s\") failed %E",
                  rt->certs.start, nxt_errno);
        goto fail;
    }

    for ( ;; ) {
        de = readdir(dir);
        if (de == NULL) {
            break;
        }

        nxt_debug(task, "readdir(\"%s\"): \"%s\"", rt->certs.start, de->d_name);

        name.length = nxt_strlen(de->d_name);
        name.start = (u_char *) de->d_name;

        /* ".", "..", and the names the store keeps for itself. */
        if (name.start[0] == '.') {
            continue;
        }

        item = nxt_array_add(certs);
        if (nxt_slow_path(item == NULL)) {
            goto fail;
        }

        item->fd = -1;

        size = rt->certs.length + name.length + 1;

        if (size > alloc) {
            size += 32;

            p = nxt_realloc(buf, size);
            if (p == NULL) {
                goto fail;
            }

            alloc = size;
            buf = p;
        }

        p = nxt_cpymem(buf, rt->certs.start, rt->certs.length);
        p = nxt_cpymem(p, name.start, name.length + 1);

        nxt_memzero(&file, sizeof(nxt_file_t));

        file.name = buf;

        ret = nxt_file_open(task, &file, NXT_FILE_RDONLY, NXT_FILE_OPEN,
                            NXT_FILE_OWNER_ACCESS);


        if (nxt_slow_path(ret != NXT_OK)) {
            nxt_array_remove_last(certs);
            continue;
        }

        item->fd = file.fd;

        if (nxt_slow_path(nxt_str_dup(mp, &item->name, &name) == NULL)) {
            goto fail;
        }
    }

    if (buf != NULL) {
        nxt_free(buf);
    }

    (void) closedir(dir);

    return certs;

fail:

    if (buf != NULL) {
        nxt_free(buf);
    }

    if (dir != NULL) {
        (void) closedir(dir);
    }

    nxt_cert_store_release(certs);

    return NULL;
}


void
nxt_cert_store_release(nxt_array_t *certs)
{
    uint32_t         i;
    nxt_cert_item_t  *items;

    for (items = certs->elts, i = 0;
         i < certs->nelts;
         i++)
    {
        nxt_fd_close(items[i].fd);
    }

    nxt_array_destroy(certs);
}


#if 0

void
nxt_cert_store_discovery_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    DIR            *dir;
    size_t         size;
    nxt_buf_t      *b;
    nxt_int_t      ret;
    nxt_port_t     *port;
    nxt_runtime_t  *rt;
    struct dirent  *de;

    port = nxt_runtime_port_find(task->thread->runtime, msg->port_msg.pid,
                                 msg->port_msg.reply_port);

    if (nxt_slow_path(port == NULL)) {
        return;
    }

    b = NULL;
    dir = NULL;

    rt = task->thread->runtime;

    if (nxt_slow_path(rt->certs.start == NULL)) {
        nxt_alert(task, "no certificates storage directory");
        goto fail;
    }

    dir = opendir((char *) rt->certs.start);
    if (nxt_slow_path(dir == NULL)) {
        nxt_alert(task, "opendir(\"%s\") failed %E",
                  rt->certs.start, nxt_errno);
        goto fail;
    }

    size = 0;

    for ( ;; ) {
        de = readdir(dir);
        if (de == NULL) {
            break;
        }

        if (de->d_type != DT_REG) {
            continue;
        }

        size += nxt_strlen(de->d_name) + 1;
    }

    b = nxt_port_mmap_get_buf(task, port, size);
    if (nxt_slow_path(b == NULL)) {
        goto fail;
    }

    rewinddir(dir);

    for ( ;; ) {
        de = readdir(dir);
        if (de == NULL) {
            break;
        }

        if (de->d_type != DT_REG) {
            continue;
        }

        size = nxt_strlen(de->d_name) + 1;

        if (nxt_slow_path(size > (size_t) nxt_buf_mem_free_size(&b->mem))) {
            b->mem.free = b->mem.start;
            break;
        }

        b->mem.free = nxt_cpymem(b->mem.free, de->d_name, size);
    }

    (void) closedir(dir);
    dir = NULL;

    if (nxt_slow_path(nxt_buf_mem_free_size(&b->mem) != 0)) {
        nxt_alert(task, "certificates storage directory "
                  "has changed while reading it");
        goto fail;
    }

    ret = nxt_port_socket_write(task, port, NXT_PORT_MSG_RPC_READY_LAST, -1,
                                msg->port_msg.stream, 0, b);

    if (nxt_fast_path(ret == NXT_OK)) {
        return;
    }

fail:

    if (dir != NULL) {
        (void) closedir(dir);
    }

    if (b != NULL) {
        b->completion_handler(task, b, b->parent);
    }

    (void) nxt_port_socket_write(task, port, NXT_PORT_MSG_RPC_ERROR, -1,
                                 msg->port_msg.stream, 0, NULL);
}

#endif


void
nxt_cert_store_get(nxt_task_t *task, nxt_str_t *name, nxt_mp_t *mp,
    nxt_port_rpc_handler_t handler, void *ctx)
{
    uint32_t       stream;
    nxt_int_t      ret;
    nxt_buf_t      *b;
    nxt_port_t     *main_port, *recv_port;
    nxt_runtime_t  *rt;

    b = nxt_buf_mem_alloc(mp, name->length + 1, 0);
    if (nxt_slow_path(b == NULL)) {
        goto fail;
    }

    b->completion_handler = nxt_cert_buf_completion;

    nxt_buf_cpystr(b, name);
    *b->mem.free++ = '\0';

    rt = task->thread->runtime;
    main_port = rt->port_by_type[NXT_PROCESS_MAIN];
    recv_port = rt->port_by_type[rt->type];

    stream = nxt_port_rpc_register_handler(task, recv_port, handler, handler,
                                           -1, ctx);
    if (nxt_slow_path(stream == 0)) {
        goto fail;
    }

    ret = nxt_port_socket_write(task, main_port, NXT_PORT_MSG_CERT_GET, -1,
                                stream, recv_port->id, b);

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_port_rpc_cancel(task, recv_port, stream);
        goto fail;
    }

    /* Retain after hand-off: failure paths above must not leave an orphaned
     * refcount that the completion handler can never release. */
    nxt_mp_retain(mp);

    return;

fail:

    handler(task, NULL, ctx);
}


static void
nxt_cert_buf_completion(nxt_task_t *task, void *obj, void *data)
{
    nxt_mp_t   *mp;
    nxt_buf_t  *b;

    b = obj;
    mp = b->data;
    nxt_assert(b->next == NULL);

    nxt_mp_free(mp, b);
    nxt_mp_release(mp);
}


void
nxt_cert_store_get_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    u_char               *p;
    size_t               size;
    nxt_int_t            ret;
    nxt_str_t            name;
    nxt_file_t           file;
    nxt_port_t           *port;
    nxt_span_t           span;
    nxt_runtime_t        *rt;
    nxt_port_msg_type_t  type;

    /*
     * Look up the sender's port via the kernel-validated PID
     * (SCM_CREDENTIALS).  msg->port_msg.pid is self-declared, so using
     * it would let a compromised worker spoof the router and pull
     * arbitrary certificate material out of main.
     *
     * Only the router reads bundles: it opens every bundle a listener
     * names during a reconfiguration.  The controller parses a bundle
     * from the request body and sends it to main with CERT_STORE; it
     * never reads one back.
     */
    port = nxt_runtime_port_find(task->thread->runtime,
                                 nxt_recv_msg_cmsg_pid(msg),
                                 msg->port_msg.reply_port);

    if (nxt_slow_path(port == NULL)) {
        nxt_alert(task, "process port not found (pid %PI, reply_port %d)",
                  nxt_recv_msg_cmsg_pid(msg), msg->port_msg.reply_port);
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    if (nxt_slow_path(port->type != NXT_PROCESS_ROUTER)) {
        nxt_alert(task, "process %PI cannot read certificates",
                  nxt_recv_msg_cmsg_pid(msg));
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    /* A CERT_GET request has no descriptor.  Close any that came with it. */
    nxt_port_recv_msg_close_fds(msg);

    nxt_memzero(&file, sizeof(nxt_file_t));

    file.fd = -1;
    type = NXT_PORT_MSG_RPC_ERROR;

    rt = task->thread->runtime;

    if (nxt_slow_path(rt->certs.start == NULL)) {
        nxt_alert(task, "no certificates storage directory");
        goto error;
    }

    /*
     * Main builds a path from the name and does not trust the router:
     * check it as for CERT_STORE and CERT_DELETE, with no bytes after it.
     */
    if (nxt_slow_path(nxt_cert_store_name(msg->buf, &span, &name) != NXT_OK
                      || nxt_span_len(&span) != 0))
    {
        nxt_alert(task, "cert_get_handler: invalid certificate name");
        goto error;
    }

    /* "<certs><name>" and its NUL. */
    if (nxt_slow_path(nxt_size_add(rt->certs.length, name.length, &size) != 0
                      || nxt_size_add(size, 1, &size) != 0))
    {
        goto error;
    }

    file.name = nxt_malloc(size);

    if (nxt_slow_path(file.name == NULL)) {
        goto error;
    }

    p = nxt_cpymem(file.name, rt->certs.start, rt->certs.length);
    p = nxt_cpymem(p, name.start, name.length + 1);

    ret = nxt_file_open(task, &file, NXT_FILE_RDONLY, NXT_FILE_OPEN,
                        NXT_FILE_OWNER_ACCESS);

    nxt_free(file.name);

    if (nxt_fast_path(ret == NXT_OK)) {
        type = NXT_PORT_MSG_RPC_READY_LAST | NXT_PORT_MSG_CLOSE_FD;
    }

error:

    if (nxt_port_socket_write(task, port, type, file.fd,
                              msg->port_msg.stream, 0, NULL)
        != NXT_OK
        && file.fd != -1)
    {
        /*
         * On send failure (e.g. malloc failure inside the port machinery)
         * the port layer never takes ownership of the fd, so close it
         * here to avoid leaking an open file descriptor in the privileged
         * main process.  Use nxt_fd_close() rather than nxt_file_close():
         * file.name has already been freed above and the latter would
         * dereference it through "%FN" on a close-failure log path.
         */
        nxt_fd_close(file.fd);
        file.fd = -1;
    }
}


/*
 * Send "mbuf" to main to store it as the bundle "name".  The bundle goes in
 * a shared memory segment, as conf.json does.  The port message holds the
 * NUL-terminated name, followed by the size.  "handler" gets RPC_READY when
 * the file is in place, and RPC_ERROR or a NULL message otherwise.
 */
void
nxt_cert_store_put(nxt_task_t *task, nxt_str_t *name, nxt_buf_mem_t *mbuf,
    nxt_mp_t *mp, nxt_port_rpc_handler_t handler, void *ctx)
{
    void           *mem;
    size_t         size;
    uint32_t       stream;
    nxt_fd_t       fd;
    nxt_int_t      ret;
    nxt_buf_t      *b;
    nxt_port_t     *main_port, *ctl_port;
    nxt_runtime_t  *rt;

    size = nxt_buf_mem_used_size(mbuf);

    fd = nxt_shm_open(task, size);
    if (nxt_slow_path(fd == -1)) {
        goto fail;
    }

    mem = nxt_mem_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (nxt_slow_path(mem == MAP_FAILED)) {
        goto fail;
    }

    nxt_memcpy(mem, mbuf->pos, size);
    nxt_mem_munmap(mem, size);

    b = nxt_buf_mem_alloc(mp, name->length + 1 + sizeof(size_t), 0);
    if (nxt_slow_path(b == NULL)) {
        goto fail;
    }

    b->completion_handler = nxt_cert_buf_completion;

    nxt_buf_cpystr(b, name);
    *b->mem.free++ = '\0';
    b->mem.free = nxt_cpymem(b->mem.free, &size, sizeof(size_t));

    rt = task->thread->runtime;
    main_port = rt->port_by_type[NXT_PROCESS_MAIN];
    ctl_port = rt->port_by_type[NXT_PROCESS_CONTROLLER];

    stream = nxt_port_rpc_register_handler(task, ctl_port, handler, handler,
                                           -1, ctx);
    if (nxt_slow_path(stream == 0)) {
        goto fail;
    }

    ret = nxt_port_socket_write(task, main_port,
                                NXT_PORT_MSG_CERT_STORE | NXT_PORT_MSG_CLOSE_FD,
                                fd, stream, ctl_port->id, b);

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_port_rpc_cancel(task, ctl_port, stream);
        goto fail;
    }

    /* See nxt_cert_store_get(). */
    nxt_mp_retain(mp);

    return;

fail:

    /* The port layer owns the descriptor only after a successful write. */
    if (fd != -1) {
        nxt_fd_close(fd);
    }

    handler(task, NULL, ctx);
}


/*
 * The name of a bundle in a message of the controller or the router: in one
 * buffer, NUL-terminated, not empty, at most NXT_CERT_NAME_MAX_LENGTH bytes,
 * without "/", and not starting with ".".  The senders check the name
 * already, but they are unprivileged, and main builds a path from the name.
 * "span" is left at the first byte after the NUL.
 */
static nxt_int_t
nxt_cert_store_name(nxt_buf_t *b, nxt_span_t *span, nxt_str_t *name)
{
    u_char        *nul;
    const u_char  *start;

    if (b == NULL || b->next != NULL) {
        return NXT_ERROR;
    }

    nxt_span_init(span, b->mem.pos, b->mem.free);

    nul = memchr(b->mem.pos, '\0', nxt_span_len(span));
    if (nul == NULL) {
        return NXT_ERROR;
    }

    name->length = nul - b->mem.pos;

    if (nxt_span_take(span, name->length + 1, &start) != 0
        || name->length == 0
        || name->length > NXT_CERT_NAME_MAX_LENGTH
        || start[0] == '.'
        || memchr(start, '/', name->length) != NULL)
    {
        return NXT_ERROR;
    }

    name->start = b->mem.pos;

    return NXT_OK;
}


/*
 * Main's side of nxt_cert_store_put().  The store child of main writes the
 * bundle to "certs/.store.tmp" and renames it over "certs/<name>", so a
 * reader sees the old bundle or the new one, never a partial file.  The
 * temporary name is fixed, so a name of NAME_MAX bytes still works, and one
 * name is enough: one store child runs at a time, and a bundle name cannot
 * start with ".".  The controller is unprivileged, so main checks the
 * sender and the name again.
 *
 * Main answers when the store child exits (nxt_main_store_submit()), so
 * the controller answers 200 only when the bundle is on disk.  The two
 * fsync(2) calls of the store do not stop main.
 */
void
nxt_cert_store_put_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    size_t                size;
    u_char                *mem;
    nxt_str_t             name;
    nxt_file_t            file;
    nxt_port_t            *port;
    nxt_span_t            span;
    nxt_runtime_t         *rt;
    nxt_main_store_job_t  *job;

    port = nxt_runtime_port_find(task->thread->runtime,
                                 nxt_recv_msg_cmsg_pid(msg),
                                 msg->port_msg.reply_port);

    if (nxt_slow_path(port == NULL || port->type != NXT_PROCESS_CONTROLLER)) {
        nxt_alert(task, "process %PI cannot store certificates",
                  nxt_recv_msg_cmsg_pid(msg));
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    rt = task->thread->runtime;

    mem = NULL;

    if (nxt_slow_path(rt->certs.start == NULL)) {
        nxt_alert(task, "no certificates storage directory");
        goto fail;
    }

    if (nxt_slow_path(msg->fd[0] == -1)) {
        nxt_alert(task, "cert_store_handler: invalid shm fd");
        goto fail;
    }

    /* The message holds the NUL-terminated name, followed by the size. */

    if (nxt_slow_path(nxt_cert_store_name(msg->buf, &span, &name) != NXT_OK
                      || nxt_span_len(&span) != sizeof(size_t)))
    {
        nxt_alert(task, "cert_store_handler: invalid certificate name");
        goto fail;
    }

    (void) nxt_span_copy(&span, &size, sizeof(size_t));

    if (nxt_slow_path(size == 0 || size > NXT_CERT_STORE_MAX_SIZE)) {
        nxt_alert(task, "cert_store_handler: invalid bundle size %uz", size);
        goto fail;
    }

    /*
     * Copy the bundle with pread() instead of mapping the segment: a
     * sender can shrink a mapped segment, and a read past its end is
     * SIGBUS in main.  A short pread() is only an error.
     */

    mem = nxt_malloc(size);
    if (nxt_slow_path(mem == NULL)) {
        goto fail;
    }

    nxt_memzero(&file, sizeof(nxt_file_t));
    file.fd = msg->fd[0];

    /* nxt_file_read() logs the name when pread() fails; it must not be NULL. */
    file.name = name.start;

    if (nxt_slow_path(nxt_file_read(&file, mem, size, 0) != (ssize_t) size)) {
        nxt_alert(task, "cert_store_handler: short bundle read");
        goto fail;
    }

    job = nxt_main_store_job_create(NXT_MAIN_STORE_PUT, "certificate",
                                    &rt->certs, &name);
    if (nxt_slow_path(job == NULL)) {
        goto fail;
    }

    job->data = mem;
    job->size = size;
    job->reply_pid = port->pid;
    job->reply_port = port->id;
    job->stream = msg->port_msg.stream;

    nxt_port_recv_msg_close_fds(msg);

    nxt_main_store_submit(task, job);

    return;

fail:

    (void) nxt_port_socket_write(task, port, NXT_PORT_MSG_RPC_ERROR, -1,
                                 msg->port_msg.stream, 0, NULL);

    nxt_free(mem);
    nxt_port_recv_msg_close_fds(msg);
}


void
nxt_cert_store_delete(nxt_task_t *task, nxt_str_t *name, nxt_mp_t *mp,
    nxt_port_rpc_handler_t handler, void *ctx)
{
    uint32_t       stream;
    nxt_int_t      ret;
    nxt_buf_t      *b;
    nxt_port_t     *main_port, *ctl_port;
    nxt_runtime_t  *rt;

    b = nxt_buf_mem_alloc(mp, name->length + 1, 0);
    if (nxt_slow_path(b == NULL)) {
        goto fail;
    }

    b->completion_handler = nxt_cert_buf_completion;

    nxt_buf_cpystr(b, name);
    *b->mem.free++ = '\0';

    rt = task->thread->runtime;
    main_port = rt->port_by_type[NXT_PROCESS_MAIN];
    ctl_port = rt->port_by_type[NXT_PROCESS_CONTROLLER];

    stream = nxt_port_rpc_register_handler(task, ctl_port, handler, handler,
                                           -1, ctx);
    if (nxt_slow_path(stream == 0)) {
        goto fail;
    }

    ret = nxt_port_socket_write(task, main_port, NXT_PORT_MSG_CERT_DELETE,
                                -1, stream, ctl_port->id, b);

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_port_rpc_cancel(task, ctl_port, stream);
        goto fail;
    }

    /* See nxt_cert_store_get(). */
    nxt_mp_retain(mp);

    return;

fail:

    handler(task, NULL, ctx);
}


/*
 * The store child of main deletes the bundle, after any store that waits
 * before it.  A delete in main could run before the rename() of an earlier
 * store child of the same bundle, and that rename() would bring the bundle
 * back.  The controller waits for the answer: the bundle is gone from the
 * store only when this job has run.
 */
void
nxt_cert_store_delete_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_str_t             name;
    nxt_port_t            *port;
    nxt_span_t            span;
    nxt_runtime_t         *rt;
    nxt_main_store_job_t  *job;

    port = nxt_runtime_port_find(task->thread->runtime,
                                 nxt_recv_msg_cmsg_pid(msg),
                                 msg->port_msg.reply_port);

    if (nxt_slow_path(port == NULL || port->type != NXT_PROCESS_CONTROLLER)) {
        nxt_alert(task, "process %PI cannot delete certificates",
                  nxt_recv_msg_cmsg_pid(msg));
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    rt = task->thread->runtime;

    if (nxt_slow_path(rt->certs.start == NULL)) {
        nxt_alert(task, "no certificates storage directory");
        goto fail;
    }

    if (nxt_slow_path(nxt_cert_store_name(msg->buf, &span, &name) != NXT_OK
                      || nxt_span_len(&span) != 0))
    {
        nxt_alert(task, "cert_delete_handler: invalid certificate name");
        goto fail;
    }

    job = nxt_main_store_job_create(NXT_MAIN_STORE_DELETE, "certificate",
                                    &rt->certs, &name);

    if (nxt_slow_path(job == NULL)) {
        goto fail;
    }

    job->reply_pid = port->pid;
    job->reply_port = port->id;
    job->stream = msg->port_msg.stream;

    nxt_port_recv_msg_close_fds(msg);

    nxt_main_store_submit(task, job);

    return;

fail:

    (void) nxt_port_socket_write(task, port, NXT_PORT_MSG_RPC_ERROR, -1,
                                 msg->port_msg.stream, 0, NULL);

    nxt_port_recv_msg_close_fds(msg);
}
