import datetime
import json
import subprocess

import pytest

from unit.applications.tls import ApplicationTLS

prerequisites = {'modules': {'python': 'any', 'openssl': 'any'}}

client = ApplicationTLS()

# The "openssl ca" settings.  The leaf keeps its own alternative names from
# the request.  The "ian" section copies the issuer's alternative names
# into the issuer name of the leaf.
CA_CONF = """[ ca ]
default_ca = myca

[ myca ]
database = @DIR@/index.txt
new_certs_dir = @DIR@
serial = @DIR@/serial
default_md = sha256
policy = myca_policy
copy_extensions = copy
unique_subject = no

[ myca_policy ]
commonName = optional
countryName = optional
stateOrProvinceName = optional
localityName = optional
organizationName = optional
organizationalUnitName = optional

[ v3_ca ]
basicConstraints = critical,CA:TRUE

[ v3_leaf ]
basicConstraints = CA:FALSE

[ v3_leaf_ian ]
basicConstraints = CA:FALSE
issuerAltName = issuer:copy
"""

KEY_KINDS = {
    'rsa2048': [
        'genpkey',
        '-algorithm',
        'RSA',
        '-pkeyopt',
        'rsa_keygen_bits:2048',
    ],
    'rsa3072': [
        'genpkey',
        '-algorithm',
        'RSA',
        '-pkeyopt',
        'rsa_keygen_bits:3072',
    ],
    'ec-sec1': ['ecparam', '-name', 'prime256v1', '-genkey', '-noout'],
    'ec-pkcs8': [
        'genpkey',
        '-algorithm',
        'EC',
        '-pkeyopt',
        'ec_paramgen_curve:P-384',
    ],
}

SUBJECT = '/C=US/ST=Oregon/L=Portland/O=Example Org/OU=Unit/CN={}/'


def openssl(*args):
    subprocess.check_output(['openssl', *args], stderr=subprocess.STDOUT)


def pki_init(temp_dir):
    with open(f'{temp_dir}/ca.conf', 'w', encoding='utf-8') as f:
        f.write(CA_CONF.replace('@DIR@', temp_dir))

    with open(f'{temp_dir}/index.txt', 'w', encoding='utf-8'):
        pass

    with open(f'{temp_dir}/serial', 'w', encoding='utf-8') as f:
        f.write('1000\n')


def make_key(temp_dir, name, kind):
    path = f'{temp_dir}/{name}.key'

    if kind == 'rsa-pkcs1':
        # The traditional "RSA PRIVATE KEY" form, which OpenSSL 3 writes
        # only with -traditional.
        openssl('genrsa', '-traditional', '-out', path, '2048')

    else:
        openssl(*KEY_KINDS[kind], '-out', path)

    return path


def make_cert(
    temp_dir,
    name,
    subj=None,
    issuer=None,
    kind='rsa2048',
    san=None,
    ext='v3_leaf',
    start=None,
    end=None,
):
    """Make key and certificate "name".  No issuer makes a self-signed one."""

    subj = subj if subj is not None else SUBJECT.format(name)
    key = make_key(temp_dir, name, kind)
    crt = f'{temp_dir}/{name}.crt'

    if issuer is None:
        args = [
            'req',
            '-x509',
            '-new',
            '-key',
            key,
            '-subj',
            subj,
            '-days',
            '30',
            '-out',
            crt,
            '-addext',
            'basicConstraints=critical,CA:TRUE',
        ]

        if san is not None:
            args += ['-addext', f'subjectAltName={san}']

        openssl(*args)
        return

    csr = f'{temp_dir}/{name}.csr'

    args = ['req', '-new', '-key', key, '-subj', subj, '-out', csr]

    if san is not None:
        args += ['-addext', f'subjectAltName={san}']

    openssl(*args)

    args = [
        'ca',
        '-batch',
        '-config',
        f'{temp_dir}/ca.conf',
        '-cert',
        f'{temp_dir}/{issuer}.crt',
        '-keyfile',
        f'{temp_dir}/{issuer}.key',
        '-in',
        csr,
        '-out',
        crt,
        '-extensions',
        ext,
        '-notext',
    ]

    if start is not None:
        args += ['-startdate', start, '-enddate', end]

    else:
        args += ['-days', '30']

    openssl(*args)


def make_chain(temp_dir):
    """A root, an intermediate and a leaf, each with its own key."""

    pki_init(temp_dir)

    make_cert(temp_dir, 'root', kind='ec-sec1', subj=SUBJECT.format('root'))
    make_cert(temp_dir, 'int', issuer='root', ext='v3_ca')
    make_cert(temp_dir, 'end', issuer='int')


def read_parts(temp_dir, *files):
    data = b''

    for name in files:
        with open(f'{temp_dir}/{name}', 'rb') as f:
            data += f.read()

    return data


def store(name, data):
    resp = client.put(**client._get_args(f'/certificates/{name}', data))

    return resp['status'], json.loads(resp['body'])


def fetch(url):
    return client.get(**client._get_args(url))


def remove(url):
    return client.delete(**client._get_args(url))


def key_header(temp_dir, name):
    with open(f'{temp_dir}/{name}.key', encoding='utf-8') as f:
        return f.readline().strip()


@pytest.mark.parametrize(
    'kind, header, expected',
    [
        ('rsa3072', '-----BEGIN PRIVATE KEY-----', 'RSA (3072 bits)'),
        ('rsa-pkcs1', '-----BEGIN RSA PRIVATE KEY-----', 'RSA (2048 bits)'),
        ('ec-sec1', '-----BEGIN EC PRIVATE KEY-----', 'ECDH'),
        ('ec-pkcs8', '-----BEGIN PRIVATE KEY-----', 'ECDH'),
    ],
)
def test_cert_info_key_formats(temp_dir, kind, header, expected):
    client.load('empty')

    pki_init(temp_dir)
    make_cert(temp_dir, 'fmt', kind=kind)

    # The test checks the key file has the format it names.
    assert key_header(temp_dir, 'fmt') == header, 'key file format'

    status, body = store('fmt', read_parts(temp_dir, 'fmt.key', 'fmt.crt'))

    assert status == 200, 'key stored'

    value = fetch('/certificates/fmt')['body']
    cert = json.loads(value)

    assert cert['key'] == expected, 'key type and size'
    assert len(cert['chain']) == 1, 'one certificate'


def test_cert_info_key_encrypted_refused(temp_dir, skip_alert, findall):
    skip_alert(r"PEM PKCS8 isn't supported")

    client.load('empty')

    pki_init(temp_dir)
    make_cert(temp_dir, 'enc', kind='ec-sec1')

    openssl(
        'pkcs8',
        '-topk8',
        '-v2',
        'aes-256-cbc',
        '-passout',
        'pass:secret',
        '-in',
        f'{temp_dir}/enc.key',
        '-out',
        f'{temp_dir}/enc-enc.key',
    )

    status, body = store('enc', read_parts(temp_dir, 'enc-enc.key', 'enc.crt'))

    assert status == 400, 'encrypted key status'
    assert body['error'] == 'Invalid certificate.', 'encrypted key error'
    assert findall(r"PEM PKCS8 isn't supported"), 'encrypted key reason'

    assert fetch('/certificates/enc')['status'] == 404, 'encrypted not stored'


@pytest.mark.parametrize(
    'order',
    [
        ('key', 'end', 'int'),
        ('end', 'int', 'key'),
        ('end', 'key', 'int'),
    ],
)
def test_cert_info_key_position(temp_dir, order):
    client.load('empty')

    make_chain(temp_dir)

    files = ['end.key' if part == 'key' else f'{part}.crt' for part in order]

    status, _ = store('pos', read_parts(temp_dir, *files))

    assert status == 200, 'stored'

    cert = json.loads(fetch('/certificates/pos')['body'])

    assert cert['key'] == 'RSA (2048 bits)', 'key found'

    # The leaf is the first certificate, wherever the key stands.
    assert len(cert['chain']) == 2, 'chain length'
    assert cert['chain'][0]['subject']['common_name'] == 'end', 'leaf first'
    assert cert['chain'][1]['subject']['common_name'] == 'int', 'int second'


def test_cert_info_chain_two_and_three(temp_dir):
    client.load('empty')

    make_chain(temp_dir)

    status, _ = store(
        'two', read_parts(temp_dir, 'end.crt', 'int.crt', 'end.key')
    )
    assert status == 200, 'two stored'

    status, _ = store(
        'three',
        read_parts(temp_dir, 'end.crt', 'int.crt', 'root.crt', 'end.key'),
    )
    assert status == 200, 'three stored'

    two = json.loads(fetch('/certificates/two')['body'])
    three = json.loads(fetch('/certificates/three')['body'])

    assert len(two['chain']) == 2, 'two certificates'
    assert len(three['chain']) == 3, 'three certificates'

    # The chain keeps the bundle order: each certificate, then its issuer.
    names = [
        (c['subject']['common_name'], c['issuer']['common_name'])
        for c in three['chain']
    ]

    assert names == [
        ('end', 'int'),
        ('int', 'root'),
        ('root', 'root'),
    ], 'three chain order'

    # The fingerprint is the leaf's, not the last certificate's.
    out = subprocess.check_output(
        [
            'openssl',
            'x509',
            '-noout',
            '-fingerprint',
            '-sha256',
            '-in',
            f'{temp_dir}/end.crt',
        ]
    )
    expected = out.decode().split('=', 1)[1].strip()

    assert three['fingerprint'] == expected, 'leaf fingerprint'
    assert two['fingerprint'] == expected, 'leaf fingerprint two'


def test_cert_info_leaf_not_first_refused(temp_dir, skip_alert, findall):
    skip_alert(r'certificate and private key do not match')

    client.load('empty')

    make_chain(temp_dir)

    # The key belongs to the leaf, which is not the first certificate.
    status, body = store(
        'wrong', read_parts(temp_dir, 'int.crt', 'end.crt', 'end.key')
    )

    assert status == 400, 'intermediate first status'
    assert body['error'] == 'Invalid certificate.', 'intermediate first'
    assert findall(r'do not match'), 'intermediate first reason'

    assert fetch('/certificates/wrong')['status'] == 404, 'not stored'


def test_cert_info_key_mismatch_in_chain(temp_dir, skip_alert, findall):
    skip_alert(r'certificate and private key do not match')

    client.load('empty')

    make_chain(temp_dir)

    # The key of the intermediate is not the leaf's key.
    status, _ = store('mis1', read_parts(temp_dir, 'end.crt', 'int.key'))

    assert status == 400, 'intermediate key refused'
    assert findall(r'do not match'), 'intermediate key reason'

    # A key of another type cannot match an RSA certificate either.
    make_cert(temp_dir, 'ec', kind='ec-sec1')

    status, _ = store('mis2', read_parts(temp_dir, 'end.crt', 'ec.key'))

    assert status == 400, 'ec key refused'
    assert len(findall(r'do not match')) == 2, 'ec key reason'

    assert fetch('/certificates/mis1')['status'] == 404, 'mis1 not stored'
    assert fetch('/certificates/mis2')['status'] == 404, 'mis2 not stored'


def test_cert_info_no_key(temp_dir, skip_alert, findall):
    skip_alert(r'no key found')

    client.load('empty')

    make_chain(temp_dir)

    status, body = store('nokey', read_parts(temp_dir, 'end.crt', 'int.crt'))

    assert status == 400, 'no key status'
    assert body['error'] == 'Invalid certificate.', 'no key error'
    assert findall(r'no key found'), 'no key reason'

    assert fetch('/certificates/nokey')['status'] == 404, 'no key not stored'


def test_cert_info_no_certificate(temp_dir, skip_alert, findall):
    skip_alert(r'no certificates found')

    client.load('empty')

    make_chain(temp_dir)

    status, body = store('nocrt', read_parts(temp_dir, 'end.key'))

    assert status == 400, 'no certificate status'
    assert body['error'] == 'Invalid certificate.', 'no certificate error'
    assert findall(r'no certificates found'), 'no certificate reason'

    assert fetch('/certificates/nocrt')['status'] == 404, 'no crt not stored'


def test_cert_info_two_keys_refused(temp_dir, skip_alert, findall):
    skip_alert(r'multiple private keys in PEM')

    client.load('empty')

    make_chain(temp_dir)

    status, body = store(
        'twokeys', read_parts(temp_dir, 'end.key', 'int.key', 'end.crt')
    )

    assert status == 400, 'two keys status'
    assert body['error'] == 'Invalid certificate.', 'two keys error'
    assert findall(r'multiple private keys in PEM'), 'two keys reason'

    assert fetch('/certificates/twokeys')['status'] == 404, 'not stored'


def test_cert_info_garbage_between_and_after(temp_dir):
    client.load('empty')

    make_chain(temp_dir)

    # Text that is not a PEM block is skipped, before, between and after.
    data = (
        b'Bag Attributes: not a PEM block\n'
        + read_parts(temp_dir, 'end.key')
        + b'some text between the parts\n'
        + read_parts(temp_dir, 'end.crt')
        + b'trailing text, no newline'
    )

    status, _ = store('garbage', data)

    assert status == 200, 'garbage skipped'

    cert = json.loads(fetch('/certificates/garbage')['body'])

    assert cert['key'] == 'RSA (2048 bits)', 'key with garbage'
    assert len(cert['chain']) == 1, 'chain with garbage'


def test_cert_info_bad_block_refused(temp_dir, skip_alert, findall):
    skip_alert(r'unsupported PEM type', r'd2i_X509\(\) failed')

    client.load('empty')

    make_chain(temp_dir)

    # A PEM block of a type that is not a key or a certificate.
    unknown = b'-----BEGIN FOO-----\nAAAA\n-----END FOO-----\n'

    status, _ = store(
        'unknown', unknown + read_parts(temp_dir, 'end.key', 'end.crt')
    )

    assert status == 400, 'unknown block status'
    assert findall(r'unsupported PEM type: "FOO"'), 'unknown block reason'
    assert (
        fetch('/certificates/unknown')['status'] == 404
    ), 'unknown not stored'

    # A certificate block that is not DER.
    broken = b'-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n'

    status, _ = store('broken', read_parts(temp_dir, 'end.key') + broken)

    assert status == 400, 'broken certificate status'
    assert findall(r'd2i_X509\(\) failed'), 'broken certificate reason'
    assert fetch('/certificates/broken')['status'] == 404, 'broken not stored'


def test_cert_info_subject_all_fields(temp_dir):
    client.load('empty')

    pki_init(temp_dir)

    make_cert(
        temp_dir,
        'full',
        subj='/C=US/ST=Oregon/L=Portland/O=Example Org/OU=Unit/'
        'CN=full.example/',
        san='DNS:full.example,DNS:www.full.example',
    )

    store('full', read_parts(temp_dir, 'full.key', 'full.crt'))

    cert = json.loads(fetch('/certificates/full')['body'])['chain'][0]

    # Subject and issuer carry the same six fields, in the same texts.
    fields = {
        'common_name': 'full.example',
        'country': 'US',
        'state_or_province': 'Oregon',
        'locality': 'Portland',
        'organization': 'Example Org',
        'department': 'Unit',
    }

    assert cert['subject'] == dict(
        fields, alt_names=['full.example', 'www.full.example']
    ), 'subject with all fields'

    # The issuer of a self-signed certificate has no alternative names.
    assert cert['issuer'] == fields, 'issuer with all fields'


def test_cert_info_subject_no_common_name(temp_dir):
    client.load('empty')

    pki_init(temp_dir)

    make_cert(temp_dir, 'nocn', subj='/C=DE/O=Only Org/')

    store('nocn', read_parts(temp_dir, 'nocn.key', 'nocn.crt'))

    cert = json.loads(fetch('/certificates/nocn')['body'])['chain'][0]

    # The fields that are there, and no common name at all.
    assert cert['subject'] == {
        'country': 'DE',
        'organization': 'Only Org',
    }, 'subject without common name'

    assert 'common_name' not in cert['subject'], 'no common_name key'


def test_cert_info_alt_names_dns_only(temp_dir):
    client.load('empty')

    pki_init(temp_dir)

    make_cert(
        temp_dir,
        'mixed',
        san='DNS:a.example,IP:10.0.0.1,email:user@example.com,'
        'DNS:b.example,URI:https://u.example/',
    )

    store('mixed', read_parts(temp_dir, 'mixed.key', 'mixed.crt'))

    cert = json.loads(fetch('/certificates/mixed')['body'])['chain'][0]

    # Only the DNS names are reported, in the order of the certificate.
    assert cert['subject']['alt_names'] == [
        'a.example',
        'b.example',
    ], 'dns names only'

    assert cert['subject']['common_name'] == 'mixed', 'cn with alt names'


def test_cert_info_issuer_alt_names(temp_dir):
    client.load('empty')

    pki_init(temp_dir)

    make_cert(
        temp_dir,
        'root',
        kind='ec-sec1',
        subj=SUBJECT.format('root'),
        san='DNS:ca.example',
    )

    make_cert(temp_dir, 'end', issuer='root', ext='v3_leaf_ian')

    store('ian', read_parts(temp_dir, 'end.key', 'end.crt'))

    cert = json.loads(fetch('/certificates/ian')['body'])['chain'][0]

    # The leaf's issuer alternative names come from the issuer, and the
    # leaf has no alternative names of its own.
    assert cert['issuer']['alt_names'] == ['ca.example'], 'issuer alt names'
    assert 'alt_names' not in cert['subject'], 'no subject alt names'


def test_cert_info_validity(temp_dir, date_to_sec_epoch):
    client.load('empty')

    pki_init(temp_dir)

    make_cert(temp_dir, 'root', kind='ec-sec1', subj=SUBJECT.format('root'))

    # Dates in UTC, chosen so that the day and the hour are not the same
    # in the two dates.
    make_cert(
        temp_dir,
        'dates',
        issuer='root',
        start='20300102030405Z',
        end='20310203040506Z',
    )

    store('dates', read_parts(temp_dir, 'dates.key', 'dates.crt'))

    cert = json.loads(fetch('/certificates/dates')['body'])['chain'][0]

    since = datetime.datetime(
        2030, 1, 2, 3, 4, 5, tzinfo=datetime.timezone.utc
    ).timestamp()
    until = datetime.datetime(
        2031, 2, 3, 4, 5, 6, tzinfo=datetime.timezone.utc
    ).timestamp()

    date_format = '%b %d %X %Y %Z'

    assert (
        date_to_sec_epoch(cert['validity']['since'], date_format) == since
    ), 'validity since'
    assert (
        date_to_sec_epoch(cert['validity']['until'], date_format) == until
    ), 'validity until'


def test_cert_info_list_and_delete(temp_dir):
    client.load('empty')

    pki_init(temp_dir)

    make_cert(temp_dir, 'alpha', subj=SUBJECT.format('alpha'))
    make_cert(temp_dir, 'beta', subj=SUBJECT.format('beta'), kind='ec-sec1')

    store('alpha', read_parts(temp_dir, 'alpha.key', 'alpha.crt'))
    store('beta', read_parts(temp_dir, 'beta.key', 'beta.crt'))

    listed = client.conf_get('/certificates')

    assert sorted(listed) == ['alpha', 'beta'], 'both listed'
    assert listed['alpha']['chain'][0]['subject']['common_name'] == 'alpha'
    assert listed['beta']['key'] == 'ECDH', 'beta key in list'

    resp = remove('/certificates/alpha')

    assert resp['status'] == 200, 'delete status'
    assert json.loads(resp['body']) == {
        'success': 'Certificate deleted.'
    }, 'delete message'

    assert fetch('/certificates/alpha')['status'] == 404, 'alpha gone'

    listed = client.conf_get('/certificates')

    assert sorted(listed) == ['beta'], 'alpha not listed'
    assert listed['beta']['chain'][0]['subject']['common_name'] == 'beta'


def test_cert_info_unknown_name(temp_dir):
    client.load('empty')

    resp = fetch('/certificates/nothere')

    assert resp['status'] == 404, 'get unknown status'
    assert json.loads(resp['body']) == {
        'error': "Certificate doesn't exist.",
    }, 'get unknown message'

    resp = remove('/certificates/nothere')

    assert resp['status'] == 404, 'delete unknown status'
    assert json.loads(resp['body']) == {
        'error': "Certificate doesn't exist.",
    }, 'delete unknown message'


def test_cert_info_delete_in_use(temp_dir):
    client.load('empty')

    pki_init(temp_dir)
    make_cert(temp_dir, 'default', subj=SUBJECT.format('default'))

    store('default', read_parts(temp_dir, 'default.key', 'default.crt'))

    assert 'success' in client.conf(
        {'pass': 'applications/empty', 'tls': {'certificate': 'default'}},
        'listeners/*:8080',
    ), 'listener added'

    resp = remove('/certificates/default')

    assert resp['status'] == 400, 'in use status'
    assert json.loads(resp['body']) == {
        'error': 'Certificate is used in the configuration.',
    }, 'in use message'

    # A refused delete leaves the bundle listed and usable.
    assert fetch('/certificates/default')['status'] == 200, 'still listed'

    assert 'success' in client.conf_delete(
        'listeners/*:8080'
    ), 'listener removed'

    resp = remove('/certificates/default')

    assert resp['status'] == 200, 'delete after unuse'
    assert fetch('/certificates/default')['status'] == 404, 'deleted'


def test_cert_info_same_leaf_new_chain(temp_dir):
    client.load('empty')

    make_chain(temp_dir)

    # The same leaf and key, with a longer chain, then a shorter one.  A
    # bundle with other certificates is stored, not skipped.
    store('grow', read_parts(temp_dir, 'end.crt', 'end.key'))

    assert len(json.loads(fetch('/certificates/grow')['body'])['chain']) == 1

    status, _ = store(
        'grow', read_parts(temp_dir, 'end.crt', 'int.crt', 'end.key')
    )

    assert status == 200, 'longer chain stored'

    chain = json.loads(fetch('/certificates/grow')['body'])['chain']

    assert len(chain) == 2, 'longer chain listed'
    assert chain[1]['subject']['common_name'] == 'int', 'int listed'

    status, _ = store('grow', read_parts(temp_dir, 'end.crt', 'end.key'))

    assert status == 200, 'shorter chain stored'

    chain = json.loads(fetch('/certificates/grow')['body'])['chain']

    assert len(chain) == 1, 'shorter chain listed'
