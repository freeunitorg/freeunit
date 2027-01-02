from unit.applications.lang.java import ApplicationJava

prerequisites = {'modules': {'java': 'all'}}

client = ApplicationJava()


def get_response(path):
    client.load('response_api')

    return client.get(url=path)


def test_java_response_contains_header():
    headers = get_response('/contains')['headers']

    assert headers['X-Before'] == 'false', 'contains before add'
    assert headers['X-After'] == 'true', 'contains after add'
    assert headers['X-Case'] == 'true', 'contains name case'
    assert headers['X-Missing'] == 'false', 'contains missing'
    assert headers['X-Type'] == 'true', 'contains content type'


def test_java_response_get_header_names():
    headers = get_response('/names')['headers']

    names = headers['X-Names'].split(',')

    # Names are listed; a removed name is not used in this test.
    for name in ['X-N1', 'X-N2', 'X-N3', 'Content-Type']:
        assert name in names, f'header names {name}'

    assert 'X-Missing' not in names, 'header names no unset name'


def test_java_response_get_header_names_once():
    resp = get_response('/names/dup')

    names = resp['headers']['X-Names'].split(',')

    # A name with two values is listed once.
    assert names.count('X-D') == 1, 'header names once'


def test_java_response_get_header():
    headers = get_response('/get')['headers']

    assert headers['X-Absent-Null'] == 'true', 'get header absent'
    assert headers['X-Absent-Null-Set'] == 'true', 'get header absent set'

    # Several values: the first one that was added is returned.
    assert headers['X-G'] == ['one', 'two'], 'get header values'
    assert headers['X-Get'] == 'one', 'get header first value'


def test_java_response_set_header_existing():
    headers = get_response('/set')['headers']

    # Replaced with a shorter value: one header line, the new value.
    assert headers['X-S1'] == 'short', 'set header shorter'
    assert headers['X-S1-Get'] == 'short', 'set header shorter get'

    # Replaced with a longer value: one header line, the new value.
    assert (
        headers['X-S2'] == 'a-much-longer-replacement-value'
    ), 'set header longer'
    assert (
        headers['X-S2-Get'] == 'a-much-longer-replacement-value'
    ), 'set header longer get'

    # Several old values: only the new one is sent.
    assert headers['X-S3'] == 'c', 'set header many'
    assert headers['X-S3-Get'] == 'c', 'set header many get'


def test_java_response_add_header():
    headers = get_response('/add')['headers']

    assert headers['X-A'] == ['1', '2'], 'add header'
    assert headers['X-AI'] == ['7', '-8'], 'add int header'
    assert headers['Content-Type'].lower() == (
        'text/csv;charset=iso-8859-1'
    ), 'add content type header'


def test_java_response_set_int_header():
    headers = get_response('/int')['headers']

    assert headers['X-I'] == '42', 'set int header'
    assert headers['X-I-Neg'] == '-7', 'set int header negative'
    assert headers['X-I-Max'] == '2147483647', 'set int header max'
    assert headers['X-I-Replace'] == '5', 'set int header replaces'
    assert headers['X-I-Get'] == '42', 'set int header get'


def test_java_response_status():
    resp = get_response('/status')

    assert resp['headers']['X-Default-Status'] == '200', 'status default'
    assert resp['headers']['X-Status-Get'] == '418', 'status get'
    assert resp['status'] == 418, 'status sent'


def test_java_response_send_redirect_relative():
    resp = get_response('/redirect/dir/page')

    assert resp['status'] == 302, 'redirect status'
    assert (
        resp['headers']['Location']
        == 'http://localhost/redirect/dir/sibling?x=1'
    ), 'redirect relative'


def test_java_response_send_redirect_absolute():
    resp = get_response('/redirect/root')

    assert resp['status'] == 302, 'redirect root status'
    assert (
        resp['headers']['Location'] == 'http://localhost/target?y=2'
    ), 'redirect root path'

    resp = get_response('/redirect/external')

    assert resp['status'] == 302, 'redirect external status'
    assert (
        resp['headers']['Location'] == 'http://example.com/page'
    ), 'redirect absolute url'


def test_java_response_send_redirect_commits():
    resp = get_response('/redirect/dir/page')

    # The response is committed by the redirect: later changes are lost.
    assert resp['body'] == 'T', 'redirect committed'
    assert 'X-After' not in resp['headers'], 'redirect header after commit'


def test_java_response_send_error():
    resp = get_response('/error/404')

    assert resp['status'] == 404, 'send error status'


def test_java_response_send_error_message():
    resp = get_response('/error/msg')

    assert resp['status'] == 503, 'send error message status'


def test_java_response_send_error_after_commit():
    resp = get_response('/error/after-commit')

    # Body: 'x' written before the commit, then 'E' when sendError() threw
    # IllegalStateException.
    assert resp['body'] == 'xE', 'send error after commit'


def test_java_response_content_type_explicit():
    resp = get_response('/ctype/explicit')
    headers = resp['headers']

    assert headers['Content-Type'].lower() == (
        'text/plain; charset=utf-8'
    ), 'content type header'
    assert headers['X-Type-Get'].lower() == (
        'text/plain; charset=utf-8'
    ), 'content type get'
    assert headers['X-Enc-Get'].lower() == 'utf-8', 'content type charset'


def test_java_response_content_type_default():
    headers = get_response('/ctype/default')['headers']

    # Without a charset, ISO-8859-1 is used and named in the header.
    assert headers['Content-Type'].lower() == (
        'text/html;charset=iso-8859-1'
    ), 'content type default charset'


def test_java_response_content_type_replace():
    headers = get_response('/ctype/replace')['headers']

    # The last call wins and only one header line is sent.
    assert headers['Content-Type'].startswith(
        'text/plain'
    ), 'content type replaced'


def test_java_response_content_type_null():
    headers = get_response('/ctype/null')['headers']

    assert headers['X-Null-Get'] == 'true', 'content type null get'
    assert 'Content-Type' not in headers, 'content type null header'


def test_java_response_set_character_encoding():
    headers = get_response('/ctype/charset')['headers']

    assert headers['X-Enc-Get'] == 'windows-1251', 'charset get'
    assert headers['Content-Type'].lower() == (
        'text/plain;charset=windows-1251'
    ), 'charset updates content type'


def test_java_response_set_character_encoding_committed():
    resp = get_response('/ctype/committed')

    # The body holds 'a' and the charset that stayed as utf-8.
    assert resp['body'] == 'autf-8', 'charset after commit'


def test_java_response_writer_encoding_fixed():
    resp = get_response('/ctype/writer')

    # The writer was created before setCharacterEncoding(): no effect.
    assert resp['headers']['X-Enc-Get'] == 'utf-8', 'writer encoding get'
    assert resp['body'] == '\u00e9', 'writer encoding body'


def test_java_response_buffer_size():
    headers = get_response('/buffer/size')['headers']

    assert headers['X-Buf1'] == '8192', 'buffer size'
    assert headers['X-Buf2'] == '4096', 'buffer size changed'


def test_java_response_buffer_size_after_write():
    resp = get_response('/buffer/after-write')

    # setBufferSize() after buffered content throws IllegalStateException
    # and the size is kept.
    assert resp['headers']['X-Buf-After'] == '100', 'buffer size kept'
    assert resp['body'] == 'aE', 'buffer size after write'


def test_java_response_reset_buffer():
    resp = get_response('/buffer/reset')

    # Buffered content is dropped; status and headers are kept.
    assert resp['body'] == 'b', 'reset buffer body'
    assert resp['status'] == 418, 'reset buffer status'
    assert resp['headers']['X-Keep'] == 'yes', 'reset buffer header'


def test_java_response_reset():
    resp = get_response('/buffer/reset-all')
    headers = resp['headers']

    # reset() clears buffer, status and headers set before it.
    assert resp['status'] == 200, 'reset status'
    assert 'X-R' not in headers, 'reset header'
    assert headers['X-R2'] == 'yes', 'reset header after reset'
    assert resp['body'] == 'ok', 'reset body'


def test_java_response_is_committed():
    resp = get_response('/committed')
    headers = resp['headers']

    assert headers['X-Buffered'] == 'false', 'is committed buffered'

    # flushBuffer() commits: the late status and header are not sent.
    assert resp['status'] == 200, 'is committed status'
    assert 'X-Late' not in headers, 'is committed header'
    assert resp['body'] == 'aT', 'is committed after flush'


def test_java_response_write_byte_buffered():
    resp = get_response('/write/buffered')

    expected = ''.join(chr(ord('A') + i % 26) for i in range(100))

    # write(int) keeps only the low 8 bits: 0x141 is 'A', 0x162 is 'b'.
    assert resp['body'] == expected + 'Ab', 'write byte buffered'


def test_java_response_write_byte_default_buffer():
    resp = get_response('/write/default')

    expected = ''.join(chr(ord('A') + i % 26) for i in range(40))

    assert resp['body'] == expected + 'Ab', 'write byte default buffer'


def test_java_response_write_byte_high_bits():
    client.load('response_api')

    # The raw response is used: the client cannot decode chunks of bytes
    # above 0x7f.  The bytes must be on the wire as written.
    raw = client.get(url='/write/high', encoding='iso-8859-1', raw_resp=True)

    # Only the low 8 bits are written: 0x1e9 is written as 0xe9.
    assert '\u00e9\u00e9x' in raw, 'write byte high bits'
