import os

from unit.unitd import nobody, nogroup, raw, unitd

prerequisites = {'privileged_user': True}

OK = b'HTTP/1.1 200 '


def test_control_socket_peer_default(unitd):
    user = nobody()

    # World-writable socket without delegation: the kernel allows the
    # connect(), but the peer credential check must still reject it.
    sock = unitd('--control-mode', '0666').control

    assert raw(sock).startswith(OK), 'root'
    assert (
        raw(sock, peer=(user.pw_uid, user.pw_gid, [])) == b''
    ), 'unrelated user rejected'


def test_control_socket_peer_user(unitd):
    user = nobody()

    sock = unitd(
        '--control-user', user.pw_name, '--control-mode', '0600'
    ).control

    assert raw(sock).startswith(OK), 'root'
    assert raw(sock, peer=(user.pw_uid, user.pw_gid, [])).startswith(
        OK
    ), 'control user'


def test_control_socket_peer_group(unitd):
    user, group = nobody(), nogroup()

    sock = unitd(
        '--control-group', group.gr_name, '--control-mode', '0660'
    ).control

    other_gid = 12345 if group.gr_gid != 12345 else 12346

    assert raw(
        sock, peer=(user.pw_uid, group.gr_gid, [])
    ).startswith(OK), 'primary group'

    # Supplementary groups come from SO_PEERGROUPS (Linux 4.13+).
    if os.uname().sysname == 'Linux':
        assert raw(
            sock, peer=(user.pw_uid, other_gid, [group.gr_gid])
        ).startswith(OK), 'supplementary group'

    assert raw(sock, peer=(user.pw_uid, other_gid, [])).startswith(
        b'connect:'
    ), 'not in group'
