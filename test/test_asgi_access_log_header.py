"""The access log of an application response reads $response_header_* when
the response is over.  By then the application has the memory of the header
message back and uses it for other responses, so the router must not read
the fields there.
"""

from packaging import version

from unit.applications.lang.python import ApplicationPython
from unit.option import option

prerequisites = {
    'modules': {'python': lambda v: version.parse(v) >= version.parse('3.5')}
}

client = ApplicationPython(load_module='asgi')

CLIENTS = 8


def test_asgi_access_log_response_header(wait_for_record):
    client.load('stream_header', processes=1)

    assert 'success' in client.conf(
        {
            "path": f"{option.temp_dir}/access.log",
            "format": "uri=$uri id=$response_header_x_id end",
        },
        'access_log',
    )

    # All responses run at the same time in one process.
    socks = [
        client.get(url=f'/name{i}', no_recv=True) for i in range(CLIENTS)
    ]

    for i in range(CLIENTS):
        assert (
            wait_for_record(rf'uri=/name{i} id=.* end', 'access.log')
            is not None
        ), f'record {i}'

    with open(f'{option.temp_dir}/access.log', encoding='latin-1') as f:
        log = f.read()

    for i in range(CLIENTS):
        assert f'uri=/name{i} id=name{i} end' in log, f'header {i}'

    for sock in socks:
        sock.close()
