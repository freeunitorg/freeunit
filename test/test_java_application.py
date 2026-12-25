import io
import os
import re
import signal
import subprocess
import time
from pathlib import Path

import pytest

from unit.applications.lang.java import ApplicationJava
from unit.option import option
from unit.utils import public_dir
from unit import port as port_map

prerequisites = {'modules': {'java': 'all'}}

client = ApplicationJava()


def test_java_conf_error(temp_dir, skip_alert):
    skip_alert(
        r'realpath.*failed',
        r'failed to apply new conf',
        r'application setup failed',
    )
    assert 'error' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "applications/app"}},
            "applications": {
                "app": {
                    "type": client.get_application_type(),
                    "processes": 1,
                    "working_directory": f"{option.test_dir}/java/empty",
                    "webapp": f"{temp_dir}/java",
                    "unit_jars": f"{temp_dir}/no_such_dir",
                }
            },
        }
    ), 'conf error'


def test_java_war(temp_dir):
    client.load('empty_war')

    assert 'success' in client.conf(
        f'"{temp_dir}/java/empty.war"',
        '/config/applications/empty_war/webapp',
    ), 'configure war'

    assert client.get()['status'] == 200, 'war'


def test_java_application_cookies():
    client.load('cookies')

    headers = client.get(
        headers={
            'Cookie': 'var1=val1; var2=val2',
            'Host': 'localhost',
            'Connection': 'close',
        }
    )['headers']

    assert headers['X-Cookie-1'] == 'val1', 'cookie 1'
    assert headers['X-Cookie-2'] == 'val2', 'cookie 2'


def test_java_application_filter():
    client.load('filter')

    headers = client.get()['headers']

    assert headers['X-Filter-Before'] == '1', 'filter before'
    assert headers['X-Filter-After'] == '1', 'filter after'

    assert (
        client.get(url='/test')['headers']['X-Filter-After'] == '0'
    ), 'filter after 2'


def test_java_application_get_variables():
    client.load('get_params')

    def check_header(header, expect):
        values = header.split(' ')[:-1]
        assert len(values) == len(expect)
        assert set(values) == set(expect)

    headers = client.get(url='/?var1=val1&var2=&var4=val4&var4=foo')['headers']

    assert headers['X-Var-1'] == 'val1', 'GET variables'
    assert headers['X-Var-2'] == 'true', 'GET variables 2'
    assert headers['X-Var-3'] == 'false', 'GET variables 3'

    check_header(headers['X-Param-Names'], ['var4', 'var2', 'var1'])
    check_header(headers['X-Param-Values'], ['val4', 'foo'])
    check_header(
        headers['X-Param-Map'], ['var2=', 'var1=val1', 'var4=val4,foo']
    )


def test_java_application_post_variables():
    client.load('post_params')

    headers = client.post(
        headers={
            'Content-Type': 'application/x-www-form-urlencoded',
            'Host': 'localhost',
            'Connection': 'close',
        },
        body='var1=val1&var2=',
    )['headers']

    assert headers['X-Var-1'] == 'val1', 'POST variables'
    assert headers['X-Var-2'] == 'true', 'POST variables 2'
    assert headers['X-Var-3'] == 'false', 'POST variables 3'


def test_java_application_session():
    client.load('session')

    headers = client.get(url='/?var1=val1')['headers']
    session_id = headers['X-Session-Id']

    assert headers['X-Var-1'] == 'null', 'variable empty'
    assert headers['X-Session-New'] == 'true', 'session create'

    headers = client.get(
        headers={
            'Host': 'localhost',
            'Cookie': f'JSESSIONID={session_id}',
            'Connection': 'close',
        },
        url='/?var1=val2',
    )['headers']

    assert headers['X-Var-1'] == 'val1', 'variable'
    assert headers['X-Session-New'] == 'false', 'session resume'
    assert session_id == headers['X-Session-Id'], 'session same id'


def test_java_application_session_active(date_to_sec_epoch, sec_epoch):
    client.load('session_inactive')

    resp = client.get(
        headers={
            'X-Interval': '4',
            'Host': 'localhost',
            'Connection': 'close',
        }
    )
    session_id = resp['headers']['X-Session-Id']

    assert resp['status'] == 200, 'session init'
    assert resp['headers']['X-Session-Interval'] == '4', 'session interval'
    assert (
        abs(
            date_to_sec_epoch(resp['headers']['X-Session-Last-Access-Time'])
            - sec_epoch()
        )
        < 5
    ), 'session last access time'

    time.sleep(1)

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Cookie': f'JSESSIONID={session_id}',
            'Connection': 'close',
        }
    )

    assert resp['headers']['X-Session-Id'] == session_id, 'session active'

    session_id = resp['headers']['X-Session-Id']

    time.sleep(1)

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Cookie': f'JSESSIONID={session_id}',
            'Connection': 'close',
        }
    )

    assert resp['headers']['X-Session-Id'] == session_id, 'session active 2'

    time.sleep(2)

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Cookie': f'JSESSIONID={session_id}',
            'Connection': 'close',
        }
    )

    assert resp['headers']['X-Session-Id'] == session_id, 'session active 3'


def test_java_application_session_inactive():
    client.load('session_inactive')

    resp = client.get(
        headers={
            'X-Interval': '1',
            'Host': 'localhost',
            'Connection': 'close',
        }
    )
    session_id = resp['headers']['X-Session-Id']

    time.sleep(3)

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Cookie': f'JSESSIONID={session_id}',
            'Connection': 'close',
        }
    )

    assert resp['headers']['X-Session-Id'] != session_id, 'session inactive'


def test_java_application_session_invalidate():
    client.load('session_invalidate')

    resp = client.get()
    session_id = resp['headers']['X-Session-Id']

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Cookie': f'JSESSIONID={session_id}',
            'Connection': 'close',
        }
    )

    assert resp['headers']['X-Session-Id'] != session_id, 'session invalidate'


def test_java_application_session_listeners():
    client.load('session_listeners')

    headers = client.get(url='/test?var1=val1')['headers']
    session_id = headers['X-Session-Id']

    assert headers['X-Session-Created'] == session_id, 'session create'
    assert headers['X-Attr-Added'] == 'var1=val1', 'attribute add'

    headers = client.get(
        headers={
            'Host': 'localhost',
            'Cookie': f'JSESSIONID={session_id}',
            'Connection': 'close',
        },
        url='/?var1=val2',
    )['headers']

    assert session_id == headers['X-Session-Id'], 'session same id'
    assert headers['X-Attr-Replaced'] == 'var1=val1', 'attribute replace'

    headers = client.get(
        headers={
            'Host': 'localhost',
            'Cookie': f'JSESSIONID={session_id}',
            'Connection': 'close',
        },
        url='/',
    )['headers']

    assert session_id == headers['X-Session-Id'], 'session same id'
    assert headers['X-Attr-Removed'] == 'var1=val2', 'attribute remove'


def test_java_application_jsp():
    client.load('jsp')

    headers = client.get(url='/index.jsp')['headers']

    assert headers['X-Unit-JSP'] == 'ok', 'JSP Ok header'


def test_java_application_url_pattern():
    client.load('url_pattern')

    headers = client.get(url='/foo/bar/index.html')['headers']

    assert headers['X-Id'] == 'servlet1', '#1 Servlet1 request'
    assert headers['X-Request-URI'] == '/foo/bar/index.html', '#1 request URI'
    assert headers['X-Servlet-Path'] == '/foo/bar', '#1 servlet path'
    assert headers['X-Path-Info'] == '/index.html', '#1 path info'

    headers = client.get(url='/foo/bar/index.bop')['headers']

    assert headers['X-Id'] == 'servlet1', '#2 Servlet1 request'
    assert headers['X-Request-URI'] == '/foo/bar/index.bop', '#2 request URI'
    assert headers['X-Servlet-Path'] == '/foo/bar', '#2 servlet path'
    assert headers['X-Path-Info'] == '/index.bop', '#2 path info'

    headers = client.get(url='/baz')['headers']

    assert headers['X-Id'] == 'servlet2', '#3 Servlet2 request'
    assert headers['X-Request-URI'] == '/baz', '#3 request URI'
    assert headers['X-Servlet-Path'] == '/baz', '#3 servlet path'
    assert headers['X-Path-Info'] == 'null', '#3 path info'

    headers = client.get(url='/baz/index.html')['headers']

    assert headers['X-Id'] == 'servlet2', '#4 Servlet2 request'
    assert headers['X-Request-URI'] == '/baz/index.html', '#4 request URI'
    assert headers['X-Servlet-Path'] == '/baz', '#4 servlet path'
    assert headers['X-Path-Info'] == '/index.html', '#4 path info'

    headers = client.get(url='/catalog')['headers']

    assert headers['X-Id'] == 'servlet3', '#5 Servlet3 request'
    assert headers['X-Request-URI'] == '/catalog', '#5 request URI'
    assert headers['X-Servlet-Path'] == '/catalog', '#5 servlet path'
    assert headers['X-Path-Info'] == 'null', '#5 path info'

    headers = client.get(url='/catalog/index.html')['headers']

    assert headers['X-Id'] == 'default', '#6 default request'
    assert headers['X-Request-URI'] == '/catalog/index.html', '#6 request URI'
    assert headers['X-Servlet-Path'] == '/catalog/index.html', '#6 servlet path'
    assert headers['X-Path-Info'] == 'null', '#6 path info'

    headers = client.get(url='/catalog/racecar.bop')['headers']

    assert headers['X-Id'] == 'servlet4', '#7 servlet4 request'
    assert headers['X-Request-URI'] == '/catalog/racecar.bop', '#7 request URI'
    assert (
        headers['X-Servlet-Path'] == '/catalog/racecar.bop'
    ), '#7 servlet path'
    assert headers['X-Path-Info'] == 'null', '#7 path info'

    headers = client.get(url='/index.bop')['headers']

    assert headers['X-Id'] == 'servlet4', '#8 servlet4 request'
    assert headers['X-Request-URI'] == '/index.bop', '#8 request URI'
    assert headers['X-Servlet-Path'] == '/index.bop', '#8 servlet path'
    assert headers['X-Path-Info'] == 'null', '#8 path info'

    headers = client.get(url='/foo/baz')['headers']

    assert headers['X-Id'] == 'servlet0', '#9 servlet0 request'
    assert headers['X-Request-URI'] == '/foo/baz', '#9 request URI'
    assert headers['X-Servlet-Path'] == '/foo', '#9 servlet path'
    assert headers['X-Path-Info'] == '/baz', '#9 path info'

    headers = client.get()['headers']

    assert headers['X-Id'] == 'default', '#10 default request'
    assert headers['X-Request-URI'] == '/', '#10 request URI'
    assert headers['X-Servlet-Path'] == '/', '#10 servlet path'
    assert headers['X-Path-Info'] == 'null', '#10 path info'

    headers = client.get(url='/index.bop/')['headers']

    assert headers['X-Id'] == 'default', '#11 default request'
    assert headers['X-Request-URI'] == '/index.bop/', '#11 request URI'
    assert headers['X-Servlet-Path'] == '/index.bop/', '#11 servlet path'
    assert headers['X-Path-Info'] == 'null', '#11 path info'


def test_java_application_header():
    client.load('header')

    headers = client.get()['headers']

    assert headers['X-Set-Utf8-Value'] == '????', 'set Utf8 header value'
    assert headers['X-Set-Utf8-Name-???'] == 'x', 'set Utf8 header name'
    assert headers['X-Add-Utf8-Value'] == '????', 'add Utf8 header value'
    assert headers['X-Add-Utf8-Name-???'] == 'y', 'add Utf8 header name'
    assert headers['X-Add-Test'] == 'v1', 'add null header'
    assert 'X-Set-Test1' not in headers, 'set null header'
    assert headers['X-Set-Test2'] == '', 'set empty header'


def test_java_application_header_long_name():
    client.load('header_size')

    resp = client.get()
    assert resp['status'] == 200, 'status'
    assert resp['headers']['X-Short'] == '1', 'short name'

    # A name longer than 255 bytes is dropped, not cut to its low byte.
    long_names = [
        h for h in resp['headers'] if h.lower()[:3] in ('x-a', 'x-b', 'x-c')
    ]
    assert long_names == [], 'long names'


def test_java_application_header_large_value():
    client.load('header_size')

    resp = client.get(url='/large')
    assert resp['status'] == 200, 'status'
    assert resp['headers'].get('X-Large') == 'x' * 100000, 'large value'
    assert resp['headers']['X-Short'] == '1', 'header after large value'


def test_java_application_content_type():
    client.load('content_type')

    headers = client.get(url='/1')['headers']

    assert (
        headers['Content-Type'] == 'text/plain;charset=utf-8'
    ), '#1 Content-Type header'
    assert (
        headers['X-Content-Type'] == 'text/plain;charset=utf-8'
    ), '#1 response Content-Type'
    assert headers['X-Character-Encoding'] == 'utf-8', '#1 response charset'

    headers = client.get(url='/2')['headers']

    assert (
        headers['Content-Type'] == 'text/plain;charset=iso-8859-1'
    ), '#2 Content-Type header'
    assert (
        headers['X-Content-Type'] == 'text/plain;charset=iso-8859-1'
    ), '#2 response Content-Type'
    assert (
        headers['X-Character-Encoding'] == 'iso-8859-1'
    ), '#2 response charset'

    headers = client.get(url='/3')['headers']

    assert (
        headers['Content-Type'] == 'text/plain;charset=windows-1251'
    ), '#3 Content-Type header'
    assert (
        headers['X-Content-Type'] == 'text/plain;charset=windows-1251'
    ), '#3 response Content-Type'
    assert (
        headers['X-Character-Encoding'] == 'windows-1251'
    ), '#3 response charset'

    headers = client.get(url='/4')['headers']

    assert (
        headers['Content-Type'] == 'text/plain;charset=windows-1251'
    ), '#4 Content-Type header'
    assert (
        headers['X-Content-Type'] == 'text/plain;charset=windows-1251'
    ), '#4 response Content-Type'
    assert (
        headers['X-Character-Encoding'] == 'windows-1251'
    ), '#4 response charset'

    headers = client.get(url='/5')['headers']

    assert (
        headers['Content-Type'] == 'text/plain;charset=iso-8859-1'
    ), '#5 Content-Type header'
    assert (
        headers['X-Content-Type'] == 'text/plain;charset=iso-8859-1'
    ), '#5 response Content-Type'
    assert (
        headers['X-Character-Encoding'] == 'iso-8859-1'
    ), '#5 response charset'

    headers = client.get(url='/6')['headers']

    assert 'Content-Type' not in headers, '#6 no Content-Type header'
    assert 'X-Content-Type' not in headers, '#6 no response Content-Type'
    assert headers['X-Character-Encoding'] == 'utf-8', '#6 response charset'

    headers = client.get(url='/7')['headers']

    assert (
        headers['Content-Type'] == 'text/plain;charset=utf-8'
    ), '#7 Content-Type header'
    assert (
        headers['X-Content-Type'] == 'text/plain;charset=utf-8'
    ), '#7 response Content-Type'
    assert headers['X-Character-Encoding'] == 'utf-8', '#7 response charset'

    headers = client.get(url='/8')['headers']

    assert (
        headers['Content-Type'] == 'text/html;charset=utf-8'
    ), '#8 Content-Type header'
    assert (
        headers['X-Content-Type'] == 'text/html;charset=utf-8'
    ), '#8 response Content-Type'
    assert headers['X-Character-Encoding'] == 'utf-8', '#8 response charset'


def test_java_application_welcome_files():
    client.load('welcome_files')

    headers = client.get()['headers']

    resp = client.get(url='/dir1')

    assert resp['status'] == 302, 'dir redirect expected'

    resp = client.get(url='/dir1/')

    assert 'This is index.txt.' in resp['body'], 'dir1 index body'
    assert resp['headers']['X-TXT-Filter'] == '1', 'TXT Filter header'

    headers = client.get(url='/dir2/')['headers']

    assert headers['X-Unit-JSP'] == 'ok', 'JSP Ok header'
    assert headers['X-JSP-Filter'] == '1', 'JSP Filter header'

    headers = client.get(url='/dir3/')['headers']

    assert headers['X-App-Servlet'] == '1', 'URL pattern overrides welcome file'

    headers = client.get(url='/dir4/')['headers']

    assert 'X-App-Servlet' not in headers, 'Static welcome file served first'

    headers = client.get(url='/dir5/')['headers']

    assert (
        headers['X-App-Servlet'] == '1'
    ), 'Servlet for welcome file served when no static file found'


def test_java_application_request_listeners():
    client.load('request_listeners')

    headers = client.get(url='/test1')['headers']

    assert (
        headers['X-Request-Initialized'] == '/test1'
    ), 'request initialized event'
    assert headers['X-Request-Destroyed'] == '', 'request destroyed event'
    assert headers['X-Attr-Added'] == '', 'attribute added event'
    assert headers['X-Attr-Removed'] == '', 'attribute removed event'
    assert headers['X-Attr-Replaced'] == '', 'attribute replaced event'

    headers = client.get(url='/test2?var1=1')['headers']

    assert (
        headers['X-Request-Initialized'] == '/test2'
    ), 'request initialized event'
    assert headers['X-Request-Destroyed'] == '/test1', 'request destroyed event'
    assert headers['X-Attr-Added'] == 'var=1;', 'attribute added event'
    assert headers['X-Attr-Removed'] == 'var=1;', 'attribute removed event'
    assert headers['X-Attr-Replaced'] == '', 'attribute replaced event'

    headers = client.get(url='/test3?var1=1&var2=2')['headers']

    assert (
        headers['X-Request-Initialized'] == '/test3'
    ), 'request initialized event'
    assert headers['X-Request-Destroyed'] == '/test2', 'request destroyed event'
    assert headers['X-Attr-Added'] == 'var=1;', 'attribute added event'
    assert headers['X-Attr-Removed'] == 'var=2;', 'attribute removed event'
    assert headers['X-Attr-Replaced'] == 'var=1;', 'attribute replaced event'

    headers = client.get(url='/test4?var1=1&var2=2&var3=3')['headers']

    assert (
        headers['X-Request-Initialized'] == '/test4'
    ), 'request initialized event'
    assert headers['X-Request-Destroyed'] == '/test3', 'request destroyed event'
    assert headers['X-Attr-Added'] == 'var=1;', 'attribute added event'
    assert headers['X-Attr-Removed'] == '', 'attribute removed event'
    assert (
        headers['X-Attr-Replaced'] == 'var=1;var=2;'
    ), 'attribute replaced event'


def test_java_application_request_uri_forward():
    client.load('forward')

    resp = client.get(
        url='/fwd?uri=%2Fdata%2Ftest%3Furi%3Dnew_uri%26a%3D2%26b%3D3&a=1&c=4'
    )
    headers = resp['headers']

    assert headers['X-REQUEST-Id'] == 'fwd', 'initial request servlet mapping'
    assert (
        headers['X-Forward-To'] == '/data/test?uri=new_uri&a=2&b=3'
    ), 'forwarding triggered'
    assert (
        headers['X-REQUEST-Param-uri'] == '/data/test?uri=new_uri&a=2&b=3'
    ), 'original uri parameter'
    assert headers['X-REQUEST-Param-a'] == '1', 'original a parameter'
    assert headers['X-REQUEST-Param-c'] == '4', 'original c parameter'

    assert headers['X-FORWARD-Id'] == 'data', 'forward request servlet mapping'
    assert (
        headers['X-FORWARD-Request-URI'] == '/data/test'
    ), 'forward request uri'
    assert (
        headers['X-FORWARD-Servlet-Path'] == '/data'
    ), 'forward request servlet path'
    assert (
        headers['X-FORWARD-Path-Info'] == '/test'
    ), 'forward request path info'
    assert (
        headers['X-FORWARD-Query-String'] == 'uri=new_uri&a=2&b=3'
    ), 'forward request query string'
    assert (
        headers['X-FORWARD-Param-uri']
        == 'new_uri,/data/test?uri=new_uri&a=2&b=3'
    ), 'forward uri parameter'
    assert headers['X-FORWARD-Param-a'] == '2,1', 'forward a parameter'
    assert headers['X-FORWARD-Param-b'] == '3', 'forward b parameter'
    assert headers['X-FORWARD-Param-c'] == '4', 'forward c parameter'

    assert (
        headers['X-javax.servlet.forward.request_uri'] == '/fwd'
    ), 'original request uri'
    assert (
        headers['X-javax.servlet.forward.context_path'] == ''
    ), 'original request context path'
    assert (
        headers['X-javax.servlet.forward.servlet_path'] == '/fwd'
    ), 'original request servlet path'
    assert (
        headers['X-javax.servlet.forward.path_info'] == 'null'
    ), 'original request path info'
    assert (
        headers['X-javax.servlet.forward.query_string']
        == 'uri=%2Fdata%2Ftest%3Furi%3Dnew_uri%26a%3D2%26b%3D3&a=1&c=4'
    ), 'original request query'

    assert (
        'Before forwarding' not in resp['body']
    ), 'discarded data added before forward() call'
    assert (
        'X-After-Forwarding' not in headers
    ), 'cannot add headers after forward() call'
    assert (
        'After forwarding' not in resp['body']
    ), 'cannot add data after forward() call'


def test_java_application_named_dispatcher_forward():
    client.load('forward')

    resp = client.get(url='/fwd?disp=name&uri=data')
    headers = resp['headers']

    assert headers['X-REQUEST-Id'] == 'fwd', 'initial request servlet mapping'
    assert headers['X-Forward-To'] == 'data', 'forwarding triggered'

    assert headers['X-FORWARD-Id'] == 'data', 'forward request servlet mapping'
    assert headers['X-FORWARD-Request-URI'] == '/fwd', 'forward request uri'
    assert (
        headers['X-FORWARD-Servlet-Path'] == '/fwd'
    ), 'forward request servlet path'
    assert headers['X-FORWARD-Path-Info'] == 'null', 'forward request path info'
    assert (
        headers['X-FORWARD-Query-String'] == 'disp=name&uri=data'
    ), 'forward request query string'

    assert (
        headers['X-javax.servlet.forward.request_uri'] == 'null'
    ), 'original request uri'
    assert (
        headers['X-javax.servlet.forward.context_path'] == 'null'
    ), 'original request context path'
    assert (
        headers['X-javax.servlet.forward.servlet_path'] == 'null'
    ), 'original request servlet path'
    assert (
        headers['X-javax.servlet.forward.path_info'] == 'null'
    ), 'original request path info'
    assert (
        headers['X-javax.servlet.forward.query_string'] == 'null'
    ), 'original request query'

    assert (
        'Before forwarding' not in resp['body']
    ), 'discarded data added before forward() call'
    assert (
        'X-After-Forwarding' not in headers
    ), 'cannot add headers after forward() call'
    assert (
        'After forwarding' not in resp['body']
    ), 'cannot add data after forward() call'


def test_java_application_request_uri_include():
    client.load('include')

    resp = client.get(url='/inc?uri=/data/test')
    headers = resp['headers']
    body = resp['body']

    assert headers['X-REQUEST-Id'] == 'inc', 'initial request servlet mapping'
    assert headers['X-Include'] == '/data/test', 'including triggered'

    assert (
        'X-INCLUDE-Id' not in headers
    ), 'unable to add headers in include request'

    assert (
        'javax.servlet.include.request_uri:  /data/test' in body
    ), 'include request uri'
    # assert (
    #    'javax.servlet.include.context_path: ' in body
    # ) == True, 'include request context path'
    assert (
        'javax.servlet.include.servlet_path: /data' in body
    ), 'include request servlet path'
    assert (
        'javax.servlet.include.path_info:    /test' in body
    ), 'include request path info'
    assert (
        'javax.servlet.include.query_string: null' in body
    ), 'include request query'

    assert 'Before include' in body, 'preserve data added before include() call'
    assert (
        headers['X-After-Include'] == 'you-should-see-this'
    ), 'add headers after include() call'
    assert 'After include' in body, 'add data after include() call'


def test_java_application_named_dispatcher_include():
    client.load('include')

    resp = client.get(url='/inc?disp=name&uri=data')
    headers = resp['headers']
    body = resp['body']

    assert headers['X-REQUEST-Id'] == 'inc', 'initial request servlet mapping'
    assert headers['X-Include'] == 'data', 'including triggered'

    assert (
        'X-INCLUDE-Id' not in headers
    ), 'unable to add headers in include request'

    assert (
        'javax.servlet.include.request_uri:  null' in body
    ), 'include request uri'
    # assert (
    #    'javax.servlet.include.context_path: null' in body
    # ) == True, 'include request context path'
    assert (
        'javax.servlet.include.servlet_path: null' in body
    ), 'include request servlet path'
    assert (
        'javax.servlet.include.path_info:    null' in body
    ), 'include request path info'
    assert (
        'javax.servlet.include.query_string: null' in body
    ), 'include request query'

    assert 'Before include' in body, 'preserve data added before include() call'
    assert (
        headers['X-After-Include'] == 'you-should-see-this'
    ), 'add headers after include() call'
    assert 'After include' in body, 'add data after include() call'


def test_java_application_path_translation():
    client.load('path_translation')

    headers = client.get(url='/pt/test?path=/')['headers']

    assert headers['X-Servlet-Path'] == '/pt', 'matched servlet path'
    assert headers['X-Path-Info'] == '/test', 'the rest of the path'
    assert (
        headers['X-Path-Translated']
        == f"{headers['X-Real-Path']}{headers['X-Path-Info']}"
    ), 'translated path is the app root + path info'
    assert headers['X-Resource-Paths'].endswith(
        '/WEB-INF/, /index.html]'
    ), 'app root directory content'
    assert (
        headers['X-Resource-As-Stream'] == 'null'
    ), 'no resource stream for root path'

    headers = client.get(url='/test?path=/none')['headers']

    assert headers['X-Servlet-Path'] == '/test', 'matched whole path'
    assert (
        headers['X-Path-Info'] == 'null'
    ), 'the rest of the path is null, whole path matched'
    assert (
        headers['X-Path-Translated'] == 'null'
    ), 'translated path is null because path info is null'
    assert headers['X-Real-Path'].endswith('/none'), 'read path is not null'
    assert headers['X-Resource-Paths'] == 'null', 'no resource found'
    assert headers['X-Resource-As-Stream'] == 'null', 'no resource stream'


def test_java_application_query_string():
    client.load('query_string')

    assert (
        client.get(url='/?a=b')['headers']['X-Query-String'] == 'a=b'
    ), 'query string'


def test_java_application_query_empty():
    client.load('query_string')

    assert (
        client.get(url='/?')['headers']['X-Query-String'] == ''
    ), 'query string empty'


def test_java_application_query_absent():
    client.load('query_string')

    assert (
        client.get()['headers']['X-Query-String'] == 'null'
    ), 'query string absent'


def test_java_application_empty():
    client.load('empty')

    assert client.get()['status'] == 200, 'empty'


def test_java_application_keepalive_body():
    client.load('mirror')

    assert client.post()['status'] == 200, 'init'

    body = '0123456789' * 500
    (resp, sock) = client.post(
        headers={
            'Connection': 'keep-alive',
            'Content-Type': 'text/html',
            'Host': 'localhost',
        },
        start=True,
        body=body,
        read_timeout=1,
    )

    assert resp['body'] == body, 'keep-alive 1'

    body = '0123456789'
    resp = client.post(
        headers={
            'Connection': 'close',
            'Content-Type': 'text/html',
            'Host': 'localhost',
        },
        sock=sock,
        body=body,
    )

    assert resp['body'] == body, 'keep-alive 2'


def test_java_application_http_10():
    client.load('empty')

    assert client.get(http_10=True)['status'] == 200, 'HTTP 1.0'


def test_java_application_no_method():
    client.load('empty')

    assert client.post()['status'] == 405, 'no method'


def test_java_application_server_name():
    client.load('server_name')

    def headers(host):
        return client.get(headers={'Host': host, 'Connection': 'close'})[
            'headers'
        ]

    def server_name(host):
        return headers(host)['X-Server-Name']

    assert server_name('localhost') == 'localhost', 'plain host'
    assert server_name('localhost:8080') == 'localhost', 'port stripped'
    assert server_name('LocalHost') == 'localhost', 'lowercased'
    assert server_name('localhost.') == 'localhost', 'trailing dot stripped'
    assert server_name('[::1]') == '[::1]', 'ipv6 literal'
    assert server_name('[::1]:8080') == '[::1]', 'ipv6 literal with port'

    # the port comes from the listener, never from the Host field
    assert headers('[::1]:9999')['X-Server-Port'] == str(
        port_map.port(8080)
    ), 'server port'

    # HTTP/1.0 may omit Host.  The router substitutes "localhost" rather than
    # leaving the name empty, so that is what the servlet sees -- previously
    # this module fell back to the listener address instead.  Aligning with
    # every other module is the point of the change, not a side effect.
    resp = client.http(
        b'GET / HTTP/1.0\r\nConnection: close\r\n\r\n', raw=True
    )
    assert resp['status'] == 200, 'no host'
    assert resp['headers']['X-Server-Name'] == 'localhost', 'no host name'


def test_java_application_local_port(temp_dir):
    client.load('addresses')

    sock = f'{temp_dir}/sock'
    assert 'success' in client.conf(
        {
            "*:8080": {"pass": "applications/addresses"},
            "*:8081": {"pass": "applications/addresses"},
            f"unix:{sock}": {"pass": "applications/addresses"},
        },
        'listeners',
    )

    for port in (port_map.port(8080), port_map.port(8081)):
        headers = client.get(port=port)['headers']
        assert headers['X-Local-Port'] == headers['X-Server-Port']
        assert headers['X-Local-Port'] == str(port)
        assert headers['X-Local-Addr'] == '127.0.0.1'
        assert headers['X-Local-Name'] == '127.0.0.1'

    headers = client.get(sock_type='unix', addr=sock)['headers']
    assert headers['X-Local-Port'] == '0'
    assert headers['X-Local-Name'] == 'unix'


def test_java_application_remote_host(temp_dir):
    client.load('addresses')

    sock = f'{temp_dir}/sock'
    listener = {
        "pass": "applications/addresses",
        "forwarded": {
            "client_ip": "X-Forwarded-For",
            "source": ["127.0.0.1", "unix"],
        },
    }
    assert 'success' in client.conf(
        {"*:8080": listener, f"unix:{sock}": listener}, 'listeners'
    )

    def remote(xff=None, **kwargs):
        headers = {'Host': 'localhost', 'Connection': 'close'}
        if xff is not None:
            headers['X-Forwarded-For'] = xff

        headers = client.get(headers=headers, **kwargs)['headers']
        return headers['X-Remote-Addr'], headers['X-Remote-Host']

    assert remote() == ('127.0.0.1', '127.0.0.1')

    for addr in ('192.0.2.7', '2001:db8::7', '::1', '1:2:3:4:5:6:7:8'):
        assert remote(addr) == (addr, addr)

    assert remote(sock_type='unix', addr=sock) == ('unix:', 'unix')


def test_java_application_local_name_ipv6():
    client.load('addresses')

    assert 'success' in client.conf(
        {"[::1]:8080": {"pass": "applications/addresses"}}, 'listeners'
    )

    headers = client.get(sock_type='ipv6')['headers']

    assert headers['X-Local-Addr'] == '::1'
    assert headers['X-Local-Name'] == '::1'
    assert headers['X-Remote-Host'] == '::1'
    assert headers['X-Local-Port'] == str(port_map.port(8080))


def test_java_application_get_header():
    client.load('get_header')

    assert (
        client.get(
            headers={
                'X-Header': 'blah',
                'Content-Type': 'text/html',
                'Host': 'localhost',
                'Connection': 'close',
            }
        )['headers']['X-Reply']
        == 'blah'
    ), 'get header'


def test_java_application_header_bytes():
    client.load('header_bytes')

    def units(header, target):
        body = client.http(
            b'GET ' + target + b' HTTP/1.1\r\nHost: localhost\r\n'
            b'X-Header: ' + header + b'\r\nConnection: close\r\n\r\n',
            raw=True,
            encoding='latin-1',
        )['body']

        return dict(line.split('=', 1) for line in body.split())

    # Valid UTF-8 is decoded as UTF-8, a 4-byte character as a surrogate
    # pair.
    res = units('a\u043f\U0001f600'.encode(), b'/\xd0\xbf?\xd0\xbf')
    assert res['header'] == '61,43f,d83d,de00', 'utf-8 header'
    assert res['uri'] == '2f,43f', 'utf-8 uri'
    assert res['query'] == '43f', 'utf-8 query'

    # A response header value is read by its length, not up to a NUL.
    assert res['resp'] == '61,0,62', 'response header with nul'

    # Other bytes are decoded as ISO-8859-1, one char for each byte.
    res = units(b'a\xff\xd0b', b'/\xff?\xe9')
    assert res['header'] == '61,ff,d0,62', 'iso-8859-1 header'
    assert res['uri'] == '2f,ff', 'iso-8859-1 uri'
    assert res['query'] == 'e9', 'iso-8859-1 query'

    # If a byte is not valid UTF-8, the whole value is ISO-8859-1, also
    # the valid UTF-8 before it.
    res = units(b'a\xd0\xbf\xff', b'/')
    assert res['header'] == '61,d0,bf,ff', 'iso-8859-1 whole value'

    # An overlong NUL and an encoded surrogate are not valid UTF-8.
    res = units(b'\xc0\x80', b'/')
    assert res['header'] == 'c0,80', 'overlong nul'

    res = units(b'\xed\xa0\x80', b'/')
    assert res['header'] == 'ed,a0,80', 'surrogate'


def test_java_application_get_header_case():
    # getHeader("X-Header") must find the field in any case.  Each request
    # sends the name in a case that differs from the lookup name.
    client.load('get_header')

    for name in ['x-header', 'X-HEADER', 'x-HeAdEr']:
        resp = client.get(
            headers={
                name: 'blah',
                'Host': 'localhost',
                'Connection': 'close',
            }
        )

        assert resp['headers']['X-Reply'] == 'blah', f'get header {name}'


def test_java_application_get_headers_case():
    # getHeaders("X-Header") must give the values of the fields in all cases.
    client.load('get_headers')

    headers = client.get(
        headers={
            'X-Header': 'one',
            'x-header': 'two',
            'X-HEADER': 'three',
            'Host': 'localhost',
            'Connection': 'close',
        }
    )['headers']

    assert headers['X-Reply-0'] == 'one', 'get headers case 0'
    assert headers['X-Reply-1'] == 'two', 'get headers case 1'
    assert headers['X-Reply-2'] == 'three', 'get headers case 2'


def test_java_application_get_header_empty():
    client.load('get_header')

    assert 'X-Reply' not in client.get()['headers'], 'get header empty'


def test_java_application_get_headers():
    client.load('get_headers')

    headers = client.get(
        headers={
            'X-Header': ['blah', 'blah'],
            'Content-Type': 'text/html',
            'Host': 'localhost',
            'Connection': 'close',
        }
    )['headers']

    assert headers['X-Reply-0'] == 'blah', 'get headers'
    assert headers['X-Reply-1'] == 'blah', 'get headers 2'


def test_java_application_many_headers():
    client.load('get_headers')

    value = '0123456789' * 10

    headers = client.get(
        headers={
            'X-Header': [value] * 100,
            'Content-Type': 'text/html',
            'Host': 'localhost',
            'Connection': 'close',
        }
    )['headers']

    for i in range(0, 99):
        assert headers[f'X-Reply-{i}'] == value, 'many headers'


def test_java_application_get_headers_empty():
    client.load('get_headers')

    assert 'X-Reply-0' not in client.get()['headers'], 'get headers empty'


def test_java_application_get_header_names():
    client.load('get_header_names')

    headers = client.get()['headers']

    assert re.search(
        r'(?:Host|Connection)', headers['X-Reply-0']
    ), 'get header names'
    assert re.search(
        r'(?:Host|Connection)', headers['X-Reply-1']
    ), 'get header names 2'
    assert (
        headers['X-Reply-0'] != headers['X-Reply-1']
    ), 'get header names not equal'


def test_java_application_get_header_names_each():
    client.load('get_header_names')

    def names(**kwargs):
        headers = client.get(
            headers={'Host': 'localhost', 'Connection': 'close', **kwargs}
        )['headers']

        return [
            headers[f'X-Reply-{i}'].lower()
            for i in range(len(headers))
            if f'X-Reply-{i}' in headers
        ]

    base = ['host', 'connection']

    assert names(**{'x-aba': '1', 'x-aar': '2'}) == base + ['x-aba', 'x-aar']
    assert names(**{'x-aar': '1', 'x-aba': '2'}) == base + ['x-aar', 'x-aba']

    # The same name gives one element, also when the case differs.
    assert names(**{'X-Same': ['1', '2'], 'x-same': '3'}) == base + ['x-same']


def test_java_application_response_headers():
    client.load('response_headers')

    headers = client.get()['headers']

    # What the application reads back is what the client gets.
    for name in ('X-Short', 'X-Long', 'X-Apart'):
        sent = headers[name]
        sent = sent if isinstance(sent, list) else [sent]

        assert headers[f'Values-{name}'] == ','.join(sent), name

    assert headers['X-Short'] == '3'
    assert headers['X-Long'] == '33'
    assert headers['X-Apart'] == ['1', '2']

    assert 'X-Removed' not in headers
    assert headers['Values-X-Removed'] == ''

    assert headers['Names'] == 'X-Short,X-Apart,X-Long,X-Case,X-Between'


def test_java_application_log(findall, wait_for_record):
    client.load('log')

    assert client.get()['status'] == 200

    assert wait_for_record(r'ASCII text, end') is not None
    assert (
        wait_for_record(r'Текст не из ASCII, конец') is not None
    )
    assert wait_for_record(r'Request.isUserInRole: роль, конец') is not None

    assert len(findall(r'Request.login: user-name$')) == 1
    assert len(findall(r'Request.login: WARNING: .* is deprecated, in 1.38 ')) == 1
    assert len(findall(r'second-argument')) == 0

    assert len(findall(r'failed to send redirect: .* at index 15$')) == 1

    # A debug build traces the calls of the application.
    assert len(findall(r'^(?!.*\[debug\]).*/link\?value=')) == 0


def test_java_application_header_int():
    client.load('header_int')

    headers = client.get(
        headers={
            'X-Header': '2',
            'Content-Type': 'text/html',
            'Host': 'localhost',
            'Connection': 'close',
        }
    )['headers']

    assert headers['X-Set-Int'] == '1', 'set int header'
    assert headers['X-Get-Int'] == '2', 'get int header'


def test_java_application_header_date():
    client.load('header_date')

    date = 'Fri, 15 Mar 2019 14:45:34 GMT'

    headers = client.get(
        headers={
            'X-Header': date,
            'Content-Type': 'text/html',
            'Host': 'localhost',
            'Connection': 'close',
        }
    )['headers']

    assert (
        headers['X-Set-Date'] == 'Thu, 01 Jan 1970 00:00:01 GMT'
    ), 'set date header'
    assert headers['X-Get-Date'] == date, 'get date header'


def test_java_application_multipart(search_in_file, temp_dir):
    client.load('multipart')

    reldst = '/uploads'
    fulldst = f'{temp_dir}{reldst}'
    Path(fulldst).mkdir(parents=True)
    public_dir(fulldst)

    fields = {
        'file': {
            'filename': 'sample.txt',
            'type': 'text/plain',
            'data': io.StringIO('Data from sample file'),
        },
        'destination': fulldst,
        'upload': 'Upload',
    }

    encoded, content_type = client.multipart_encode(fields)

    preamble = 'Preamble. Should be ignored.'
    epilogue = 'Epilogue. Should be ignored.'
    body = f'{preamble}\r\n{encoded.decode()}\r\n{epilogue}'

    resp = client.post(
        headers={
            'Content-Type': content_type,
            'Host': 'localhost',
            'Connection': 'close',
        },
        body=body,
    )

    assert resp['status'] == 200, 'multipart status'
    assert re.search(r'sample\.txt created', resp['body']), 'multipart body'
    assert (
        search_in_file(r'^Data from sample file$', name=f'{reldst}/sample.txt')
        is not None
    ), 'file created'


def test_java_application_threads():
    client.load('threads')

    assert 'success' in client.conf(
        '4', 'applications/threads/threads'
    ), 'configure 4 threads'

    socks = []

    for _ in range(4):
        sock = client.get(
            headers={
                'Host': 'localhost',
                'X-Delay': '2',
                'Connection': 'close',
            },
            no_recv=True,
        )

        socks.append(sock)

        time.sleep(0.25)  # required to avoid greedy request reading

    threads = set()

    for sock in socks:
        resp = client.recvall(sock).decode('utf-8')

        client.log_in(resp)

        resp = client._resp_to_dict(resp)

        assert resp['status'] == 200, 'status'

        threads.add(resp['headers']['X-Thread'])

        sock.close()

    assert len(socks) == len(threads), 'threads differs'


def test_java_application_threads_stack():
    # musl gives a thread 128K of stack, and the JVM keeps most of it as
    # guard zones: a worker thread answered 500 with a StackOverflowError.

    client.load('threads')

    assert 'success' in client.conf(
        '4', 'applications/threads/threads'
    ), 'configure 4 threads'

    socks = []

    for _ in range(4):
        sock = client.get(
            headers={
                'Host': 'localhost',
                'X-Delay': '2',
                'X-Depth': '2000',
                'Connection': 'close',
            },
            no_recv=True,
        )

        socks.append(sock)

        time.sleep(0.25)  # required to avoid greedy request reading

    threads = set()

    for sock in socks:
        resp = client._resp_to_dict(client.recvall(sock).decode('utf-8'))
        sock.close()

        assert resp['status'] == 200, 'status'

        threads.add(resp['headers']['X-Thread'])

    assert len(threads) == len(socks), 'every thread'


def test_java_input_readline_bounds():
    client.load('input_readline_bounds')

    # The app calls ServletInputStream.readLine(buf, 0, 1000) into an 8-byte
    # buffer. The native readLine must reject the out-of-bounds (off, len)
    # (IllegalStateException) instead of writing past the array; the worker
    # must stay alive to serve the follow-up request.
    resp = client.post(
        headers={'Host': 'localhost', 'Connection': 'close'},
        body='0123456789',
    )
    assert resp['status'] == 200, f'status: {resp}'
    assert resp['body'] == 'rejected', f'bad readLine bounds not rejected: {resp}'

    # Worker survived the guarded call.
    assert (
        client.post(
            headers={'Host': 'localhost', 'Connection': 'close'}, body='x'
        )['status']
        == 200
    ), 'worker survived'


@pytest.mark.parametrize('buffer_size', [1024, 16])
def test_java_input_skip(buffer_size):
    # With the small buffer the body is in a file, not in shared memory.
    client.load('input_skip')

    assert 'success' in client.conf(
        {'http': {'body_buffer_size': buffer_size}}, 'settings'
    )

    body = '0123456789' * 8

    def check(skip, skipped):
        resp = client.post(
            headers={
                'Host': 'localhost',
                'X-Skip': str(skip),
                'Connection': 'close',
            },
            body=body,
        )

        assert resp['status'] == 200, f'status {skip}'
        assert resp['headers']['X-Skipped'] == str(skipped), f'skipped {skip}'
        assert resp['body'] == body[skipped:], f'body {skip}'

    check(5, 5)
    check(79, 79)
    check(80, 80)
    check(1000, 80)
    check(0, 0)
    check(-1, 0)


def test_java_upgrade_error():
    client.load('upgrade_error', processes=1)

    # The service() call fails after the upgrade, and the client gets a 500.
    # The request must end: the router sends no frames and no close for it.
    resp = client.get(url='/error')
    assert resp['status'] == 500, 'error status'
    assert 'after upgrade' in resp['body'], 'error body'

    for _ in range(50):
        active = client.conf_get(
            '/status/applications/upgrade_error/requests/active'
        )
        if active == 0:
            break

        time.sleep(0.1)

    assert active == 0, 'no active requests'


def test_java_quit_body_pending(skip_alert, unit_pid, wait_for_record):
    # The application gets the headers of a request and then QUIT, but no body.
    # libunit calls the close handler for the request, which the request
    # handler has not seen.
    skip_alert(r'.*')

    client.load('threads', processes=1)

    assert 'success' in client.conf(
        {'http': {'body_buffer_size': 16}}, 'settings'
    )
    assert client.get()['status'] == 200, 'init'

    ps = subprocess.check_output(
        ['ps', 'ax', '-o', 'pid=', '-o', 'ppid=', '-o', 'args=']
    ).decode()

    def child(ppid, name):
        m = re.search(fr'^\s*(\d+)\s+{ppid}\s+unit: {name}', ps, re.M)
        assert m is not None, name
        return int(m.group(1))

    def stop(pid):
        # A process with several threads still runs for a moment after kill().
        os.kill(pid, signal.SIGSTOP)

        for _ in range(100):
            try:
                states = {
                    stat.read_text().rpartition(')')[2].split()[0]
                    for stat in Path(f'/proc/{pid}/task').glob('*/stat')
                }

                if states == {'T'}:
                    return

            except (FileNotFoundError, ProcessLookupError):
                pass  # A thread has just exited.

            time.sleep(0.05)

        pytest.fail(f'process {pid} did not stop')

    router = child(unit_pid, 'router')
    prototype = child(unit_pid, '"threads" prototype')
    app = child(prototype, '"threads" application')

    # The router queues both requests while the application is stopped.
    try:
        stop(app)

        socks = [
            client.post(
                headers={'Host': 'localhost', 'Connection': 'close'},
                body='0123456789' * 8,
                no_recv=True,
            )
        ]

        # Different threads of the router can serve the two connections, and
        # the application must read this request first.
        time.sleep(0.3)

        socks.append(
            client.get(
                headers={
                    'Host': 'localhost',
                    'X-Delay': '2',
                    'Connection': 'close',
                },
                no_recv=True,
            )
        )
        time.sleep(0.3)

        # The router does not run any more, so it does not send the body.
        stop(router)
        os.kill(app, signal.SIGCONT)
        time.sleep(0.7)

        os.kill(prototype, signal.SIGTERM)

        assert (
            wait_for_record(r'active request on ctx quit') is not None
        ), 'the request is active'

        # The application exits after the slow request.
        for _ in range(50):
            if not Path(f'/proc/{app}').exists():
                break

            time.sleep(0.1)

    finally:
        os.kill(router, signal.SIGCONT)

        if Path(f'/proc/{app}').exists():
            os.kill(app, signal.SIGCONT)

    for sock in socks:
        sock.close()

    assert (
        wait_for_record(fr'process {app} exited on signal', wait=10) is None
    ), 'the application did not crash'


def test_java_cstring_nul():
    # "webapp" (required) and "unit_jars" are consumed as NUL-terminated C
    # strings; an embedded NUL (survives JSON parsing) or an empty value must
    # be rejected at validation.  "spare": 0 exercises validation without
    # spawning (so a non-existent webapp path is not realpath-checked here).
    def conf_app(extra):
        base = {
            "type": client.get_application_type(),
            "processes": {"spare": 0},
            "webapp": f'{option.temp_dir}/java',
        }
        return client.conf({"app": {**base, **extra}}, 'applications')

    resp = conf_app({"webapp": "/x\0y"})
    assert 'null character' in resp.get('detail', ''), 'webapp nul'

    resp = conf_app({"webapp": ""})
    assert 'must not be empty' in resp.get('detail', ''), 'webapp empty'

    resp = conf_app({"unit_jars": "/x\0y"})
    assert 'null character' in resp.get('detail', ''), 'unit_jars nul'

    resp = conf_app({"unit_jars": ""})
    assert 'must not be empty' in resp.get('detail', ''), 'unit_jars empty'


def test_java_application_static_slash_after_file():
    client.load('welcome_files')

    resp = client.get(url='/dir1/index.txt')

    assert resp['status'] == 200, 'file'
    assert resp['headers']['X-TXT-Filter'] == '1', 'file filter'

    assert client.get(url='/dir1/')['status'] == 200, 'directory'
    assert client.get(url='/dir3/index.txt')['headers']['X-App-Servlet'] == '1'

    # A slash after a file name names a directory that does not exist.
    for url in ['/dir1/index.txt/', '/dir3/index.txt/', '/dir1/index.txt//']:
        resp = client.get(url=url)

        assert resp['status'] == 404, url
        assert 'This is index.txt.' not in resp['body'], f'{url} body'
        assert 'never' not in resp['body'], f'{url} mapped body'


def test_java_application_jsp_slash_after_file():
    client.load('jsp')

    assert client.get(url='/index.jsp')['headers']['X-Unit-JSP'] == 'ok'

    for url in ['/index.jsp/', '/index.jsp//']:
        resp = client.get(url=url)

        assert resp['status'] == 404, url
        assert '<%' not in resp['body'], f'{url} body'


def test_java_application_path_resolved_protected(temp_dir):
    client.load('welcome_files')

    Path(f'{temp_dir}/java/META-INF').mkdir(parents=True, exist_ok=True)
    Path(f'{temp_dir}/java/META-INF/page.txt').write_text('text\n')

    assert client.get(url='/WEB-INF/web.xml')['status'] == 404, 'direct'
    assert client.get(url='/META-INF/')['status'] == 404, 'direct dir'
    assert client.get(url='/META-INF/page.txt')['status'] == 404, 'direct 2'

    for url in [
        '/./WEB-INF/web.xml',
        '/%2e/WEB-INF/web.xml',
        '/%2E/WEB-INF/web.xml',
        '/.//WEB-INF/web.xml',
        '//WEB-INF/web.xml',
        '/dir1/../WEB-INF/web.xml',
        '/dir1/%2e%2e/WEB-INF/web.xml',
        '/dir1/./../WEB-INF/web.xml',
        '/./WEB-INF/',
        '/./WEB-INF',
        '/./META-INF/',
        '/./META-INF/page.txt',
        '/dir1/../META-INF/page.txt',
        '/.%2fWEB-INF/web.xml',
        '/dir1%2f..%2fWEB-INF/web.xml',
        '/dir1%2F%2E%2E%2FMETA-INF/page.txt',
    ]:
        assert client.get(url=url)['status'] == 404, url


def test_java_application_path_resolved_mapping():
    client.load('welcome_files')

    for url in [
        '/./dir3/index.txt',
        '/%2e/dir3/index.txt',
        '/.//dir3/index.txt',
        '/dir3//index.txt',
        '/dir1/../dir3/index.txt',
    ]:
        resp = client.get(url=url)

        assert resp['status'] == 200, url
        assert resp['headers'].get('X-App-Servlet') == '1', url

    resp = client.get(url='/./dir1/index.txt')

    assert resp['status'] == 200, 'static file'
    assert 'This is index.txt.' in resp['body'], 'static file body'

    resp = client.get(url='/./dir1/')

    assert resp['status'] == 200, 'welcome file'
    assert 'This is index.txt.' in resp['body'], 'welcome file body'


def test_java_application_path_resolved_path_info():
    client.load('url_pattern')

    headers = client.get(url='/foo/./bar/index.html')['headers']

    assert headers['X-Id'] == 'servlet1', 'dot servlet'
    assert headers['X-Request-URI'] == '/foo/./bar/index.html', 'dot uri'
    assert headers['X-Servlet-Path'] == '/foo/bar', 'dot servlet path'
    assert headers['X-Path-Info'] == '/index.html', 'dot path info'

    headers = client.get(url='/foo//bar/index.html')['headers']

    assert headers['X-Id'] == 'servlet1', 'slash servlet'
    assert headers['X-Request-URI'] == '/foo//bar/index.html', 'slash uri'
    assert headers['X-Servlet-Path'] == '/foo/bar', 'slash servlet path'
    assert headers['X-Path-Info'] == '/index.html', 'slash path info'

    headers = client.get(url='/baz/../catalog')['headers']

    assert headers['X-Id'] == 'servlet3', 'dots servlet'
    assert headers['X-Request-URI'] == '/baz/../catalog', 'dots uri'
    assert headers['X-Servlet-Path'] == '/catalog', 'dots servlet path'
    assert headers['X-Path-Info'] == 'null', 'dots path info'


def test_java_application_path_resolved_encoded_slash():
    client.load('welcome_files')

    resp = client.get(url='/dir1%2findex.txt')

    assert resp['status'] == 200, 'encoded slash'
    assert 'This is index.txt.' in resp['body'], 'encoded slash body'

    resp = client.get(url='/dir1%2f..%2fdir3/index.txt')

    assert resp['status'] == 200, 'mapped path'
    assert resp['headers'].get('X-App-Servlet') == '1', 'mapped path servlet'

    resp = client.get(url='/dir1/index.txt%2f')

    assert resp['status'] == 404, 'file name, encoded slash'
    assert 'This is index.txt.' not in resp['body'], 'file name body'

    client.load('url_pattern')

    headers = client.get(url='/foo/bar/a%2fb')['headers']

    assert headers['X-Id'] == 'servlet1', 'path info servlet'
    assert headers['X-Request-URI'] == '/foo/bar/a%2fb', 'path info uri'
    assert headers['X-Servlet-Path'] == '/foo/bar', 'path info servlet path'
    assert headers['X-Path-Info'] == '/a/b', 'path info'


def test_java_application_path_resolved_invalid():
    client.load('welcome_files')

    for url in ['/dir1\\index.txt', '/dir1/index.txt|', '/{dir1}/']:
        resp = client.get(url=url)

        assert resp['status'] == 400, url
        assert 'Exception' not in resp['body'], f'{url} body'


def test_java_application_path_resolved_filter():
    client.load('filter_prefix')

    assert client.get(url='/pub/index.txt')['status'] == 200, 'public'

    for url in [
        '/admin/index.txt',
        '/./admin/index.txt',
        '/%2e/admin/index.txt',
        '/.//admin/index.txt',
        '//admin/index.txt',
        '/pub/../admin/index.txt',
        '/admin/./index.txt',
        '/admin//index.txt',
    ]:
        assert client.get(url=url)['status'] == 403, url


def test_java_application_protected_jsp(temp_dir):
    client.load('jsp')

    for d in ['WEB-INF', 'META-INF', 'web-inf']:
        Path(f'{temp_dir}/java/{d}').mkdir(parents=True, exist_ok=True)
        Path(f'{temp_dir}/java/{d}/page.jsp').write_text(
            '<% response.setHeader("X-Page", "1"); %>page\n'
        )

    assert client.get(url='/index.jsp')['headers']['X-Unit-JSP'] == 'ok'

    for url in [
        '/WEB-INF/page.jsp',
        '/META-INF/page.jsp',
        '/./WEB-INF/page.jsp',
        '/web-inf/page.jsp',
    ]:
        resp = client.get(url=url)

        assert resp['status'] == 404, url
        assert 'X-Page' not in resp['headers'], url


def test_java_application_protected_case(temp_dir):
    client.load('welcome_files')

    for d in ['web-inf', 'Meta-Inf']:
        Path(f'{temp_dir}/java/{d}').mkdir(parents=True, exist_ok=True)
        Path(f'{temp_dir}/java/{d}/index.txt').write_text('text\n')

        assert client.get(url=f'/{d}/index.txt')['status'] == 404, d
        assert client.get(url=f'/{d}/')['status'] == 404, f'{d} dir'


def test_java_application_protected_dispatch():
    client.load('forward')

    resp = client.get(url='/WEB-INF/index.html')

    assert resp['status'] == 404, 'servlet below WEB-INF'
    assert 'X-REQUEST-Id' not in resp['headers'], 'servlet did not run'

    headers = client.get(url='/fwd?uri=/WEB-INF/index.html')['headers']

    assert headers['X-FORWARD-Id'] == 'data', 'forward to servlet'
    assert (
        headers['X-FORWARD-Servlet-Path'] == '/WEB-INF/index.html'
    ), 'forward servlet path'

    resp = client.get(url='/fwd?uri=/WEB-INF/web.xml')

    assert resp['status'] == 200, 'forward to static file'
    assert 'X-Exception' not in resp['headers'], 'forward no exception'

    client.load('include')

    resp = client.get(url='/WEB-INF/index.html')

    assert resp['status'] == 404, 'include servlet below WEB-INF'

    body = client.get(url='/inc?uri=/WEB-INF/index.html')['body']

    assert (
        'javax.servlet.include.servlet_path: /WEB-INF/index.html' in body
    ), 'include of servlet'


def test_java_application_path_resolved_dispatch_relative(temp_dir):
    client.load('dispatch_relative')

    Path(f'{temp_dir}/java/WEB-INF/page.txt').write_text('protected\n')

    for url in ['/', '/WEB-INF/..', '/WEB-INF/%2e%2e', '/?m=include']:
        resp = client.get(url=url)

        assert resp['status'] == 200, url
        assert 'This is the root page.txt.' in resp['body'], url
        assert 'protected' not in resp['body'], f'{url} body'

    resp = client.get(url='/WEB-INF/..?m=include')

    assert 'This is the root page.txt.' in resp['body'], 'include'
    assert 'protected' not in resp['body'], 'include body'


def test_java_application_protected_error_page(temp_dir):
    client.load('error_page')

    Path(f'{temp_dir}/java/web-inf').mkdir(parents=True, exist_ok=True)
    Path(f'{temp_dir}/java/web-inf/page.txt').write_text('text\n')

    assert 'This is index.txt.' in client.get(url='/index.txt')['body']

    for url in [
        '/none.txt',
        '/WEB-INF/web.xml',
        '/./WEB-INF/web.xml',
        '/web-inf/page.txt',
    ]:
        resp = client.get(url=url)

        assert resp['status'] == 404, url
        assert 'This is the error page for 404.' in resp['body'], url


def test_java_application_path_resolved_context_path(temp_dir):
    client.load('welcome_files')

    Path(f'{temp_dir}/outside.txt').write_text('outside\n')

    assert 'success' in client.conf(
        '["-Dnginx.unit.context.path=/ctx"]',
        'applications/welcome_files/options',
    ), 'context path'

    resp = client.get(url='/ctx/dir1/index.txt')

    assert resp['status'] == 200, 'inside'
    assert 'This is index.txt.' in resp['body'], 'inside body'

    assert client.get(url='/ctx/WEB-INF/web.xml')['status'] == 404, 'direct'

    for url in [
        '/ctx/../outside.txt',
        '/ctx/%2e%2e/outside.txt',
        '/ctx/../',
        '/ctx/./WEB-INF/web.xml',
        '/ctx/dir1/../WEB-INF/web.xml',
    ]:
        assert client.get(url=url)['status'] == 404, url


def test_java_application_path_resolved_above_root(temp_dir):
    client.load('welcome_files')

    Path(f'{temp_dir}/outside.txt').write_text('above-root-marker\n')

    assert client.get(url='/dir1/index.txt')['status'] == 200, 'inside'

    # No context path is set.  The first segment after "//" must not let
    # the ".." segment leave the application directory.

    resp = client.get(url='//x/../outside.txt')

    assert resp['status'] == 404, 'above the root'
    assert 'above-root-marker' not in resp['body'], 'above the root body'
