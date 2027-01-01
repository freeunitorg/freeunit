"""A unitd configured with --limit-req-module loads "limit_req" from a file.

Each case starts its own unitd with its own modules directory and reads its
log.  The cases with the real module need
build/lib/unit/modules/limit_req.filter.so, from "./configure limit_req".
"""

import os
import re
import signal
import time
from pathlib import Path

import pytest

from unit import port as port_map
from unit.core_module import Unit
from unit.core_module import version
from unit.http import HTTP1
from unit.option import option

NOT_LOADED = 'The limit_req module is not loaded'
MODULE = 'limit_req.filter.so'


@pytest.fixture(scope='module', autouse=True)
def limit_req_module_build():
    if not Path(f'{option.current_dir}/build/sbin/unitd').is_file():
        pytest.skip('could not find unitd')

    if '--limit-req-module' not in version():
        pytest.skip('unitd is not configured with --limit-req-module')


@pytest.fixture()
def unit():
    instance = Unit()

    # Without them such a build has no listeners, or logs its own alerts.
    instance.copy('*.tls.so')
    instance.copy('http2*.proto.so')
    instance.copy_http1()

    yield instance

    instance.remove()


def real_module(unit):
    unit.copy('limit_req*.filter.so', 1)


def plain():
    return {
        'listeners': {f'*:{port_map.port(8081)}': {'pass': 'routes'}},
        'routes': [{'action': {'return': 200}}],
    }


def limited():
    conf = plain()
    conf['routes'][0]['action']['limit_req'] = {'zone': 'z', 'rate': 1}

    return conf


def statuses(n):
    return [HTTP1().get(port=8081)['status'] for _ in range(n)]


def check_limited():
    # Ten requests take less than the nine seconds that would refill them.
    result = statuses(10)

    assert result[0] == 200, result
    assert 429 in result, result


def restart(unit):
    unit.stop()
    Path(unit.log).unlink()
    Path(unit.control).unlink(missing_ok=True)
    unit.start()


def check_without_module(unit, alert):
    """Everything works but "limit_req", which is refused with a reason."""
    unit.start()

    assert 'success' in unit.conf(plain()), 'no limit'
    assert statuses(3) == [200] * 3

    resp = unit.conf(limited())
    assert NOT_LOADED in resp.get('detail', ''), resp

    assert unit.request('get', '/config') == plain(), 'not replaced'
    assert statuses(3) == [200] * 3
    assert 'limit_req' not in unit.request('get', '/status')

    log = unit.text()
    assert len(re.findall(rf'\[alert\].+{alert}', log)) == 1, log
    assert not re.search(r'exited on signal', log), log


def test_limit_req_module_missing(unit):
    check_without_module(
        unit,
        r'no limit_req module: no accessible file matches '
        r'".+/limit_req\*\.filter\.so"',
    )


def test_limit_req_module_not_a_library(unit):
    Path(f'{unit.modules}/{MODULE}').write_text(
        'not a library', encoding='utf-8'
    )

    check_without_module(unit, r'failed to load limit_req module ".+/limit_req')


def test_limit_req_module_wrong_compat(unit):
    unit.cc(
        MODULE,
        '#include <nxt_router.h>\n'
        '#include <nxt_http.h>\n'
        '#include <nxt_http_limit_req.h>\n'
        '#undef NXT_VERNUM\n'
        '#define NXT_VERNUM  1\n'
        'static const uint32_t  compat[] = NXT_HTTP_LIMIT_REQ_LIB_COMPAT;\n'
        'NXT_EXPORT const nxt_http_limit_req_lib_t\n'
        '    nxt_http_limit_req_module =\n'
        '{\n'
        '    .version = NXT_HTTP_LIMIT_REQ_LIB_VERSION,\n'
        '    .compat_length = sizeof(compat),\n'
        '    .compat = compat,\n'
        '};\n',
    )

    check_without_module(
        unit,
        r'it was built for another unitd: release 1, unitd is \d+; '
        r'compatibility item 0 ',
    )


def test_limit_req_module(unit):
    real_module(unit)
    unit.start()

    assert 'success' in unit.conf(limited()), 'configuration'
    check_limited()

    counters = unit.request('get', '/status')['limit_req']['z']
    assert counters['keys'] == 1
    assert counters['passed'] + counters['rejected'] == 10

    log = unit.text()
    assert len(re.findall(r'limit_req module ".+" loaded', log)) == 1, log
    assert not re.search(r'\[alert\]', log), log

    if option.system != 'Linux':
        return

    # Only the router has it.
    loaded = [
        title
        for pid, title in unit.processes().items()
        if '.filter.so' in Path(f'/proc/{pid}/maps').read_text()
    ]
    assert len(loaded) == 1 and 'router' in loaded[0], loaded


def test_limit_req_module_restart(unit):
    """A stored configuration works on without the file, and the log says
    that its requests are not limited."""
    real_module(unit)
    unit.start()

    assert 'success' in unit.conf(limited()), 'configuration'
    check_limited()

    module = Path(f'{unit.modules}/{MODULE}')
    module.rename(f'{unit.dir}/away')
    restart(unit)

    assert unit.request('get', '/config') == limited(), 'kept'
    assert statuses(5) == [200] * 5

    log = unit.text()
    assert (
        len(
            re.findall(
                r'\[alert\].+the limit_req module is not loaded: the requests '
                r'of the zone "z" are not limited',
                log,
            )
        )
        == 1
    ), log
    assert not re.search(r'previous configuration', log), log

    # A change must drop the limit, or the module must come back.
    resp = unit.request('put', '/config/settings', '{}')
    assert NOT_LOADED in resp.get('detail', ''), resp
    assert 'success' in unit.conf(plain()), 'without the limit'

    Path(f'{unit.dir}/away').rename(module)
    restart(unit)

    assert 'success' in unit.conf(limited()), 'the module is back'
    check_limited()


def test_limit_req_module_router_restart(unit):
    """The controller learns the state from each new router."""
    if option.system != 'Linux':
        pytest.skip('requires /proc')

    def kill_router():
        old = [p for p, t in unit.processes().items() if 'router' in t]
        assert len(old) == 1, 'one router'

        started = unit.text().count('router started')
        os.kill(old[0], signal.SIGKILL)

        for _ in range(100):
            if unit.text().count('router started') > started:
                break

            time.sleep(0.1)

    unit.start()
    assert NOT_LOADED in unit.conf(limited()).get('detail', '')

    real_module(unit)
    kill_router()

    assert 'success' in unit.conf(limited()), 'accepted with the module'
    check_limited()

    Path(f'{unit.modules}/{MODULE}').unlink()
    kill_router()

    assert unit.request('get', '/config') == limited(), 'kept'
    assert NOT_LOADED in unit.conf(limited()).get('detail', '')
    assert statuses(5) == [200] * 5
