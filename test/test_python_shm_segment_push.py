"""A new application process gets the router's segments before PORT_ACK.

The router writes the requests of an application into shared memory
segments that all of its processes read (``app->outgoing``).  A process
learns the descriptor of a segment from an MMAP message.  Before 1.38 that
message came only as the answer to GET_MMAP: the process read a request,
found its segment unknown, parked the read buffer, asked, and logged an
INFO line.  Every new process did this once for each segment that already
existed, so a worker that restarts often filled the log with it.

``nxt_router_app_port_send_mmaps()`` (src/nxt_router.c) now sends a new
process the existing segments ahead of PORT_ACK on the same port, and the
process reads no request before PORT_ACK.

The evidence is the memory map of the new process, so the test needs no
--debug build.  libunit maps a segment when its MMAP message arrives
(nxt_unit_incoming_mmap(), src/nxt_unit.c).  ``limits.requests`` of 1 makes
each request start a new process, and the test sends nothing to a new
process before it looks.  So that process can not have asked: without the
push it maps a segment only when it reads a request from it.

All the segments are sent, and they are empty when a process starts here:
the request that filled them is over.  The router still takes the first
segment with room for the next request (nxt_port_mmap_get(),
src/nxt_port_memory.c).
"""

import re
import subprocess
import time
from pathlib import Path

import pytest

from unit.applications.lang.python import ApplicationPython
from unit.option import option

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

# A name of its own: a process of another test's application can outlive
# that test for a moment, and the processes are found by name.
APP = 'shm_segment_push'

# PORT_MMAP_DATA_SIZE (src/nxt_port_memory_int.h).  A port queue is mapped
# from the same kind of object, but is far smaller.
SEGMENT = 10 * 1024 * 1024

# nxt_shm_open() (src/nxt_port_memory.c) names an object after its creator.
SHM_NAME = re.compile(r'unit\.(\d+)\.[0-9a-f]+')

TIMEOUT = 10


def app_pids():
    out = subprocess.check_output(
        ['ps', '-ax', '-o', 'pid', '-o', 'command']
    ).decode()

    return {
        int(line.split()[0])
        for line in out.splitlines()
        if f'unit: "{APP}" application' in line
    }


def router_segments(pid):
    """The segments that this process has mapped and another one created:
    the name says who, and a segment is at least SEGMENT long.  A process
    that left has none."""

    try:
        maps = Path(f'/proc/{pid}/maps').read_text(encoding='utf-8')

    except PermissionError:
        pytest.skip(f'/proc/{pid}/maps is unreadable')

    except OSError:
        return set()

    segments = set()

    for line in maps.splitlines():
        parts = line.split(None, 5)

        if len(parts) < 6:
            continue

        bounds, path = parts[0], parts[5]

        name = SHM_NAME.search(path)

        if name is None or int(name.group(1)) == pid:
            continue

        start, _, end = bounds.partition('-')

        if int(end, 16) - int(start, 16) >= SEGMENT:
            segments.add(path)

    return segments


def wait_for(predicate):
    deadline = time.monotonic() + TIMEOUT

    while time.monotonic() < deadline:
        value = predicate()

        if value:
            return value

        time.sleep(0.05)

    return predicate()


@pytest.mark.skipif(
    option.system != 'Linux', reason='/proc/<pid>/maps is Linux only'
)
def test_python_shm_segment_push():
    client.load('empty', name=APP, limits={'requests': 1}, processes=1)

    # A body goes through the segments only while it is in memory: past
    # body_buffer_size the router sends a file descriptor instead.
    assert 'success' in client.conf(
        {
            "http": {
                "body_buffer_size": 2 * SEGMENT,
                "max_body_size": 2 * SEGMENT,
            }
        },
        'settings',
    )

    seen = wait_for(app_pids)
    assert len(seen) == 1, 'first process'

    # The control: nothing of that size is mapped before the first request
    # makes the router create segment 0.
    (first,) = seen
    assert not router_segments(first), 'no segment before the first request'

    def replacement_segments(count):
        fresh = wait_for(lambda: app_pids() - seen)
        assert len(fresh) == 1, 'process replaced'

        (pid,) = fresh
        seen.add(pid)

        # No request reaches this process before the caller sends the next.
        wait_for(lambda: len(router_segments(pid)) >= count)

        return len(router_segments(pid))

    assert client.get()['status'] == 200, 'first request'
    assert replacement_segments(1) == 1, 'segment 0 sent'

    # A body of a whole segment does not fit into segment 0 after the
    # request header, so the router creates segment 1.
    assert client.post(body='x' * SEGMENT)['status'] == 200, 'large body'
    assert replacement_segments(2) == 2, 'both segments sent'

    assert client.get()['status'] == 200, 'last request'
    assert replacement_segments(2) == 2, 'both segments sent again'
