import re

from unit.applications.lang.php import ApplicationPHP
from unit.option import option

prerequisites = {'modules': {'php': 'any'}}

client = ApplicationPHP()

NEEDS_SCRIPT = 'The "worker" option requires the "script" option.'


def root():
    return f'{option.test_dir}/php/mirror'


def conf(app):
    return client.conf({"listeners": {}, "applications": {"w": app}})


def php(**members):
    app = {
        "type": client.get_application_type(),
        "processes": {"spare": 0},
    }
    app.update(members)

    return app


def test_php_worker_conf_accepted():
    assert 'success' in conf(
        php(root=root(), script='index.php', worker=True)
    ), 'application'

    assert 'success' in conf(
        php(targets={"a": {"root": root(), "script": "index.php",
                           "worker": True}})
    ), 'target'

    assert 'success' in conf(php(root=root(), worker=False)), 'false'

    assert 'success' in conf(
        php(targets={
            "a": {"root": root(), "script": "index.php", "worker": True},
            "b": {"root": root()},
        })
    ), 'a classic target next to the worker target'

    resp = conf({
        "type": "external",
        "processes": {"spare": 0},
        "executable": "/bin/true",
        "worker": True,
    })
    assert resp['detail'] == 'Unknown parameter "worker".', 'other type'


def test_php_worker_conf_needs_script():
    resp = conf(php(root=root(), worker=True))
    assert resp['detail'] == NEEDS_SCRIPT, 'application'
    assert resp['location']['path'] == '/applications/w/worker'

    resp = conf(php(targets={"a": {"root": root(), "worker": True}}))
    assert resp['detail'] == NEEDS_SCRIPT, 'target'
    assert resp['location']['path'] == '/applications/w/targets/a/worker'


def test_php_worker_conf_one_worker_target():
    target = {"root": root(), "script": "index.php", "worker": True}

    resp = conf(php(targets={"a": dict(target), "b": dict(target)}))

    assert resp['detail'] == (
        'The "targets" object must not have more than one target with '
        'the "worker" option.'
    )
    assert re.fullmatch(
        r'/applications/w/targets/(a|b)/worker', resp['location']['path']
    )


def test_php_worker_conf_targets_exclusive():
    resp = conf(
        php(worker=True,
            targets={"a": {"root": root(), "script": "index.php"}})
    )

    assert resp['detail'] == (
        'The "worker" option is mutually exclusive with the "targets" '
        'object.'
    )
    assert resp['location']['path'] == '/applications/w/worker'


def test_php_worker_conf_boolean():
    for value in ['yes', 1]:
        resp = conf(php(root=root(), script='index.php', worker=value))

        assert resp['detail'].startswith(
            'The "worker" value must be a boolean'
        ), value
