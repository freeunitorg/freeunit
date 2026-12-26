import time

from unit.applications.lang.python import ApplicationPython
from unit.option import option
from unit.status import Status

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()


def check_connections(accepted, active, idle, closed, timeout=50):
    # The client sees EOF at the shutdown(2) in nxt_conn_shutdown_handler().
    # The router counts the close later, in nxt_conn_close_handler()
    # (src/nxt_conn_close.c), and /status reads the counters without
    # waiting for it.  Poll for a bounded time, then compare the last
    # reading, so that a wrong count still fails with its values.
    expected = {
        'accepted': accepted,
        'active': active,
        'idle': idle,
        'closed': closed,
    }

    for _ in range(timeout):
        conns = Status.get('/connections')

        if conns == expected:
            break

        time.sleep(0.1)

    assert conns == expected


def wait_for_requests(total, timeout=50):
    # The router counts a request when it starts it, after the first read.
    for _ in range(timeout):
        requests = Status.get('/requests/total')

        if requests == total:
            break

        time.sleep(0.1)

    return requests


def app_default(name="empty", module="wsgi"):
    name_dir = f'{option.test_dir}/python/{name}'
    return {
        "type": client.get_application_type(),
        "processes": {"spare": 0},
        "path": name_dir,
        "working_directory": name_dir,
        "module": module,
    }


def test_status():
    assert 'error' in client.conf_delete('/status'), 'DELETE method'


def test_status_requests(skip_alert):
    skip_alert(r'Python failed to import module "blah"')

    assert 'success' in client.conf(
        {
            "listeners": {
                "*:8080": {"pass": "routes"},
                "*:8081": {"pass": "applications/empty"},
                "*:8082": {"pass": "applications/blah"},
            },
            "routes": [{"action": {"return": 200}}],
            "applications": {
                "empty": app_default(),
                "blah": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "module": "blah",
                },
            },
        },
    )

    Status.init()

    assert client.get()['status'] == 200
    assert Status.get('/requests/total') == 1, '2xx'

    assert client.get(port=8081)['status'] == 200
    assert Status.get('/requests/total') == 2, '2xx app'

    assert (
        client.get(headers={'Host': '/', 'Connection': 'close'})['status']
        == 400
    )
    assert Status.get('/requests/total') == 3, '4xx'

    assert client.get(port=8082)['status'] == 503
    assert Status.get('/requests/total') == 4, '5xx'

    client.http(
        b"""GET / HTTP/1.1
Host: localhost

GET / HTTP/1.1
Host: localhost
Connection: close

""",
        raw=True,
    )
    assert Status.get('/requests/total') == 6, 'pipeline'

    sock = client.get(port=8081, no_recv=True)

    assert wait_for_requests(7) == 7, 'no receive'

    sock.close()


def test_status_connections():
    assert 'success' in client.conf(
        {
            "listeners": {
                "*:8080": {"pass": "routes"},
                "*:8081": {"pass": "applications/delayed"},
            },
            "routes": [{"action": {"return": 200}}],
            "applications": {
                "delayed": app_default("delayed"),
            },
        },
    )

    Status.init()

    # accepted, closed

    assert client.get()['status'] == 200
    check_connections(1, 0, 0, 1)

    # idle

    (_, sock) = client.get(
        headers={'Host': 'localhost', 'Connection': 'keep-alive'},
        start=True,
        framed=True,
    )

    check_connections(2, 0, 1, 1)

    client.get(sock=sock)
    check_connections(2, 0, 0, 2)

    # active

    sock = client.get(
        headers={
            'Host': 'localhost',
            'X-Delay': '2',
            'Connection': 'close',
        },
        port=8081,
        no_recv=True,
    )
    check_connections(3, 1, 0, 2)

    client.get(sock=sock)
    check_connections(3, 0, 0, 3)


def test_status_connections_keepalive_cycle():
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [{"action": {"return": 200}}],
        },
    )

    Status.init()

    # each keep-alive request cycles the connection idle -> active -> idle;
    # the engine tracking queues and counters must stay balanced throughout

    (resp, sock) = client.get(
        headers={'Host': 'localhost', 'Connection': 'keep-alive'},
        start=True,
        framed=True,
    )

    assert resp['status'] == 200
    check_connections(1, 0, 1, 0)

    for _ in range(3):
        (resp, sock) = client.get(
            headers={'Host': 'localhost', 'Connection': 'keep-alive'},
            start=True,
            framed=True,
            sock=sock,
        )

        assert resp['status'] == 200
        check_connections(1, 0, 1, 0)

    # closing the connection unlinks it from the idle queue exactly once

    client.get(sock=sock)
    check_connections(1, 0, 0, 1)


def test_status_listen_threads_decrease():
    # The totals of the threads that end must stay in the status.
    assert 'success' in client.conf(
        {
            "settings": {"listen_threads": 4},
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [{"action": {"return": 200}}],
        },
    )

    Status.init()

    # Connections that are open together spread over the threads.
    for _ in range(5):
        socks = [client.get(no_recv=True) for _ in range(40)]

        for sock in socks:
            assert b'200 OK' in client.recvall(sock), 'response'
            sock.close()

    check_connections(200, 0, 0, 200)

    assert 'success' in client.conf('1', '/config/settings/listen_threads')

    # The threads end after the answer: the totals must hold all the time.
    for _ in range(10):
        assert Status.get('/requests/total') == 200, 'requests'
        assert Status.get('/connections/accepted') == 200, 'accepted'
        time.sleep(0.1)

    check_connections(200, 0, 0, 200)


def test_status_applications():
    def check_applications(expert):
        apps = sorted(client.conf_get('/status/applications'))
        assert apps == sorted(expert)

    def check_application(name, running, starting, idle, active, timeout=50):
        # A request that was only sent reaches the counters later.  Poll as
        # check_connections() does.
        expected = {
            'processes': {
                'running': running,
                'starting': starting,
                'unaccounted': 0,
                'idle': idle,
                'detached': 0,
            },
            'requests': {'active': active},
        }

        for _ in range(timeout):
            app = Status.get(f'/applications/{name}')

            if app == expected:
                break

            time.sleep(0.1)

        assert app == expected

    client.load('delayed')
    Status.init()

    check_applications(['delayed'])
    check_application('delayed', 0, 0, 0, 0)

    # idle

    assert client.get()['status'] == 200
    check_application('delayed', 1, 0, 1, 0)

    assert 'success' in client.conf('4', 'applications/delayed/processes')
    check_application('delayed', 4, 0, 4, 0)

    # active

    sock = client.get(
        headers={
            'Host': 'localhost',
            'X-Delay': '2',
            'Connection': 'close',
        },
        no_recv=True,
    )
    check_application('delayed', 4, 0, 3, 1)
    sock.close()

    # starting

    assert 'success' in client.conf(
        {
            "listeners": {
                "*:8080": {"pass": "applications/restart"},
                "*:8081": {"pass": "applications/delayed"},
            },
            "routes": [],
            "applications": {
                "restart": app_default("restart", "longstart"),
                "delayed": app_default("delayed"),
            },
        },
    )
    Status.init()

    check_applications(['delayed', 'restart'])
    check_application('restart', 0, 0, 0, 0)
    check_application('delayed', 0, 0, 0, 0)

    sock = client.get(no_recv=True)

    check_application('restart', 0, 1, 0, 1)
    check_application('delayed', 0, 0, 0, 0)

    sock.close()


def test_status_proxy():
    assert 'success' in client.conf(
        {
            "listeners": {
                "*:8080": {"pass": "routes"},
                "*:8081": {"pass": "applications/empty"},
            },
            "routes": [
                {
                    "match": {"uri": "/"},
                    "action": {"proxy": "http://127.0.0.1:8081"},
                }
            ],
            "applications": {
                "empty": app_default(),
            },
        },
    )

    Status.init()

    assert client.get()['status'] == 200
    check_connections(2, 0, 0, 2)
    assert Status.get('/requests/total') == 2, 'proxy'


def test_status_applications_many():
    # A report of more than 16 KB comes to the controller in parts.  The
    # names of the applications are at its end.
    names = [f'{i:03}' + 'x' * 200 for i in range(120)]

    assert 'success' in client.conf(
        {
            "listeners": {},
            "applications": {name: app_default() for name in names},
        }
    )

    assert sorted(Status.control.conf_get('/status/applications')) == names
