"""Validation of the java "classpath" and "options" array elements.

nxt_conf_vldt_java_classpath() and nxt_conf_vldt_java_option() check each
element of the two arrays.  An element must be a string, and it must not
hold a NUL byte, because the JVM takes it as a C string.  The error names
the array, and location.path points at the element itself.

The PHP option checks (nxt_conf_vldt_php_option) are not here: a "php"
application is validated against the loaded modules first, and a build
without the PHP module refuses the type before any PHP member is checked.
"""

import pytest

from unit.control import Control
from unit.option import option

prerequisites = {'modules': {'java': 'all'}}

client = Control()


def _java(**extra):
    app = {
        "type": "java",
        "processes": {"spare": 0},
        "webapp": f'{option.temp_dir}/java',
    }
    app.update(extra)

    return {"applications": {"j": app}}


def _put(**extra):
    return client.conf(_java(**extra), '/config')


def test_java_arrays_of_strings_accepted():
    assert 'success' in _put(classpath=["/a", "/b.jar"]), 'classpath'
    assert 'success' in _put(classpath=[]), 'empty classpath'
    assert 'success' in _put(options=["-Xmx1g", "-Dk=v"]), 'options'


@pytest.mark.parametrize('member', ['classpath', 'options'])
@pytest.mark.parametrize('bad', [5, True, None, {"a": 1}, ["x"]])
def test_java_array_element_must_be_string(member, bad):
    r = _put(**{member: ["ok", bad]})

    assert 'error' in r, f'{member} {bad!r}'
    assert 'must contain only string values' in r['detail'], f'{member} detail'
    assert (
        r['location']['path'] == f'/applications/j/{member}/1'
    ), f'{member} {bad!r} path'


@pytest.mark.parametrize('member', ['classpath', 'options'])
@pytest.mark.parametrize(
    'items, index',
    [
        (["\0"], 0),
        (["/x\0y", "/ok"], 0),
        (["/ok", "/x\0"], 1),
        (["/ok", "/a\0b", "/c"], 1),
    ],
)
def test_java_array_element_must_not_hold_nul(member, items, index):
    r = _put(**{member: items})

    assert 'error' in r, f'{member} {items!r}'
    assert 'null character' in r['detail'], f'{member} {items!r} detail'
    assert (
        r['location']['path'] == f'/applications/j/{member}/{index}'
    ), f'{member} {items!r} path'


def test_java_nul_in_a_later_element_names_that_element():
    r = _put(classpath=["/a", "/b", "/c\0d", "/e"])

    assert 'null character' in r.get('detail', ''), 'detail'
    assert r['location']['path'] == '/applications/j/classpath/2', 'path'


def test_java_option_nul_is_reported_before_later_elements():
    r = _put(options=["-Dk=v", "-D\0x", 7])

    assert 'null character' in r.get('detail', ''), 'detail'
    assert r['location']['path'] == '/applications/j/options/1', 'path'
