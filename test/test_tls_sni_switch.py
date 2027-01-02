"""The SNI callback switches the SSL_CTX of a connection during the
handshake (SSL_set_SSL_CTX() in nxt_openssl_servername()).  These tests
switch between a certificate with an RSA key and one with an EC key, so
the signature algorithms of the handshake change with the context.

OpenSSL advisory 2026-09-29 (CVE-2026-72897, Low) is about this switch:
an affected OpenSSL can read past the end of an array when the client
sends its signature algorithms.  The tests check that the router serves
the right certificate with a matching signature, and that it is still
alive after many switches.  They do not test the OpenSSL version.
"""

import re
import socket
import ssl
import subprocess

import pytest

from unit import port as port_map
from unit.applications.tls import ApplicationTLS
from unit.option import option

prerequisites = {'modules': {'openssl': 'any'}}

client = ApplicationTLS()

EC_NAME = 'ec.example.com'

# Many signature algorithms, RSA ones first: the list the client sends is
# longer than the list that the EC certificate can use.
ALL_SIGALGS = ':'.join(
    [
        'rsa_pss_rsae_sha256',
        'rsa_pss_rsae_sha384',
        'rsa_pss_rsae_sha512',
        'rsa_pkcs1_sha256',
        'rsa_pkcs1_sha384',
        'rsa_pkcs1_sha512',
        'ecdsa_secp256r1_sha256',
        'ecdsa_secp384r1_sha384',
        'ecdsa_secp521r1_sha512',
        'ed25519',
        'ed448',
    ]
)


def make_cert(name, newkey):
    key = f'{option.temp_dir}/{name}.key'
    crt = f'{option.temp_dir}/{name}.crt'

    subprocess.check_output(
        [
            'openssl',
            'req',
            '-x509',
            '-nodes',
            '-days',
            '1',
            '-newkey',
            newkey,
            '-subj',
            f'/CN={name}/',
            '-addext',
            f'subjectAltName=DNS:{name}',
            '-keyout',
            key,
            '-out',
            crt,
        ],
        stderr=subprocess.STDOUT,
    )

    assert 'success' in client.certificate_load(name), f'upload {name}'


@pytest.fixture(autouse=True)
def setup_method_fixture():
    make_cert('default', 'rsa:2048')


def ec_cert():
    # "openssl req -newkey ec" needs the curve in a parameter file.
    params = f'{option.temp_dir}/p256.pem'

    subprocess.check_output(
        ['openssl', 'ecparam', '-name', 'prime256v1', '-out', params],
        stderr=subprocess.STDOUT,
    )

    make_cert(EC_NAME, f'ec:{params}')


def listen():
    assert 'success' in client.conf(
        {
            "listeners": {
                "*:8080": {
                    "pass": "routes",
                    "tls": {"certificate": ["default", EC_NAME]},
                }
            },
            "routes": [{"action": {"return": 200}}],
            "applications": {},
        }
    )


def context(version):
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    ctx.minimum_version = version
    ctx.maximum_version = version
    return ctx


def handshake(version, server_name):
    """The common name of the certificate and the cipher."""
    ctx = context(version)

    with ctx.wrap_socket(
        socket.create_connection(
            ('127.0.0.1', port_map.port(8080)), timeout=10
        ),
        server_hostname=server_name,
    ) as sock:
        der = sock.getpeercert(binary_form=True)
        cipher = sock.cipher()[0]

    pem = ssl.DER_cert_to_PEM_cert(der)
    subject = subprocess.run(
        ['openssl', 'x509', '-noout', '-subject'],
        input=pem.encode(),
        capture_output=True,
        check=True,
    ).stdout.decode()

    return re.search(r'CN\s*=\s*([^,/\n]+)', subject).group(1).strip(), cipher


def s_client(*args):
    """The output of "openssl s_client", or None if the handshake failed."""
    out = subprocess.run(
        [
            'openssl',
            's_client',
            '-connect',
            f'127.0.0.1:{port_map.port(8080)}',
            *args,
        ],
        input=b'',
        capture_output=True,
        timeout=30,
        check=False,
    ).stdout.decode(errors='replace')

    found = re.search(r'^(?:New|Reused), \S+ Cipher is (\S+)$', out, re.M)

    if found is None or found.group(1) == '(NONE)':
        return None

    return out


def peer_signature_type(out):
    """The key family of the peer signature: 'ecdsa', 'rsa' or None.

    OpenSSL 3.0 prints "ECDSA", "RSA" or "RSA-PSS"; later versions print
    the scheme, for example "ecdsa_secp256r1_sha256" or "rsa_pss_rsae_sha256".
    """
    found = re.search(r'^Peer signature type: (\S+)', out, re.M)

    if found is None:
        return None

    name = found.group(1).lower()

    for family in ('ecdsa', 'rsa'):
        if name.startswith(family):
            return family

    return name


def alive():
    resp = client.get_ssl()
    assert resp['status'] == 200, 'the router still answers'


@pytest.mark.parametrize(
    'version', [ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_3]
)
def test_tls_sni_switch_certificate(version):
    ec_cert()
    listen()

    name, cipher = handshake(version, EC_NAME)
    assert name == EC_NAME, 'the EC certificate after the switch'

    if version == ssl.TLSVersion.TLSv1_2:
        assert 'ECDSA' in cipher, 'an ECDSA suite after the switch'

    name, cipher = handshake(version, 'other.example.com')
    assert name == 'default', 'the default certificate without a match'

    if version == ssl.TLSVersion.TLSv1_2:
        assert 'RSA' in cipher, 'an RSA suite without a switch'


@pytest.mark.parametrize('version', ['-tls1_2', '-tls1_3'])
def test_tls_sni_switch_sigalgs(version):
    ec_cert()
    listen()

    # The client sends a long list of signature algorithms.  After the
    # switch the server must pick one that the EC key can make.
    out = s_client(version, '-servername', EC_NAME, '-sigalgs', ALL_SIGALGS)
    assert out is not None, 'handshake with the switch'
    assert re.search(rf'CN\s*=\s*{re.escape(EC_NAME)}', out), 'EC certificate'
    assert peer_signature_type(out) == 'ecdsa', 'ECDSA signature'

    # The same list without a switch: the RSA key signs.
    out = s_client(version, '-servername', 'other', '-sigalgs', ALL_SIGALGS)
    assert out is not None, 'handshake without the switch'
    assert peer_signature_type(out) == 'rsa', 'RSA signature'

    # Only ECDSA offered: it works after the switch and fails without it.
    ecdsa = 'ecdsa_secp256r1_sha256'
    assert s_client(version, '-servername', EC_NAME, '-sigalgs', ecdsa)
    assert s_client(version, '-servername', 'other', '-sigalgs', ecdsa) is None

    alive()


def test_tls_sni_switch_many():
    ec_cert()
    listen()

    for i in range(40):
        name = EC_NAME if i % 2 == 0 else f'host{i}.example.com'
        sigalgs = ALL_SIGALGS if i % 3 else 'ecdsa_secp256r1_sha256'

        out = s_client('-servername', name, '-sigalgs', sigalgs)

        if name == EC_NAME:
            assert out is not None, f'handshake {i}'
            assert peer_signature_type(out) == 'ecdsa', f'handshake {i}'

    alive()
