"""State directories that released versions of unitd wrote.

test/upgrade/<release>/<name>/ has what a unitd of <release> left in its
state directory for a configuration, and what it answered with it:

    conf.json    as that unitd stored it
    version      as that unitd stored it
    probes.json  requests, each with the answer of that unitd

test/upgrade/generate.py writes them, from a build of the release.  The
directory of that run is "@TEMP@" in conf.json and in the probes, and the
ports are the historical literals of the suite (see unit/port.py), so a test
can put the state anywhere and on any base port.

test/upgrade/files/ has the static files and the applications that the
configurations name.  A test copies them next to the state directory.

No fixture has a certificate: a stored bundle holds a private key.  unitd
stores the bundle as it was uploaded, so a test writes a new one to
<statedir>/certs/<name>, which is what a unitd of the release would have
left there.
"""

import json
import re
import shutil
from pathlib import Path

from unit import port as port_map

FIXTURES = Path(__file__).resolve().parent.parent / 'upgrade'

PLACEHOLDER = '@TEMP@'

# The name of the certificate in the configurations with TLS.
CERTIFICATE = 'upgrade'

# These differ between two runs of one unitd.
VOLATILE = ('Date', 'Last-Modified', 'ETag')


def releases():
    """The releases that have fixtures, oldest first."""
    found = [p.name for p in FIXTURES.iterdir() if (p / 'core').is_dir()]

    return sorted(found, key=lambda v: [int(n) for n in v.split('.')])


def install(release, name, temp_dir, statedir):
    """Copies the files of the fixture to temp_dir, and its state to statedir.

    Returns the stored configuration, for a comparison with GET /config, and
    the probes."""

    fixture = FIXTURES / release / name

    for part in ('www', 'app'):
        shutil.copytree(
            FIXTURES / 'files' / part, f'{temp_dir}/{part}', dirs_exist_ok=True
        )

    conf = localize((fixture / 'conf.json').read_bytes(), temp_dir)

    statedir = Path(statedir)
    statedir.mkdir(exist_ok=True)

    (statedir / 'conf.json').write_bytes(conf)
    shutil.copyfile(fixture / 'version', statedir / 'version')

    probes = json.loads(
        localize((fixture / 'probes.json').read_bytes(), temp_dir)
    )

    return json.loads(conf), probes


def localize(text, temp_dir):
    """The text of a fixture for this run: its directory and its ports."""
    text = text.replace(PLACEHOLDER.encode(), str(temp_dir).encode())

    return port_map.remap_body(text)


def ask(client, request, context=None):
    """Sends the request of a probe and returns the answer to compare.

    "body_size" is a body of that many bytes.  "repeat" sends the request
    that many times: the answers are sorted, for requests that an upstream
    group spreads over its servers."""

    kwargs = {'url': request['url']}

    if 'headers' in request:
        kwargs['headers'] = request['headers']

    if 'body' in request:
        kwargs['body'] = request['body']

    if 'body_size' in request:
        kwargs['body'] = 'x' * request['body_size']

    if 'unix' in request:
        kwargs['sock_type'] = 'unix'
        kwargs['addr'] = request['unix']

    else:
        kwargs['port'] = request['port']

    if request.get('tls'):
        kwargs['wrapper'] = context.wrap_socket

    answers = [
        answer(client.http(request.get('method', 'GET'), **kwargs))
        for _ in range(request.get('repeat', 1))
    ]

    if 'repeat' not in request:
        return answers[0]

    return sorted(answers, key=lambda a: json.dumps(a, sort_keys=True))


def answer(resp):
    """The parts of a response that a later version must keep."""
    headers = {
        name: value
        for name, value in resp['headers'].items()
        if name not in VOLATILE
    }

    # "Unit/1.37.3", or "Unit" with "server_version": false.
    if 'Server' in headers:
        headers['Server'] = re.sub(r'^Unit/[0-9.]+$', 'Unit', headers['Server'])

    return {'status': resp['status'], 'headers': headers, 'body': resp['body']}
