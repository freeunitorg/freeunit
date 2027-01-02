"""What differs in the rustls backend (src/nxt_rustls.c) from OpenSSL."""

import ssl
import subprocess

import pytest

from unit.applications.tls import ApplicationTLS
from unit.option import option

prerequisites = {'modules': {'openssl': 'any'}}

client = ApplicationTLS()


@pytest.fixture(autouse=True)
def setup_method_fixture():
    if option.tls_backend != 'rustls':
        pytest.skip('unitd does not use rustls')

    client.certificate()
    configure()


def configure(certificate='default'):
    assert 'success' in client.conf(
        {
            "listeners": {
                "*:8080": {
                    "pass": "routes",
                    "tls": {"certificate": certificate},
                }
            },
            "routes": [{"action": {"return": 200}}],
            "applications": {},
        }
    ), 'load application configuration'


def conf_commands(commands):
    return client.conf(
        {"certificate": "default", "conf_commands": commands},
        'listeners/*:8080/tls',
    )


def handshake(version):
    context = ssl.create_default_context()
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    context.minimum_version = version
    context.maximum_version = version

    try:
        (_, sock) = client.get_ssl(start=True, context=context)
    except (ssl.SSLError, ConnectionError):
        return None

    version = sock.version()
    sock.close()

    return version


def certificate_with_names(name, names):
    """A certificate with these DNS names."""
    path = f'{option.temp_dir}/{name}'

    subprocess.check_output(
        [
            'openssl',
            'req',
            '-x509',
            '-new',
            '-newkey',
            'ec',
            '-pkeyopt',
            'ec_paramgen_curve:prime256v1',
            '-nodes',
            '-subj',
            f'/CN={name}',
            '-addext',
            'subjectAltName=' + ','.join(f'DNS:{n}' for n in names),
            '-out',
            f'{path}.crt',
            '-keyout',
            f'{path}.key',
        ],
        stderr=subprocess.STDOUT,
    )

    assert 'success' in client.certificate_load(name)


def test_tls_rustls_min_protocol():
    assert 'success' in conf_commands({"minprotocol": "TLSv1.3"})

    assert handshake(ssl.TLSVersion.TLSv1_2) is None
    assert handshake(ssl.TLSVersion.TLSv1_3) == 'TLSv1.3'

    assert 'success' in conf_commands({"MinProtocol": "None"})

    assert handshake(ssl.TLSVersion.TLSv1_2) == 'TLSv1.2'
    assert handshake(ssl.TLSVersion.TLSv1_3) == 'TLSv1.3'


@pytest.mark.parametrize(
    'commands, command, reason',
    [
        ({"CipherString": "DEFAULT"}, 'CipherString', 'only MinProtocol'),
        ({"Options": "KTLS"}, 'Options', 'only MinProtocol'),
        ({"MinProtocol": "TLSv1.1"}, 'MinProtocol', 'only TLSv1.2'),
        ({"MaxProtocol": "tlsv1.3"}, 'MaxProtocol', 'only TLSv1.2'),
        (
            {"MinProtocol": "TLSv1.3", "MaxProtocol": "TLSv1.2"},
            None,
            'above the maximum',
        ),
    ],
)
def test_tls_rustls_conf_commands_refused(commands, command, reason):
    # The validation refuses what rustls does not have, so a restriction is
    # never dropped silently and the router does not see it.

    r = conf_commands(commands)

    assert r.get('error') == 'Invalid configuration.'
    assert reason in r['detail']
    assert r['location']['path'].endswith(
        '/tls/conf_commands' + (f'/{command}' if command else '')
    )

    assert client.get_ssl()['status'] == 200, 'the old configuration works'


def test_tls_rustls_many_names():
    names = [f'n{i}.example.com' for i in range(100)]

    certificate_with_names('many', names)

    chain = client.conf_get('/certificates/many/chain')
    assert chain[0]['subject']['alt_names'] == names

    configure(['default', 'many'])

    def served(name):
        context = ssl.create_default_context()
        context.check_hostname = False
        context.verify_mode = ssl.CERT_NONE

        (_, sock) = client.get(
            start=True,
            wrapper=lambda sock, **_: context.wrap_socket(
                sock, server_hostname=name
            ),
        )
        cert = sock.getpeercert(binary_form=True)
        sock.close()

        return cert

    default = served('unknown.example.com')

    with open(f'{option.temp_dir}/many.crt', encoding='utf-8') as f:
        many = ssl.PEM_cert_to_DER_cert(f.read())

    assert default != many
    assert served(names[0]) == many
    assert served(names[-1]) == many


def test_tls_rustls_bundle_no_last_newline():
    # The key first and no line break after the last certificate.
    path = f'{option.temp_dir}/default'

    with open(f'{path}.key', 'rb') as key, open(f'{path}.crt', 'rb') as crt:
        bundle = key.read() + crt.read().rstrip(b'\n')

    assert 'success' in client.conf(bundle, '/certificates/bare')

    configure('bare')

    assert client.get_ssl()['status'] == 200
