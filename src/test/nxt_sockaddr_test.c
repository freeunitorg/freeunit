/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * nxt_sockaddr_cmp() decides whether two addresses name the same socket.
 * The socket type, the family, the port and the address must all match.
 * A Unix domain name is compared up to socklen, so a pathname and an
 * abstract name never compare equal, and a name that differs only in its
 * last byte is different.
 *
 * nxt_getsockname() returns the address the kernel gives a bound socket.
 * An unnamed Unix socket is normalised to a sockaddr_un with a one byte
 * sun_path.
 *
 * nxt_sockaddr_inet_parse() is static, so its error branches are checked
 * through nxt_sockaddr_parse_optport(): a host that is not an IPv4 address,
 * a port outside 1..65535 and a port that is not a number must fail.
 * nxt_sockaddr_parse() must also reject an address without a port.
 */

#include <nxt_main.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include "nxt_tests.h"


static nxt_bool_t
nxt_sockaddr_test_check(nxt_thread_t *thr, nxt_bool_t ok, const char *what)
{
    if (!ok) {
        nxt_log_alert(thr->log, "sockaddr test failed: %s", what);
    }

    return ok;
}


/* Compares two addresses; a NULL address is always a failure. */

static nxt_bool_t
nxt_sockaddr_test_expect(nxt_thread_t *thr, nxt_sockaddr_t *sa1,
    nxt_sockaddr_t *sa2, nxt_bool_t same, const char *what)
{
    if (sa1 == NULL || sa2 == NULL) {
        return nxt_sockaddr_test_check(thr, 0, what);
    }

    return nxt_sockaddr_test_check(thr,
                                   (nxt_sockaddr_cmp(sa1, sa2) != 0)
                                   == (same != 0),
                                   what);
}


static nxt_sockaddr_t *
nxt_sockaddr_test_parse(nxt_mp_t *mp, const char *text)
{
    nxt_str_t  str;

    str.start = (u_char *) text;
    str.length = strlen(text);

    return nxt_sockaddr_parse_optport(mp, &str);
}


/* An IPv4 address; host and port are in host byte order. */

static nxt_sockaddr_t *
nxt_sockaddr_test_inet(nxt_mp_t *mp, in_addr_t host, in_port_t port)
{
    nxt_sockaddr_t  *sa;

    sa = nxt_sockaddr_alloc(mp, sizeof(struct sockaddr_in),
                            NXT_INET_ADDR_STR_LEN);

    if (sa != NULL) {
        sa->u.sockaddr_in.sin_family = AF_INET;
        sa->u.sockaddr_in.sin_addr.s_addr = htonl(host);
        sa->u.sockaddr_in.sin_port = htons(port);
    }

    return sa;
}


/*
 * A sockaddr of the largest size, with the family set by the caller.
 * sa_family, sin_port and sin_addr (or sin6_flowinfo) sit at the same
 * offsets in every family, so the same bytes can stand for any of them.
 */

static nxt_sockaddr_t *
nxt_sockaddr_test_wide(nxt_mp_t *mp, sa_family_t family, in_addr_t host,
    in_port_t port)
{
    nxt_sockaddr_t  *sa;

    sa = nxt_sockaddr_alloc(mp, sizeof(struct sockaddr_in6),
                            NXT_INET6_ADDR_STR_LEN);

    if (sa != NULL) {
        sa->u.sockaddr.sa_family = family;
        sa->u.sockaddr_in.sin_port = htons(port);
        sa->u.sockaddr_in.sin_addr.s_addr = htonl(host);
    }

    return sa;
}


#if (NXT_INET6)

/* An IPv6 address 2001:db8::<last> built by hand; no socket is needed. */

static nxt_sockaddr_t *
nxt_sockaddr_test_inet6(nxt_mp_t *mp, uint8_t last, in_port_t port)
{
    nxt_sockaddr_t  *sa;

    sa = nxt_sockaddr_alloc(mp, sizeof(struct sockaddr_in6),
                            NXT_INET6_ADDR_STR_LEN);

    if (sa != NULL) {
        sa->u.sockaddr_in6.sin6_family = AF_INET6;
        sa->u.sockaddr_in6.sin6_port = htons(port);
        sa->u.sockaddr_in6.sin6_addr.s6_addr[0] = 0x20;
        sa->u.sockaddr_in6.sin6_addr.s6_addr[1] = 0x01;
        sa->u.sockaddr_in6.sin6_addr.s6_addr[2] = 0x0d;
        sa->u.sockaddr_in6.sin6_addr.s6_addr[3] = 0xb8;
        sa->u.sockaddr_in6.sin6_addr.s6_addr[15] = last;
    }

    return sa;
}

#endif


#if (NXT_HAVE_UNIX_DOMAIN)

/*
 * A Unix domain address of "n" bytes of sun_path, copied as they are.
 * A pathname includes its trailing zero in "n".  An abstract name starts
 * with a zero byte and has no trailing zero, as in nxt_sockaddr_unix_parse().
 */

static nxt_sockaddr_t *
nxt_sockaddr_test_unix(nxt_mp_t *mp, const char *raw, size_t n)
{
    nxt_sockaddr_t  *sa;

    sa = nxt_sockaddr_alloc(mp, (socklen_t) (offsetof(struct sockaddr_un,
                                                      sun_path) + n),
                            n);

    if (sa != NULL) {
        sa->u.sockaddr_un.sun_family = AF_UNIX;
        memcpy(sa->u.sockaddr_un.sun_path, raw, n);
    }

    return sa;
}

/* Literal names: sizeof() of a pathname includes its trailing zero. */

#define NXT_SOCKADDR_TEST_PATH(mp, lit)                                       \
    nxt_sockaddr_test_unix(mp, lit, sizeof(lit))

#define NXT_SOCKADDR_TEST_ABSTRACT(mp, lit)                                   \
    nxt_sockaddr_test_unix(mp, lit, sizeof(lit) - 1)

#endif


static nxt_bool_t
nxt_sockaddr_test_cmp(nxt_thread_t *thr, nxt_mp_t *mp)
{
    nxt_bool_t      ok;
    nxt_sockaddr_t  *a, *b;

    ok = 1;

    /* IPv4: the same address and port are equal, any change is not. */

    a = nxt_sockaddr_test_inet(mp, INADDR_LOOPBACK, 8080);
    b = nxt_sockaddr_test_inet(mp, INADDR_LOOPBACK, 8080);
    ok = nxt_sockaddr_test_expect(thr, a, b, 1, "IPv4 same address and port")
         && ok;

    b = nxt_sockaddr_test_inet(mp, INADDR_LOOPBACK, 8081);
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "IPv4 different port") && ok;

    b = nxt_sockaddr_test_inet(mp, 0x7f000002, 8080);
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "IPv4 different address")
         && ok;

    /* The socket type is part of the address. */

    a->type = SOCK_STREAM;
    b = nxt_sockaddr_test_inet(mp, INADDR_LOOPBACK, 8080);
    b->type = SOCK_STREAM;
    ok = nxt_sockaddr_test_expect(thr, a, b, 1, "same socket type") && ok;

    b->type = SOCK_DGRAM;
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "different socket type") && ok;

    /* The wildcard is 0.0.0.0, and it is not the loopback address. */

    a = nxt_sockaddr_test_parse(mp, "*:8080");
    b = nxt_sockaddr_test_parse(mp, "0.0.0.0:8080");
    ok = nxt_sockaddr_test_expect(thr, a, b, 1, "wildcard is 0.0.0.0") && ok;

    b = nxt_sockaddr_test_parse(mp, "127.0.0.1:8080");
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "wildcard is not loopback")
         && ok;

    /* Two sockaddrs of the same family with the same bytes are equal. */

    a = nxt_sockaddr_test_wide(mp, AF_INET, INADDR_LOOPBACK, 80);
    b = nxt_sockaddr_test_wide(mp, AF_INET, INADDR_LOOPBACK, 80);
    ok = nxt_sockaddr_test_expect(thr, a, b, 1, "same wide IPv4") && ok;

    /*
     * A different family with the same socklen and the same port and
     * address bytes must not be equal.  Without the family check the
     * IPv4 branch would compare these bytes and call them equal.
     */

#if (NXT_INET6)
    b = nxt_sockaddr_test_wide(mp, AF_INET6, INADDR_LOOPBACK, 80);
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "IPv4 and IPv6 family") && ok;
#endif

#if (NXT_HAVE_UNIX_DOMAIN)
    b = nxt_sockaddr_test_wide(mp, AF_UNIX, INADDR_LOOPBACK, 80);
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "IPv4 and Unix family") && ok;
#endif

#if (NXT_INET6)

    /* IPv6: the port and every byte of the 16 byte address count. */

    a = nxt_sockaddr_test_inet6(mp, 1, 8080);
    b = nxt_sockaddr_test_inet6(mp, 1, 8080);
    ok = nxt_sockaddr_test_expect(thr, a, b, 1, "IPv6 same address") && ok;

    b = nxt_sockaddr_test_inet6(mp, 1, 8081);
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "IPv6 different port") && ok;

    /* Differs in the last byte of the address only. */

    b = nxt_sockaddr_test_inet6(mp, 2, 8080);
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "IPv6 last byte differs")
         && ok;

#endif

#if (NXT_HAVE_UNIX_DOMAIN)

    /* Pathnames: the parser and a hand built sockaddr agree. */

    a = nxt_sockaddr_test_parse(mp, "unix:/nxt/cmp/aa");
    b = NXT_SOCKADDR_TEST_PATH(mp, "/nxt/cmp/aa");
    ok = nxt_sockaddr_test_expect(thr, a, b, 1, "parsed pathname") && ok;

    b = nxt_sockaddr_test_parse(mp, "unix:/nxt/cmp/ab");
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "parsed pathnames differ")
         && ok;

    a = NXT_SOCKADDR_TEST_PATH(mp, "/nxt/cmp/aa");
    b = NXT_SOCKADDR_TEST_PATH(mp, "/nxt/cmp/ab");
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "pathname last char") && ok;

    b = NXT_SOCKADDR_TEST_PATH(mp, "/nxt/xmp/aa");
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "pathname middle char") && ok;

    /*
     * The byte before the end of the socket address counts, even when it
     * is not a zero byte.  Here the first 11 bytes are equal.
     */

    b = nxt_sockaddr_test_unix(mp, "/nxt/cmp/aax", 12);
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "pathname NUL vs 'x'") && ok;

    /* Abstract names (Linux): equal, last byte differs, and pathname. */

#if (NXT_LINUX)

    a = nxt_sockaddr_test_parse(mp, "unix:@nxt/cmp/aa");
    b = NXT_SOCKADDR_TEST_ABSTRACT(mp, "\0nxt/cmp/aa");
    ok = nxt_sockaddr_test_expect(thr, a, b, 1, "abstract name") && ok;

    b = NXT_SOCKADDR_TEST_ABSTRACT(mp, "\0nxt/cmp/ab");
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "abstract last byte") && ok;

    /* Same socklen as the pathname below, but the first byte differs. */

    a = NXT_SOCKADDR_TEST_ABSTRACT(mp, "\0nxt/cmp/aa");
    b = NXT_SOCKADDR_TEST_PATH(mp, "nxt/cmp/aa");
    ok = nxt_sockaddr_test_expect(thr, a, b, 0, "abstract vs pathname") && ok;

#endif

#endif

    return ok;
}


static nxt_bool_t
nxt_sockaddr_test_parse_text(nxt_mp_t *mp, const char *text, in_port_t port,
    nxt_bool_t strict)
{
    nxt_sockaddr_t  *sa;
    nxt_str_t       str;

    str.start = (u_char *) text;
    str.length = strlen(text);

    if (strict) {
        sa = nxt_sockaddr_parse(mp, &str);

    } else {
        sa = nxt_sockaddr_parse_optport(mp, &str);
    }

    if (sa == NULL) {
        return 0;
    }

    return (nxt_sockaddr_port_number(sa) == port);
}


static nxt_bool_t
nxt_sockaddr_test_parse_all(nxt_thread_t *thr, nxt_mp_t *mp)
{
    nxt_bool_t      ok;
    nxt_sockaddr_t  *sa, *want;

    ok = 1;

    /* Valid addresses: the ports at both ends of the range. */

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse_text(mp, "1.2.3.4:65535", 65535, 1),
                 "port 65535 is valid") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse_text(mp, "1.2.3.4:1", 1, 1),
                 "port 1 is valid") && ok;

    /* The parsed address is 1.2.3.4:80, the same as a built one. */

    sa = nxt_sockaddr_test_parse(mp, "1.2.3.4:80");
    want = nxt_sockaddr_test_inet(mp, 0x01020304, 80);
    ok = nxt_sockaddr_test_expect(thr, sa, want, 1, "parsed 1.2.3.4:80")
         && ok;

    /* "*" stands for INADDR_ANY, the same as 0.0.0.0. */

    sa = nxt_sockaddr_test_parse(mp, "*:80");
    want = nxt_sockaddr_test_inet(mp, INADDR_ANY, 80);
    ok = nxt_sockaddr_test_expect(thr, sa, want, 1, "parsed *:80") && ok;

    /* Without a port the optional-port parser gives port 0. */

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse_text(mp, "1.2.3.4", 0, 0),
                 "address without a port") && ok;

    /* The strict parser refuses an address without a port. */

    ok = nxt_sockaddr_test_check(thr,
                 !nxt_sockaddr_test_parse_text(mp, "1.2.3.4", 0, 1),
                 "strict parser accepts no port") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse_text(mp, "*:80", 80, 1),
                 "strict parser refuses *:80") && ok;

    /*
     * Error branches of nxt_sockaddr_inet_parse().  Each case must give NULL.
     * The empty host, a short or long address, and a non-number octet
     * are rejected; so is an octet above 255.
     */

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse(mp, ":8080") == NULL,
                 "empty host accepted") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse(mp, "1.2.3:8080") == NULL,
                 "three octets accepted") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse(mp, "1.2.3.4.5:8080") == NULL,
                 "five octets accepted") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse(mp, "256.1.1.1:8080") == NULL,
                 "octet 256 accepted") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse(mp, "1.2.3.a:8080") == NULL,
                 "letter octet accepted") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse(mp, "1.2.3.:8080") == NULL,
                 "trailing dot accepted") && ok;

    /* Port errors: zero, too large, not a number, empty, negative, huge. */

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse(mp, "1.2.3.4:0") == NULL,
                 "port 0 accepted") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse(mp, "1.2.3.4:65536") == NULL,
                 "port 65536 accepted") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse(mp, "1.2.3.4:x") == NULL,
                 "port x accepted") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse(mp, "1.2.3.4:") == NULL,
                 "empty port accepted") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse(mp, "1.2.3.4:-1") == NULL,
                 "negative port accepted") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 nxt_sockaddr_test_parse(mp, "1.2.3.4:99999999999") == NULL,
                 "overflowing port accepted") && ok;

    return ok;
}


#if (NXT_HAVE_UNIX_DOMAIN)

/*
 * Unnamed sockets: nxt_sockaddr_create() normalises the short sockaddr_un
 * of an unnamed socket to a one byte sun_path.
 */

static nxt_bool_t
nxt_sockaddr_test_getsockname_unnamed(nxt_thread_t *thr, nxt_mp_t *mp)
{
    int             pair[2];
    nxt_bool_t      ok;
    nxt_sockaddr_t  *sa;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
        return nxt_sockaddr_test_check(thr, 0, "socketpair() failed");
    }

    sa = nxt_getsockname(thr->task, mp, pair[0]);

    close(pair[0]);
    close(pair[1]);

    if (sa == NULL) {
        return nxt_sockaddr_test_check(thr, 0, "unnamed getsockname() failed");
    }

    ok = nxt_sockaddr_test_check(thr, sa->u.sockaddr.sa_family == AF_UNIX,
                                 "unnamed socket is not AF_UNIX");

    ok = nxt_sockaddr_test_check(thr,
                 sa->socklen == offsetof(struct sockaddr_un, sun_path) + 1,
                 "unnamed socket is not normalised") && ok;

    return ok;
}


/* A pathname socket, bound in a mkdtemp() directory. */

static nxt_bool_t
nxt_sockaddr_test_getsockname_unix(nxt_thread_t *thr, nxt_mp_t *mp)
{
    int                 s;
    char                dir[] = "/tmp/nxt_sockaddr_test.XXXXXX";
    char                path[96];
    size_t              n;
    nxt_bool_t          ok;
    nxt_sockaddr_t      *sa, *want;
    struct sockaddr_un  un;

    if (mkdtemp(dir) == NULL) {
        return nxt_sockaddr_test_check(thr, 0, "mkdtemp() failed");
    }

    snprintf(path, sizeof(path), "%s/s.sock", dir);

    n = strlen(path);

    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    memcpy(un.sun_path, path, n + 1);

    s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s == -1) {
        rmdir(dir);
        return nxt_sockaddr_test_check(thr, 0, "socket(AF_UNIX) failed");
    }

    if (bind(s, (struct sockaddr *) &un,
             offsetof(struct sockaddr_un, sun_path) + n + 1) != 0
        || listen(s, 1) != 0)
    {
        close(s);
        unlink(path);
        rmdir(dir);
        return nxt_sockaddr_test_check(thr, 0, "bind() of a Unix socket");
    }

    sa = nxt_getsockname(thr->task, mp, s);

    close(s);
    unlink(path);
    rmdir(dir);

    if (sa == NULL) {
        return nxt_sockaddr_test_check(thr, 0, "getsockname(unix) failed");
    }

    ok = nxt_sockaddr_test_check(thr, sa->u.sockaddr.sa_family == AF_UNIX,
                                 "bound socket is not AF_UNIX");

    /* The name is inside socklen; read it only up to socklen. */

    ok = nxt_sockaddr_test_check(thr,
                 sa->socklen >= offsetof(struct sockaddr_un, sun_path) + n
                 && memcmp(sa->u.sockaddr_un.sun_path, path, n) == 0,
                 "bound socket has another path") && ok;

    want = nxt_sockaddr_test_unix(mp, path, n + 1);
    ok = nxt_sockaddr_test_expect(thr, sa, want, 1, "bound pathname") && ok;

    return ok;
}

#endif


static nxt_bool_t
nxt_sockaddr_test_getsockname_inet(nxt_thread_t *thr, nxt_mp_t *mp)
{
    int                 s;
    char                text[64];
    socklen_t           len;
    in_port_t           port, other;
    nxt_bool_t          ok;
    nxt_sockaddr_t      *sa, *want;
    struct sockaddr_in  local;

    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    local.sin_port = 0;

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == -1) {
        return nxt_sockaddr_test_check(thr, 0, "socket(AF_INET) failed");
    }

    if (bind(s, (struct sockaddr *) &local, sizeof(local)) != 0
        || listen(s, 1) != 0)
    {
        close(s);
        return nxt_sockaddr_test_check(thr, 0, "bind 127.0.0.1:0 failed");
    }

    /* The kernel picks the port; read it with plain getsockname(). */

    len = sizeof(local);

    if (getsockname(s, (struct sockaddr *) &local, &len) != 0) {
        close(s);
        return nxt_sockaddr_test_check(thr, 0, "plain getsockname() failed");
    }

    port = ntohs(local.sin_port);

    sa = nxt_getsockname(thr->task, mp, s);

    close(s);

    if (sa == NULL) {
        return nxt_sockaddr_test_check(thr, 0, "getsockname(inet) failed");
    }

    ok = nxt_sockaddr_test_check(thr, sa->u.sockaddr.sa_family == AF_INET,
                                 "bound socket is not AF_INET");

    ok = nxt_sockaddr_test_check(thr,
                 sa->socklen == sizeof(struct sockaddr_in),
                 "bound IPv4 socklen is wrong") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 sa->u.sockaddr_in.sin_addr.s_addr
                 == htonl(INADDR_LOOPBACK),
                 "bound address is not 127.0.0.1") && ok;

    ok = nxt_sockaddr_test_check(thr,
                 port != 0 && nxt_sockaddr_port_number(sa) == port,
                 "bound port is not the kernel port") && ok;

    /*
     * The runtime turns an inherited socket's address into text, so the
     * result must have room for it.
     */

    nxt_sockaddr_text(sa);

    snprintf(text, sizeof(text), "127.0.0.1:%d", (int) port);
    ok = nxt_sockaddr_test_check(thr,
                 sa->length >= strlen(text)
                 && memcmp(nxt_sockaddr_start(sa), text, strlen(text)) == 0,
                 "bound address has no text form") && ok;

    /* The result equals the configured address with the same port. */

    snprintf(text, sizeof(text), "127.0.0.1:%d", (int) port);
    want = nxt_sockaddr_test_parse(mp, text);
    ok = nxt_sockaddr_test_expect(thr, sa, want, 1, "getsockname 127.0.0.1")
         && ok;

    /* Another port must not be equal to it. */

    other = (port == 65535) ? 1 : port + 1;
    snprintf(text, sizeof(text), "127.0.0.1:%d", (int) other);
    want = nxt_sockaddr_test_parse(mp, text);
    ok = nxt_sockaddr_test_expect(thr, sa, want, 0, "other port is equal")
         && ok;

    return ok;
}


static nxt_bool_t
nxt_sockaddr_test_getsockname(nxt_thread_t *thr, nxt_mp_t *mp)
{
    nxt_bool_t  ok;

    ok = nxt_sockaddr_test_getsockname_inet(thr, mp);

#if (NXT_HAVE_UNIX_DOMAIN)
    ok = nxt_sockaddr_test_getsockname_unix(thr, mp) && ok;
    ok = nxt_sockaddr_test_getsockname_unnamed(thr, mp) && ok;
#endif

    /* An invalid descriptor makes getsockname() fail: NULL. */

    ok = nxt_sockaddr_test_check(thr,
                 nxt_getsockname(thr->task, mp, -1) == NULL,
                 "getsockname(-1) did not fail") && ok;

    return ok;
}


nxt_int_t
nxt_sockaddr_test(nxt_thread_t *thr)
{
    nxt_bool_t  ok;
    nxt_mp_t    *mp;

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "sockaddr test started");

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (mp == NULL) {
        return NXT_ERROR;
    }

    ok = nxt_sockaddr_test_cmp(thr, mp);
    ok = nxt_sockaddr_test_parse_all(thr, mp) && ok;
    ok = nxt_sockaddr_test_getsockname(thr, mp) && ok;

    nxt_mp_destroy(mp);

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "sockaddr test finished");

    return ok ? NXT_OK : NXT_ERROR;
}
