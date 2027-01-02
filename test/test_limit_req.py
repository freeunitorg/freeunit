import socket
import time

import pytest

from unit.applications.proto import ApplicationProto
from unit import port as port_map

client = ApplicationProto()

# A zone survives a reconfiguration by name, and an old configuration can
# still hold it when the next test starts: every test names its own.
ZONE = 'z'


@pytest.fixture(autouse=True)
def zone_name(request):
    global ZONE

    ZONE = request.node.name

# "client_ip" lets one test act as several clients: the limit key is the
# address the listener takes from X-Forwarded-For, when it trusts the peer.
CLIENT_IP = {'header': 'X-Forwarded-For', 'source': '127.0.0.1'}

PARTIAL_POST = (
    b'POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 100\r\n\r\n'
)


def limit(zone=None, rate=1, burst=None, stage=None, key=None, dry_run=None):
    lr = {'zone': ZONE if zone is None else zone, 'rate': rate}

    if burst is not None:
        lr['burst'] = burst

    if stage is not None:
        lr['stage'] = stage

    if key is not None:
        lr['key'] = key

    if dry_run is not None:
        lr['dry_run'] = dry_run

    return lr


def limited(**kwargs):
    return [{'action': {'limit_req': limit(**kwargs), 'return': 200}}]


def config(routes, listener=None, settings=None):
    if listener is None:
        listener = {'pass': 'routes'}

    conf = {
        'listeners': {'*:8080': listener},
        'routes': routes,
        'applications': {},
    }

    if settings is not None:
        conf['settings'] = settings

    return conf


def load(routes, listener=None, settings=None):
    assert 'success' in client.conf(
        config(routes, listener, settings)
    ), 'limit_req configure'


def get_as(addr):
    return client.get(
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'X-Forwarded-For': addr,
        }
    )['status']


def counters(name=None):
    return client.conf_get('/status')['limit_req'][ZONE if name is None else name]


def quick(run, rate, setup=None, attempts=5):
    """
    Returns (attempt, run(attempt)) for the first attempt that takes less
    than 0.9 / rate seconds.  In that time no token comes into a bucket
    that is full at the first request, so the statuses are exact.  Every
    attempt must start with full buckets: setup() or run() takes a new
    zone or a new client address from the attempt number.  A slow attempt
    says nothing about the limiter, so it is done again; the test fails
    when all the attempts are slow.
    """
    window = 0.9 / rate

    for attempt in range(attempts):
        if setup is not None:
            setup(attempt)

        start = time.monotonic()
        result = run(attempt)

        if time.monotonic() - start < window:
            return attempt, result

    pytest.fail(f'all {attempts} attempts took {window} s or more')


def zone(attempt, name=None):
    return f'{ZONE if name is None else name}-{attempt}'


def statuses(n, **kwargs):
    return [client.get(**kwargs)['status'] for _ in range(n)]


def test_limit_req_invalid():
    def check(conf, detail=None):
        resp = client.conf(conf)

        assert 'error' in resp, conf

        if detail is not None:
            assert resp['detail'] == detail, conf

    def action(lr):
        return [{'action': {'limit_req': lr, 'return': 200}}]

    check(config(action('z')))
    check(config(action({})))
    check(config(action({'zone': 'z', 'rate': '1'})))
    check(config(action({'zone': 'z', 'rate': 1.5})))
    check(config(action({'zone': 'z', 'rate': 1, 'foo': 1})))
    check(config(action({'zone': 1, 'rate': 1})))

    # "burst" without "rate"
    check(
        config(action({'zone': 'z', 'burst': 2})),
        'Required parameter "rate" is missing.',
    )

    check(
        config(action({'zone': 'z', 'rate': 0})),
        'The "rate" number must be equal to or greater than 1.',
    )
    check(
        config(action({'zone': 'z', 'rate': 1000001})),
        'The "rate" number must not exceed 1000000.',
    )
    check(
        config(action({'zone': 'z', 'rate': 1, 'burst': 0})),
        'The "burst" number must be equal to or greater than 1.',
    )
    check(
        config(action({'zone': 'z', 'rate': 1, 'burst': 65536})),
        'The "burst" number must not exceed 65535.',
    )
    check(
        config(action({'zone': ':10', 'rate': 1})),
        'The "zone" value ":10" must be "name" or "name:keys".',
    )
    check(
        config(action({'zone': 'z:0', 'rate': 1})),
        'The "zone" size in "z:0" must be an integer from 1 to 1048576.',
    )
    check(
        config(action({'zone': 'z:10k', 'rate': 1})),
        'The "zone" size in "z:10k" must be an integer from 1 to 1048576.',
    )
    check(
        config(action({'zone': 'z', 'rate': 1, 'stage': 'later'})),
        'The "stage" value must be "headers" or "body".',
    )
    check(config(action({'zone': 'z', 'rate': 1, 'key': 1})))
    check(config(action({'zone': 'z', 'rate': 1, 'key': '$no_such_var'})))
    check(
        config(action({'zone': 'z', 'rate': 1, 'key': ''})),
        'The "key" value must not be empty.',
    )
    check(config(action({'zone': 'z', 'rate': 1, 'dry_run': 1})))

    # one zone, one set of parameters
    detail = (
        f'The "limit_req" zone "{ZONE}" is used with another size, "key", '
        '"rate", "burst" or "dry_run" elsewhere.'
    )
    check(
        config(
            [
                {'match': {'uri': '/a'}, 'action': {'limit_req': limit(rate=1), 'return': 200}},
                {'match': {'uri': '/b'}, 'action': {'limit_req': limit(rate=2), 'return': 200}},
            ]
        ),
        detail,
    )
    check(
        config(
            {
                'a': [{'action': {'limit_req': limit(zone=f'{ZONE}:10'), 'return': 200}}],
                'b': [{'action': {'limit_req': limit(zone=f'{ZONE}:20'), 'return': 200}}],
            },
            {'pass': 'routes/a'},
        ),
        detail,
    )
    check(
        config(
            {
                'a': [{'action': {'limit_req': limit(burst=1), 'return': 200}}],
                'b': [{'action': {'limit_req': limit(burst=2), 'return': 200}}],
            },
            {'pass': 'routes/a'},
        ),
        detail,
    )

    for a, b in (
        ({'key': '$host'}, {}),
        ({'key': '$host'}, {'key': '$method'}),
        ({'dry_run': True}, {}),
    ):
        check(
            config(
                {
                    'a': [{'action': {'limit_req': limit(**a), 'return': 200}}],
                    'b': [{'action': {'limit_req': limit(**b), 'return': 200}}],
                },
                {'pass': 'routes/a'},
            ),
            detail,
        )

    # "dry_run": false is the default.
    load(
        {
            'a': [{'action': {'limit_req': limit(), 'return': 200}}],
            'b': [
                {'action': {'limit_req': limit(dry_run=False), 'return': 200}}
            ],
        },
        {'pass': 'routes/a'},
    )


def test_limit_req_under_rate():
    load(limited(rate=100))

    for _ in range(5):
        assert client.get()['status'] == 200
        time.sleep(0.02)

    c = counters()
    assert c['passed'] == 5
    assert c['rejected'] == 0
    assert c['keys'] == 1


def test_limit_req_burst():
    def setup(attempt):
        load(limited(zone=zone(attempt), burst=3))

    def run(attempt):
        return [client.get() for _ in range(4)]

    attempt, resps = quick(run, 1, setup)

    assert [resp['status'] for resp in resps] == [200, 200, 200, 429]
    assert resps[3]['headers']['Retry-After'] == '1'
    assert 'Error 429' in resps[3]['body']

    c = counters(zone(attempt))
    assert c['passed'] == 3
    assert c['rejected'] == 1


def test_limit_req_retry_after():
    # One per second, 10 at once: one request fits again after one
    # second, not after the 10 seconds that fill the bucket, so
    # "Retry-After" is 1.  With 1 per 2 seconds not expressible, the
    # estimate cannot be tested above 1 here; the C test checks it.
    def setup(attempt):
        load(limited(zone=zone(attempt), burst=10))

    def run(attempt):
        return statuses(10), client.get()

    _, (passed, resp) = quick(run, 1, setup)

    assert passed == [200] * 10
    assert resp['status'] == 429
    assert resp['headers']['Retry-After'] == '1'


def test_limit_req_refill():
    def setup(attempt):
        load(limited(zone=zone(attempt), rate=2))

    assert quick(lambda attempt: statuses(2), 2, setup)[1] == [200, 429]

    # 0.6 s brings in at least one token: the bucket of one is full again.
    def wait(attempt):
        time.sleep(0.6)

    assert quick(lambda attempt: statuses(2), 2, wait)[1] == [200, 429]


def test_limit_req_per_client():
    load(limited(), {'pass': 'routes', 'client_ip': CLIENT_IP})

    def run(attempt):
        a = f'10.{attempt}.0.1'
        b = f'10.{attempt}.0.2'

        return [get_as(a), get_as(a), get_as(b), get_as(a)]

    v4, result = quick(run, 1)
    assert result == [200, 429, 200, 429]

    # IPv6 clients are keyed by their /64
    def run6(attempt):
        return [
            get_as(f'2001:db8:{attempt}::1'),
            get_as(f'2001:db8:{attempt}::2'),
            get_as(f'2001:db8:{attempt}:1::1'),
        ]

    v6, result = quick(run6, 1)
    assert result == [200, 429, 200]

    # Two keys for each attempt of each family.
    assert counters()['keys'] == 2 * (v4 + 1) + 2 * (v6 + 1)


def test_limit_req_untrusted_xff():
    # Without "client_ip" the header is not looked at: one peer, one key.
    def setup(attempt):
        load(limited(zone=zone(attempt)))

    def run(attempt):
        return [get_as('10.0.0.1'), get_as('10.0.0.2'), client.get()['status']]

    attempt, result = quick(run, 1, setup)
    assert result == [200, 429, 429]
    assert counters(zone(attempt))['keys'] == 1

    # With "client_ip" from a source that is not the peer: the same.
    def setup2(attempt):
        load(
            limited(zone=zone(attempt, f'{ZONE}-2')),
            {
                'pass': 'routes',
                'client_ip': {
                    'header': 'X-Forwarded-For',
                    'source': '10.0.0.0/8',
                },
            },
        )

    def run2(attempt):
        return [get_as('10.0.0.1'), get_as('10.0.0.2')]

    attempt, result = quick(run2, 1, setup2)
    assert result == [200, 429]
    assert counters(zone(attempt, f'{ZONE}-2'))['keys'] == 1


def partial_post():
    # The body never arrives.  A 429 comes at once; a request that passed
    # waits for its body, and nothing comes.
    sock = client.http(PARTIAL_POST, raw=True, no_recv=True)
    resp = client.recvall(sock, read_timeout=5).decode()
    sock.close()

    return client._resp_to_dict(resp)


def test_limit_req_headers_stage_post():
    def setup(attempt):
        load(limited(zone=zone(attempt), stage='headers'))

    def run(attempt):
        return client.get()['status'], partial_post()

    _, (first, resp) = quick(run, 1, setup)

    # The 429 arrives, and the connection is closed instead of waiting for
    # the 100 bytes.
    assert first == 200
    assert resp['status'] == 429
    assert resp['headers']['Retry-After'] == '1'
    assert resp['headers']['Connection'] == 'close'

    # The default stage is "headers".
    def setup2(attempt):
        load(limited(zone=zone(attempt, f'{ZONE}-2')))

    _, (first, resp) = quick(run, 1, setup2)
    assert first == 200
    assert resp['status'] == 429


def test_limit_req_body_stage_post():
    def setup(attempt):
        load(limited(zone=zone(attempt), stage='body'))

    def run(attempt):
        first = client.post(body='x' * 10)['status']

        # The body was read: nothing is left on the connection, it stays
        # open.
        resp = client.post(body='x' * 10, connection_close=False, framed=True)

        return first, resp

    _, (first, resp) = quick(run, 1, setup)
    assert first == 200
    assert resp['status'] == 429
    assert 'Connection' not in resp['headers']

    # The body is read first: a request without one waits, whatever the
    # state of the bucket.
    sock = client.http(PARTIAL_POST, raw=True, no_recv=True)

    assert client.recvall(sock, read_timeout=1) == b''

    sock.close()


def test_limit_req_keepalive():
    def setup(attempt):
        load(limited(zone=zone(attempt)))

    def run(attempt):
        # Without a body nothing is left on the connection: it stays open.
        first, sock = client.get(start=True, connection_close=False, framed=True)
        resp = client.get(sock=sock, connection_close=False, framed=True)
        sock.close()

        return first, resp

    _, (first, resp) = quick(run, 1, setup)
    assert first['status'] == 200
    assert resp['status'] == 429
    assert 'Connection' not in resp['headers']


def test_limit_req_reload():
    def run(attempt):
        name = zone(attempt)
        load(limited(zone=name))

        result = statuses(2)
        result.append(counters(name))

        # A new configuration with the same zone name and size: the zone,
        # its bucket and its counters stay.
        load(
            [{'match': {'uri': '/other'}, 'action': {'return': 204}}]
            + limited(zone=name)
        )

        result.append(counters(name))
        result.append(client.get()['status'])
        result.append(counters(name)['rejected'])

        # A new "burst" applies to the bucket as it is: still empty.
        load(limited(zone=name, burst=5))

        result.append(client.get()['status'])
        result.append(counters(name)['rejected'])

        return result

    attempt, result = quick(run, 1)
    name = zone(attempt)

    assert result[0:2] == [200, 429]
    assert result[2]['passed'] == 1
    assert result[2]['rejected'] == 1
    assert result[3] == {
        'keys': 1,
        'keys_max': 4096,
        'passed': 1,
        'rejected': 1,
        'rejected_dry_run': 0,
        'evicted': 0,
        'overflow': 0,
    }
    assert result[4:6] == [429, 2]
    assert result[6:8] == [429, 3]

    # A new size is a new zone: the keys and the counters start again.
    load(limited(zone=f'{name}:8', burst=5))

    assert counters(name) == {
        'keys': 0,
        'keys_max': 8,
        'passed': 0,
        'rejected': 0,
        'rejected_dry_run': 0,
        'evicted': 0,
        'overflow': 0,
    }

    assert client.get()['status'] == 200

    # A zone that no configuration names any more is gone.
    load(limited(zone=f'{ZONE}-other'))

    assert name not in client.conf_get('/status')['limit_req']

    load([{'action': {'return': 200}}])

    assert 'limit_req' not in client.conf_get('/status')


def test_limit_req_shared_zone():
    def setup(attempt):
        name = zone(attempt)

        load(
            [
                {
                    'match': {'uri': '/a'},
                    'action': {'limit_req': limit(zone=name), 'return': 200},
                },
                {
                    'match': {'uri': '/b'},
                    'action': {'limit_req': limit(zone=name), 'return': 200},
                },
            ]
        )

    def run(attempt):
        return [client.get(url='/a')['status'], client.get(url='/b')['status']]

    attempt, result = quick(run, 1, setup)
    assert result == [200, 429]

    c = counters(zone(attempt))
    assert c['passed'] == 1
    assert c['rejected'] == 1


def test_limit_req_pass_chain_counted_once():
    def setup(attempt):
        load(
            {
                'first': [{'action': {'pass': 'routes/second'}}],
                'second': limited(zone=zone(attempt), burst=2),
            },
            {'pass': 'routes/first'},
        )

    attempt, result = quick(lambda attempt: statuses(3), 1, setup)
    assert result == [200, 200, 429]

    c = counters(zone(attempt))
    assert c['passed'] == 2
    assert c['rejected'] == 1

    # Behind a rewrite the headers stage cannot see the limit; the body
    # stage counts the request, once.
    def setup2(attempt):
        load(
            {
                'first': [
                    {'action': {'rewrite': '/second', 'pass': 'routes/second'}}
                ],
                'second': limited(zone=zone(attempt, f'{ZONE}-2'), burst=2),
            },
            {'pass': 'routes/first'},
        )

    assert quick(lambda attempt: statuses(3), 1, setup2)[1] == [200, 200, 429]


def test_limit_req_zone_full():
    # A zone of one key.  While its entry is in use, the new clients share
    # one overflow bucket: a full zone does not give a fresh bucket to
    # each new client.
    def setup(attempt):
        load(
            limited(zone=f'{zone(attempt)}:1'),
            {'pass': 'routes', 'client_ip': CLIENT_IP},
        )

    def run(attempt):
        return [
            get_as('10.0.0.1'),
            get_as('10.0.0.1'),
            get_as('10.0.0.2'),
            get_as('10.0.0.3'),
            get_as('10.0.0.1'),
        ]

    attempt, result = quick(run, 1, setup)
    assert result == [200, 429, 200, 429, 429]

    c = counters(zone(attempt))
    assert c['keys'] == 1
    assert c['keys_max'] == 1
    assert c['evicted'] == 0
    assert c['overflow'] == 2
    assert c['passed'] == 2
    assert c['rejected'] == 3

    # After 1.1 s the bucket of the first client is full again: the entry
    # is idle, and a new client takes it with nothing lost.  Each attempt
    # waits, so the entry of the client before is idle.
    def wait(attempt):
        time.sleep(1.1)

    def run2(attempt):
        return [get_as(f'10.1.0.{attempt}'), get_as(f'10.1.0.{attempt}')]

    again, result = quick(run2, 1, wait)
    assert result == [200, 429]

    c = counters(zone(attempt))
    assert c['keys'] == 1
    assert c['evicted'] == again + 1
    assert c['overflow'] == 2


def test_limit_req_threads():
    # Four router threads, one zone: sixteen connections at once from one
    # client pass "burst" requests between them, not "burst" per thread.
    def setup(attempt):
        load(limited(zone=zone(attempt), burst=4), settings={'listen_threads': 4})

    def run(attempt):
        socks = []

        for _ in range(16):
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.connect(('127.0.0.1', port_map.port(8080)))
            socks.append(sock)

        for sock in socks:
            sock.sendall(
                b'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n'
            )

        result = []

        for sock in socks:
            resp = client.recvall(sock).decode()
            result.append(int(resp.split(' ')[1]))
            sock.close()

        return result

    attempt, result = quick(run, 1, setup)

    assert result.count(200) == 4
    assert result.count(429) == 12

    c = counters(zone(attempt))
    assert c['passed'] == 4
    assert c['rejected'] == 12
    assert c['keys'] == 1


def test_limit_req_route_matched_once(require):
    require({'modules': {'njs': 'any'}})

    # The condition is true when a request evaluates it for the first
    # time, and false after that: the njs state lives as long as the
    # request.  The route handler must take the step that the headers
    # stage matched and whose limit counted the request.  A second match
    # takes the other step.
    first = '`${(globalThis.n = (globalThis.n || 0) + 1) == 1}`'

    routes = [
        {'match': {'if': first}, 'action': {'return': 200}},
        {'action': {'return': 204}},
    ]

    # Without a limit the condition is evaluated once.
    load(routes)
    assert client.get()['status'] == 200

    routes[0]['action']['limit_req'] = limit(burst=10)
    load(routes)

    assert client.get()['status'] == 200
    assert counters()['passed'] == 1


def test_limit_req_route_matched_after_rewrite():
    # The headers stage matches "/a" in "main" and stops at the rewrite.
    # After the rewrite "main" is matched again, with the new URI: the
    # step of "/a" taken again would loop.
    load(
        {
            'main': [
                {
                    'match': {'uri': '/a'},
                    'action': {'rewrite': '/b', 'pass': 'routes/main'},
                },
                {
                    'match': {'uri': '/b'},
                    'action': {'limit_req': limit(burst=10), 'return': 200},
                },
            ],
        },
        {'pass': 'routes/main'},
    )

    assert client.get(url='/a')['status'] == 200
    assert counters()['passed'] == 1


def two_zones(attempt, all_stage=None, login_stage=None, login_zone=None):
    # A zone for all the requests, then a smaller one for one URI.
    all_zone = zone(attempt, f'{ZONE}-all')

    if login_zone is None:
        login_zone = zone(attempt, f'{ZONE}-login')
        login_burst = 2

    else:
        login_zone = all_zone
        login_burst = 10

    load(
        {
            'main': [
                {
                    'action': {
                        'limit_req': limit(
                            zone=all_zone, burst=10, stage=all_stage
                        ),
                        'pass': 'routes/uri',
                    }
                }
            ],
            'uri': [
                {
                    'match': {'uri': '/login'},
                    'action': {
                        'limit_req': limit(
                            zone=login_zone,
                            burst=login_burst,
                            stage=login_stage,
                        ),
                        'return': 200,
                    },
                },
                {'action': {'return': 200}},
            ],
        },
        {'pass': 'routes/main'},
    )


def test_limit_req_every_zone():
    # Every zone on the path of a request counts it.
    def run(attempt):
        return statuses(3, url='/login') + statuses(2)

    attempt, result = quick(run, 1, two_zones)
    assert result == [200, 200, 429, 200, 200]

    # "all" counted the request before "login" refused it.
    c = counters(zone(attempt, f'{ZONE}-all'))
    assert c['passed'] == 5
    assert c['rejected'] == 0

    c = counters(zone(attempt, f'{ZONE}-login'))
    assert c['passed'] == 2
    assert c['rejected'] == 1


def test_limit_req_every_zone_stages():
    # The headers stage comes first, whatever the order on the path: a
    # request that "login" refuses before its body does not get to the
    # body stage of "all".
    def setup(attempt):
        two_zones(attempt, all_stage='body', login_stage='headers')

    def run(attempt):
        return statuses(3, url='/login') + statuses(2)

    attempt, result = quick(run, 1, setup)
    assert result == [200, 200, 429, 200, 200]

    c = counters(zone(attempt, f'{ZONE}-all'))
    assert c['passed'] == 4
    assert c['rejected'] == 0

    c = counters(zone(attempt, f'{ZONE}-login'))
    assert c['passed'] == 2
    assert c['rejected'] == 1


def test_limit_req_every_zone_once():
    # Two limits of one zone on the path count the request once.
    def setup(attempt):
        two_zones(attempt, login_zone='all')

    attempt, result = quick(lambda attempt: statuses(3, url='/login'), 1, setup)
    assert result == [200, 200, 200]

    c = counters(zone(attempt, f'{ZONE}-all'))
    assert c['passed'] == 3
    assert c['rejected'] == 0


def test_limit_req_ipv4_mapped():
    # An IPv4 address mapped into IPv6 is the IPv4 client: it has the key
    # of its IPv4 address, not of the /64 that all the mapped addresses
    # share.
    load(limited(), {'pass': 'routes', 'client_ip': CLIENT_IP})

    def run(attempt):
        return [
            get_as(f'::ffff:10.{attempt}.0.1'),
            get_as(f'::ffff:10.{attempt}.0.2'),
            get_as(f'10.{attempt}.0.1'),
            get_as(f'10.{attempt}.0.2'),
        ]

    attempt, result = quick(run, 1)
    assert result == [200, 200, 429, 429]
    assert counters()['keys'] == 2 * (attempt + 1)


def test_limit_req_rate_above_1000():
    # 1000000 per second is one request per microsecond: with a bucket of
    # one, a token comes in 1 us after a request.  The next request of a
    # connection is later than that, so every one passes.  A clock that
    # moves in steps of milliseconds lets one request pass per step.
    load(limited(rate=1000000))

    resp, sock = client.get(start=True, connection_close=False, framed=True)
    result = [resp['status']]

    for _ in range(49):
        resp, sock = client.get(
            sock=sock, start=True, connection_close=False, framed=True
        )
        result.append(resp['status'])

    sock.close()

    assert result == [200] * 50
    assert counters()['passed'] == 50


def test_limit_req_status_applied():
    # /status shows the zones of the applied configuration only.  A request
    # that waits for its body keeps the configuration before, and with it
    # the zone "old"; the zone is not in /status.
    old = f'{ZONE}-old'
    new = f'{ZONE}-new'

    load(limited(zone=old, rate=100))

    sock = client.http(PARTIAL_POST, raw=True, no_recv=True)

    try:
        # The headers stage counted the request: the router has it.
        for _ in range(50):
            if counters(old)['passed'] == 1:
                break

            time.sleep(0.1)

        assert counters(old)['passed'] == 1

        load(limited(zone=new, rate=100))

        assert list(client.conf_get('/status')['limit_req']) == [new]

    finally:
        sock.close()


def test_limit_req_invalid_fallback():
    # A "limit_req" in a "fallback", also in the "fallback" of a
    # "fallback", is compared with the other ones of its zone, also with
    # one in another "fallback".
    detail = (
        f'The "limit_req" zone "{ZONE}" is used with another size, "key", '
        '"rate", "burst" or "dry_run" elsewhere.'
    )

    def share(fallback):
        return {'share': '/nonexistent', 'fallback': fallback}

    def limited_action(rate):
        return {'limit_req': limit(rate=rate), 'return': 200}

    for first, second in (
        (share(limited_action(2)), limited_action(1)),
        (share(limited_action(2)), share(limited_action(1))),
        (share(share(limited_action(2))), share(limited_action(1))),
    ):
        resp = client.conf(
            config(
                [
                    {'match': {'uri': '/a'}, 'action': first},
                    {'action': second},
                ]
            )
        )

        assert resp.get('detail') == detail, resp


def test_limit_req_invalid_total():
    # The zones of one configuration hold 1048576 keys in all at most, and
    # there are 1024 zones at most: each zone takes its memory when the
    # configuration is applied.
    def routes(zones):
        return [
            {
                'match': {'uri': f'/{i}'},
                'action': {'limit_req': limit(zone=name), 'return': 200},
            }
            for i, name in enumerate(zones)
        ]

    resp = client.conf(config(routes([f'z{i}:400000' for i in range(3)])))
    assert resp.get('detail') == (
        'The "limit_req" zones hold 1200000 keys in total, more than 1048576.'
    ), resp

    resp = client.conf(config(routes([f'z{i}:1' for i in range(1025)])))
    assert resp.get('detail') == (
        'The configuration has 1025 "limit_req" zones, more than 1024.'
    ), resp

    # A zone that two limits name is counted once.
    load(routes([f'{ZONE}:600000', f'{ZONE}:600000']))
    assert counters()['keys_max'] == 600000


def test_limit_req_status_line():
    def setup(attempt):
        load(limited(zone=zone(attempt)))

    def run(attempt):
        return client.get()['status'], client.get(raw_resp=True)

    _, (first, raw) = quick(run, 1, setup)
    assert first == 200
    assert raw.startswith('HTTP/1.1 429 Too Many Requests\r\n'), raw


def test_limit_req_headers_stage_fallback():
    # The headers stage stops at an action that is not a route: a
    # "headers" limit in a "fallback" counts the request after its body,
    # so a request without its body waits instead of getting a 429.
    def setup(attempt):
        load(
            [
                {
                    'action': {
                        'share': '/nonexistent',
                        'fallback': {
                            'limit_req': limit(zone=zone(attempt)),
                            'return': 200,
                        },
                    }
                }
            ]
        )

    def run(attempt):
        first = client.get()['status']

        sock = client.http(PARTIAL_POST, raw=True, no_recv=True)
        data = client.recvall(sock, read_timeout=0.5)
        sock.close()

        return first, data

    attempt, (first, data) = quick(run, 1, setup)
    assert first == 200
    assert data == b''
    assert counters(zone(attempt))['passed'] == 1


def get_service(name, addr='10.0.0.1', **kwargs):
    headers = {
        'Host': 'localhost',
        'Connection': 'close',
        'X-Forwarded-For': addr,
    }

    if name is not None:
        headers['X-Service'] = name

    return client.get(headers=headers, **kwargs)['status']


def test_limit_req_key_header():
    # One bucket for a service, whatever address its requests come from:
    # the limit of a client address does not stop a flood from many pods.
    def setup(attempt):
        load(
            limited(zone=zone(attempt), burst=2, key='$header_x_service'),
            {'pass': 'routes', 'client_ip': CLIENT_IP},
        )

    def run(attempt):
        return [
            get_service('beta', '10.0.0.1'),
            get_service('beta', '10.0.0.2'),
            get_service('beta', '10.0.0.3'),
            get_service('shop', '10.0.0.1'),
        ]

    attempt, result = quick(run, 1, setup)
    assert result == [200, 200, 429, 200]

    c = counters(zone(attempt))
    assert c['keys'] == 2
    assert c['passed'] == 3
    assert c['rejected'] == 1

    # A request without a key is not counted and not limited.
    assert [get_service(None) for _ in range(5)] == [200] * 5
    assert [get_service('') for _ in range(5)] == [200] * 5
    assert counters(zone(attempt)) == c


def test_limit_req_key_long():
    # A key longer than an entry holds: the whole text counts.
    def setup(attempt):
        load(limited(zone=zone(attempt), key='$header_x_service'))

    def run(attempt):
        a = 'x' * 500

        return [get_service(f'{a}1'), get_service(f'{a}2'), get_service(f'{a}1')]

    attempt, result = quick(run, 1, setup)
    assert result == [200, 200, 429]
    assert counters(zone(attempt))['keys'] == 2


def test_limit_req_key_const():
    # A text without a variable: one bucket for all.
    def setup(attempt):
        load(
            limited(zone=zone(attempt), key='all'),
            {'pass': 'routes', 'client_ip': CLIENT_IP},
        )

    def run(attempt):
        return [get_as('10.0.0.1'), get_as('10.0.0.2')]

    attempt, result = quick(run, 1, setup)
    assert result == [200, 429]
    assert counters(zone(attempt))['keys'] == 1


def test_limit_req_key_template():
    # Several variables in one key, at the headers stage: the 429 comes
    # before the body.
    def setup(attempt):
        load(limited(zone=zone(attempt), key='$method $uri'))

    def run(attempt):
        return (
            client.get(url='/a')['status'],
            client.get(url='/b')['status'],
            client.get(url='/a')['status'],
            client.post(url='/', body='x')['status'],
            partial_post()['status'],
        )

    attempt, result = quick(run, 1, setup)
    assert result == (200, 200, 429, 200, 429)
    assert counters(zone(attempt))['keys'] == 3


def test_limit_req_key_njs(require):
    require({'modules': {'njs': 'any'}})

    def setup(attempt):
        load(
            limited(
                zone=zone(attempt),
                key="`${(headers['X-Service'] || 'none').toLowerCase()}`",
            )
        )

    def run(attempt):
        return [get_service('Beta'), get_service('bETA'), get_service(None)]

    _, result = quick(run, 1, setup)
    assert result == [200, 429, 200]


def test_limit_req_key_reload():
    # Another key is another zone: the buckets of the addresses say
    # nothing about the services.
    def run(attempt):
        name = zone(attempt)

        load(limited(zone=name, key='$header_x_service'))
        result = [get_service('beta'), get_service('beta')]

        # The same key: the bucket stays.
        load(limited(zone=name, key='$header_x_service', burst=2))
        result.append(get_service('beta'))
        result.append(counters(name)['rejected'])

        load(limited(zone=name, key='$host$header_x_service'))
        result.append(counters(name)['keys'])
        result.append(get_service('beta'))

        return result

    assert quick(run, 1)[1] == [200, 429, 429, 2, 0, 200]


def test_limit_req_dry_run(wait_for_record):
    def setup(attempt):
        load(limited(zone=zone(attempt), burst=2, dry_run=True))

    def run(attempt):
        result = statuses(4)

        result.append(client.post(body='x' * 100))

        result.append(counters(zone(attempt)))

        # The switch keeps the bucket: the limit works at once.
        load(limited(zone=zone(attempt), burst=2, dry_run=False))
        result.append(client.get()['status'])
        result.append(counters(zone(attempt)))

        return result

    attempt, result = quick(run, 1, setup)

    assert result[0:4] == [200] * 4
    assert result[4]['status'] == 200
    assert 'Retry-After' not in result[4]['headers']
    assert result[5]['passed'] == 2
    assert result[5]['rejected'] == 0
    assert result[5]['rejected_dry_run'] == 3
    assert result[6] == 429
    assert result[7]['rejected'] == 1
    assert result[7]['rejected_dry_run'] == 3

    assert wait_for_record(
        r'limit_req: zone "[^"]+" would reject a request from 127\.0\.0\.1, '
        r'dry run|limit_req dry run: requests above the limit \d+ times'
    )


def test_limit_req_log(wait_for_record):
    # A refusal and a full zone say so in the log.  The value of the key is
    # not there: it can be a secret.  When the tests before this one took
    # the lines of this second, the log has their number instead.
    def setup(attempt):
        load(limited(zone=f'{zone(attempt)}:1', key='$header_x_service'))

    def run(attempt):
        return [
            get_service('secret-a'),
            get_service('secret-a'),
            get_service('secret-b'),
        ]

    attempt, result = quick(run, 1, setup)
    assert result == [200, 429, 200]

    assert wait_for_record(
        r'\[info\].*limit_req: zone "[^"]+" rejected a request from '
        r'127\.0\.0\.1|\[info\].*limit_req rejected requests \d+ times'
    )
    assert wait_for_record(
        r'\[warn\].*limit_req: zone "[^"]+" is full: its 1 keys are in use, '
        r'the new ones share one bucket|'
        r'\[warn\].*limit_req zone is full \d+ times'
    )
    assert not wait_for_record(r'limit_req.*secret-', wait=1)
