import json

from unit.control import Control
from unit.option import option

prerequisites = {}

client = Control()


def _get_raw(url):
    return client.get(
        url=url,
        sock_type='unix',
        addr=f'{option.temp_dir}/control.unit.sock',
        raw_resp=True,
        encoding='latin-1',
    )


def test_controller_large_response():
    # The controller sends a response as a chain: the header buffer, then
    # the body buffer.  The control socket cannot take 2 MB in one write,
    # so the first write sends the header and only a part of the body.
    # The write handler then looked at the header buffer only, found it
    # empty and closed the connection with most of the body not sent.
    conf = {
        'listeners': {},
        'routes': [
            {
                'match': {'uri': '/' + 'a' * 2_000_000},
                'action': {'return': 200},
            }
        ],
        'applications': {},
    }

    assert 'success' in client.conf(conf), 'large configuration'

    resp = _get_raw('/config')

    header, sep, body = resp.partition('\r\n\r\n')
    assert sep, 'response header'

    length = None

    for line in header.split('\r\n')[1:]:
        name, _, value = line.partition(':')

        if name.strip().lower() == 'content-length':
            length = int(value)

    assert length is not None, 'Content-Length'
    assert len(body) == length, 'whole body sent'
    assert json.loads(body) == conf, 'body is the configuration'
