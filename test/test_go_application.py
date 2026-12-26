import os
import re
import socket
import threading

import pytest

from unit.applications.lang.go import ApplicationGo
from unit import port as port_map

prerequisites = {'modules': {'go': 'all'}}

client = ApplicationGo()


def test_go_application_variables(date_to_sec_epoch, sec_epoch):
    client.load('variables')

    body = 'Test body string.'

    resp = client.post(
        headers={
            'Host': 'localhost',
            'Content-Type': 'text/html',
            'Custom-Header': 'blah',
            'Connection': 'close',
        },
        body=body,
    )

    assert resp['status'] == 200, 'status'
    headers = resp['headers']
    header_server = headers.pop('Server')
    assert re.search(r'Unit/[\d\.]+', header_server), 'server header'

    date = headers.pop('Date')
    assert date[-4:] == ' GMT', 'date header timezone'
    assert abs(date_to_sec_epoch(date) - sec_epoch()) < 5, 'date header'

    assert headers == {
        'Content-Length': str(len(body)),
        'Content-Type': 'text/html',
        'Request-Method': 'POST',
        'Request-Uri': '/',
        'Http-Host': 'localhost',
        'Server-Protocol': 'HTTP/1.1',
        'Server-Protocol-Major': '1',
        'Server-Protocol-Minor': '1',
        'Custom-Header': 'blah',
        'Connection': 'close',
    }, 'headers'
    assert resp['body'] == body, 'body'


def test_go_application_request_uri_fragment():
    # A raw "#" starts the fragment.  RequestURI ends before it.
    client.load('variables')

    resp = client.post(
        url='/a?q=1#frag',
        headers={
            'Host': 'localhost',
            'Content-Type': 'text/html',
            'Connection': 'close',
        },
        body='',
    )

    assert resp['status'] == 200, 'status'
    assert resp['headers']['Request-Uri'] == '/a?q=1', 'RequestURI'


def test_go_application_get_variables():
    client.load('get_variables')

    resp = client.get(url='/?var1=val1&var2=&var3')
    assert resp['headers']['X-Var-1'] == 'val1', 'GET variables'
    assert resp['headers']['X-Var-2'] == '', 'GET variables 2'
    assert resp['headers']['X-Var-3'] == '', 'GET variables 3'


def test_go_application_post_variables():
    client.load('post_variables')

    resp = client.post(
        headers={
            'Host': 'localhost',
            'Content-Type': 'application/x-www-form-urlencoded',
            'Connection': 'close',
        },
        body='var1=val1&var2=&var3',
    )

    assert resp['headers']['X-Var-1'] == 'val1', 'POST variables'
    assert resp['headers']['X-Var-2'] == '', 'POST variables 2'
    assert resp['headers']['X-Var-3'] == '', 'POST variables 3'


def test_go_application_404():
    client.load('404')

    resp = client.get()

    assert resp['status'] == 404, '404 status'
    assert re.search(r'<title>404 Not Found</title>', resp['body']), '404 body'


def test_go_application_header_long_name():
    client.load('header_long_name')

    resp = client.get()

    assert resp['status'] == 200, 'status'
    assert resp['body'] == 'body', 'body'
    assert resp['headers']['X-Short'] == '1', 'short name'

    # A name longer than 255 bytes is dropped, not cut to its low byte.
    long_names = [h for h in resp['headers'] if h.lower().startswith('x-a')]
    assert long_names == [], 'long name'


def test_go_keepalive_body():
    client.load('mirror')

    assert client.get()['status'] == 200, 'init'

    body = '0123456789' * 500
    (resp, sock) = client.post(
        headers={
            'Host': 'localhost',
            'Connection': 'keep-alive',
        },
        start=True,
        body=body,
        read_timeout=1,
    )

    assert resp['body'] == body, 'keep-alive 1'

    body = '0123456789'
    resp = client.post(sock=sock, body=body)
    assert resp['body'] == body, 'keep-alive 2'


def test_go_application_cookies():
    client.load('cookies')

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Cookie': 'var1=val1; var2=val2',
            'Connection': 'close',
        }
    )

    assert resp['headers']['X-Cookie-1'] == 'val1', 'cookie 1'
    assert resp['headers']['X-Cookie-2'] == 'val2', 'cookie 2'


def test_go_application_command_line_arguments_type():
    client.load('command_line_arguments')

    assert 'error' in client.conf(
        "a b c", 'applications/command_line_arguments/arguments'
    ), 'arguments type'


def test_go_application_command_line_arguments_0():
    client.load('command_line_arguments')

    assert client.get()['headers']['X-Arg-0'] == client.conf_get(
        'applications/command_line_arguments/executable'
    ), 'argument 0'


def test_go_application_command_line_arguments():
    client.load('command_line_arguments')

    arg1 = '--cc=gcc-7.2.0'
    arg2 = "--cc-opt='-O0 -DNXT_DEBUG_MEMORY=1 -fsanitize=address'"
    arg3 = '--debug'

    assert 'success' in client.conf(
        f'["{arg1}", "{arg2}", "{arg3}"]',
        'applications/command_line_arguments/arguments',
    )

    assert client.get()['body'] == f'{arg1},{arg2},{arg3}', 'arguments'


def test_go_application_port_fd_churn():
    # Regression for the libunit port-fd double-close race in the Go module.
    #
    # getUnixConn() used to os.NewFile(fd)+FileConn(fd) and then Close() the
    # ORIGINAL descriptor while nxt_go_add_port() left libunit's copy of that
    # fd number live in the port struct until just after add_port() returned.
    # A concurrent port destruction then called nxt_unit_close() on a number Go
    # had already closed, emitting "close(N) failed: Bad file descriptor" (or,
    # worse, closing a reused live fd).  Now Go dups the fd for its own use and
    # libunit stays the sole owner/closer of port->in_fd/out_fd.
    #
    # Churn port creation (add_port callback) and destruction by scaling the
    # app process count up and down under load.  The teardown check_alerts()
    # fails on any "close(...) failed" alert, and _check_fds() (run with
    # --fds-threshold=0 in CI) guards against descriptor leaks.
    client.load('empty')

    processes = 'applications/empty/processes'

    for _ in range(20):
        assert 'success' in client.conf('4', processes), 'scale up'
        assert client.get()['status'] == 200, 'get after scale up'

        assert 'success' in client.conf('1', processes), 'scale down'
        assert client.get()['status'] == 200, 'get after scale down'


def test_go_application_add_port_callback_churn():
    # Stress the libunit add_port callback window (paired with the C-side fix
    # that holds an extra port reference across lib->callbacks.add_port so a
    # concurrent nxt_unit_port_release()->destroy cannot close the port fds
    # while the callback is inspecting them).
    #
    # Churn port creation (add_port callback) and destruction by scaling the
    # process count while POSTing bodies -- request bodies carry spool-file
    # descriptors on the shared port, maximizing fd-carrying traffic that
    # overlaps the callback window.  Teardown check_alerts() fails on a
    # double-close alert and _check_fds() (--fds-threshold=0) guards leaks.
    #
    # Note: nxt_unit_add_port() and its refcount helpers are static to
    # libunit, so the C unit-test harness (src/test/nxt_tests.c) cannot call
    # them directly; this integration test exercises the callback path via the
    # Go module (the only add_port-registering module buildable in this env).
    client.load('mirror')

    body = '0123456789' * 500
    processes = 'applications/mirror/processes'

    for _ in range(20):
        assert 'success' in client.conf('4', processes), 'scale up'
        assert client.post(body=body)['body'] == body, 'mirror after scale up'

        assert 'success' in client.conf('1', processes), 'scale down'
        assert (
            client.post(body=body)['body'] == body
        ), 'mirror after scale down'


def test_go_application_command_line_arguments_change():
    client.load('command_line_arguments')

    args_path = 'applications/command_line_arguments/arguments'

    assert 'success' in client.conf('["0", "a", "$", ""]', args_path)

    assert client.get()['body'] == '0,a,$,', 'arguments'

    assert 'success' in client.conf('["-1", "b", "%"]', args_path)

    assert client.get()['body'] == '-1,b,%', 'arguments change'

    assert 'success' in client.conf('[]', args_path)

    assert client.get()['headers']['Content-Length'] == '0', 'arguments empty'


def unit_threads(main_pid):
    """The threads of the main process of unitd and of its children."""

    pids = [main_pid]

    for pid in pids:
        for tid in os.listdir(f'/proc/{pid}/task'):
            yield int(tid)

            with open(
                f'/proc/{pid}/task/{tid}/children', encoding='utf-8'
            ) as f:
                pids.extend(int(child) for child in f.read().split())


@pytest.fixture()
def one_cpu(unit_pid):
    """Run unitd, and the applications that it starts, on one CPU."""

    if not hasattr(os, 'sched_setaffinity') or not os.path.exists(
        f'/proc/self/task/{os.getpid()}/children'
    ):
        pytest.skip('requires CPU affinity and the list of children')

    cpus = os.sched_getaffinity(unit_pid)

    for tid in unit_threads(unit_pid):
        os.sched_setaffinity(tid, {min(cpus)})

    yield

    for tid in unit_threads(unit_pid):
        os.sched_setaffinity(tid, cpus)


def test_go_application_large_response(one_cpu):
    """A response larger than the shared memory limit waits for the router to
    free the memory.  The router can answer before the wait starts, most often
    when both share a CPU.  That wake-up must not be lost: the response would
    hang."""

    client.load('large_response')

    assert 'success' in client.conf(
        {"shm": 10485760}, 'applications/large_response/limits'
    )

    size = 32 * 1024 * 1024

    for _ in range(100):
        received = 0

        with socket.create_connection(
            ('127.0.0.1', port_map.port(8080)), timeout=10
        ) as sock:
            sock.sendall(
                b'GET / HTTP/1.1\r\nHost: localhost\r\n'
                b'Connection: close\r\n\r\n'
            )

            while data := sock.recv(1024 * 1024):
                received += len(data)

        assert received > size, 'the whole response'


def test_go_application_body_after_headers_ack():
    """A request whose body comes after the headers is never lost.

    The router sends a body that does not fit in its buffer only after the
    application has acknowledged the headers.  A Go application reads the
    headers and the body in two threads.  The body could be read before the
    request was in the table of waiting requests.  It was dropped then, and
    the request got no answer.  This was about 7 of 10000 requests, so the
    test sends many.
    """
    client.load('mirror')

    body = b'x' * 20000
    req = (
        b'POST / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n'
        b'Content-Length: %d\r\n\r\n' % len(body)
    ) + body

    answered = []

    def post_many():
        for _ in range(1500):
            try:
                with socket.create_connection(
                    ('127.0.0.1', port_map.port(8080)), timeout=5
                ) as sock:
                    sock.sendall(req)

                    if sock.recv(64).startswith(b'HTTP/1.1 200'):
                        answered.append(1)

            except OSError:
                continue

    threads = [threading.Thread(target=post_many) for _ in range(8)]

    for t in threads:
        t.start()

    for t in threads:
        t.join()

    assert len(answered) == 12000, f'{12000 - len(answered)} without an answer'


def test_go_application_limits_requests():
    """A process that reaches "requests" exits, and another one takes over.

    The goroutine that ended the last request stopped the context, but the
    main one waited for a message for ever.  The process stayed, and with one
    process the application answered nothing more.  How soon that happened
    depended on which goroutine took the request."""

    client.load('empty', processes=1)

    assert 'success' in client.conf(
        {'requests': 3}, 'applications/empty/limits'
    )

    for i in range(60):
        with socket.create_connection(
            ('127.0.0.1', port_map.port(8080)), timeout=10
        ) as sock:
            sock.sendall(
                b'GET / HTTP/1.1\r\nHost: localhost\r\n'
                b'Connection: close\r\n\r\n'
            )

            try:
                resp = sock.recv(1024)

            except socket.timeout:
                pytest.fail(f'no answer to request {i + 1}')

        # Not only 200: the router can lose the last response of a process
        # that exits, in each language, and then answers 500 or 503.
        assert resp.startswith(b'HTTP/1.1 '), resp
