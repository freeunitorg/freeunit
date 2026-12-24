import pytest

from unit.applications.proto import ApplicationProto
from unit.option import option

prerequisites = {'modules': {'njs': 'any'}}

client = ApplicationProto()


@pytest.mark.parametrize('templates', [1, 2])
def test_njs_module_exception(templates, skip_alert):
    """A js_module whose top-level code throws gives the status 500."""

    skip_alert(r'js exception')

    module = "throw new Error('top'); export default {f() {return '1'}}"
    assert 'success' in client.conf(module, '/js_modules/bad')

    conf = {
        "settings": {"js_module": "bad"},
        "listeners": {
            "*:8080": {"pass": "routes/main"},
            "*:8081": {"pass": "routes/ok"},
        },
        "routes": {
            "main": [{"action": {"return": 302, "location": "`/${bad.f()}`"}}],
            "ok": [{"action": {"return": 204}}],
        },
    }

    if templates == 2:
        conf['access_log'] = {
            "path": f'{option.temp_dir}/access.log',
            "format": "`${uri}`",
        }

    assert 'success' in client.conf(conf)

    for _ in range(3):
        assert client.get()['status'] == 500

    assert client.get(port=8081)['status'] == 204
