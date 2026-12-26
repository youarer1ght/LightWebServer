#!/usr/bin/env python3
"""Comprehensive integration & regression test suite for LightWebServer v2.0."""

import concurrent.futures
import os
import signal
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SERVER_BIN = ROOT / "server"
HOST = "127.0.0.1"
PORT = 16025
TIMEOUT_PORT = 16026
SIGTERM_PORT = 16027


def wait_port_ready(host: str, port: int, timeout: float = 5.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection((host, port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"Server did not start listening on {host}:{port}")


def start_server(port: int, extra_env=None, workers: int = 4) -> subprocess.Popen:
    env = os.environ.copy()
    if extra_env:
        env.update(extra_env)
    proc = subprocess.Popen(
        [str(SERVER_BIN), "test_srv", HOST, str(port), str(workers)],
        cwd=str(ROOT),
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        env=env,
    )
    wait_port_ready(HOST, port)
    return proc


def recv_http_response(sock: socket.socket, head_only: bool = False):
    """Read a single HTTP/1.1 response respecting Content-Length (supports Keep-Alive)."""
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = sock.recv(65536)
        if not chunk:
            break
        buf += chunk
    if b"\r\n\r\n" not in buf:
        return None, {}, b"", b""

    header_raw, rest = buf.split(b"\r\n\r\n", 1)
    lines = header_raw.decode("iso-8859-1").split("\r\n")
    status_line = lines[0]
    headers = {}
    for line in lines[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            headers[k.strip().lower()] = v.strip()

    if head_only:
        return status_line, headers, b"", rest

    content_length = int(headers.get("content-length", "0"))
    body = rest
    while len(body) < content_length:
        chunk = sock.recv(65536)
        if not chunk:
            break
        body += chunk

    extra = body[content_length:]
    body = body[:content_length]
    return status_line, headers, body, extra


def single_request(port: int, raw: bytes, head_only: bool = False):
    with socket.create_connection((HOST, port), timeout=5.0) as s:
        s.settimeout(5.0)
        s.sendall(raw)
        status, headers, body, _ = recv_http_response(s, head_only=head_only)
        return status, headers, body


def run_all_tests() -> None:
    expected_html = (ROOT / "assets/html/test.html").read_bytes()
    expected_jpg = (ROOT / "assets/img/logo.jpg").read_bytes()
    expected_txt = (ROOT / "assets/txt/test.txt").read_bytes()

    results = []

    def record(name: str, ok: bool, detail: str):
        tag = "PASS" if ok else "FAIL"
        print(f"[{tag}] {name}: {detail}")
        results.append((name, ok, detail))
        if not ok:
            raise AssertionError(f"{name} failed: {detail}")

    proc = start_server(PORT, workers=4)
    try:
        # T1: GET /
        st, hdrs, body = single_request(
            PORT, b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
        )
        record(
            "T1 GET / (sendfile HTML)",
            st == "HTTP/1.1 200 OK" and body == expected_html and hdrs.get("connection") == "close",
            f"status={st}, len={len(body)}/{len(expected_html)}",
        )

        # T2: GET /assets/logo.jpg
        st, hdrs, body = single_request(
            PORT, b"GET /assets/logo.jpg HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
        )
        record(
            "T2 GET /assets/logo.jpg (sendfile binary)",
            st == "HTTP/1.1 200 OK" and body == expected_jpg and hdrs.get("content-type") == "image/jpeg",
            f"status={st}, len={len(body)}/{len(expected_jpg)}",
        )

        # T3: Routing consistency (GET /post -> 404, GET /dopost -> 405)
        st_post, _, _ = single_request(
            PORT, b"GET /post HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
        )
        st_dopost, hdrs_dopost, _ = single_request(
            PORT, b"GET /dopost HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
        )
        record(
            "T3 Routing (/post=404, GET /dopost=405)",
            st_post == "HTTP/1.1 404 Not Found"
            and st_dopost == "HTTP/1.1 405 Method Not Allowed"
            and hdrs_dopost.get("allow") == "POST",
            f"/post={st_post}, /dopost={st_dopost}, Allow={hdrs_dopost.get('allow')}",
        )

        # T4: POST /dopost valid, invalid, missing params
        b_ok = b"login=admin&pass=changeme"
        st_ok, _, body_ok = single_request(
            PORT,
            f"POST /dopost HTTP/1.1\r\nHost: localhost\r\nContent-Length: {len(b_ok)}\r\nConnection: close\r\n\r\n".encode()
            + b_ok,
        )
        b_bad = b"login=admin&pass=wrongpass"
        st_bad, _, _ = single_request(
            PORT,
            f"POST /dopost HTTP/1.1\r\nHost: localhost\r\nContent-Length: {len(b_bad)}\r\nConnection: close\r\n\r\n".encode()
            + b_bad,
        )
        b_missing = b"login=admin"
        st_miss, _, _ = single_request(
            PORT,
            f"POST /dopost HTTP/1.1\r\nHost: localhost\r\nContent-Length: {len(b_missing)}\r\nConnection: close\r\n\r\n".encode()
            + b_missing,
        )
        record(
            "T4 POST /dopost auth (200/403/400)",
            st_ok == "HTTP/1.1 200 OK"
            and b"Login Success" in body_ok
            and st_bad == "HTTP/1.1 403 Forbidden"
            and st_miss == "HTTP/1.1 400 Bad Request",
            f"ok={st_ok}, bad={st_bad}, miss={st_miss}",
        )

        # T5: Lowercase content-length + URL-encoded form values
        b_enc = b"login=%61%64%6d%69%6e&pass=%63%68%61%6e%67%65%6d%65"
        st, _, body = single_request(
            PORT,
            f"POST /dopost HTTP/1.1\r\nHost: localhost\r\ncontent-length: {len(b_enc)}\r\nConnection: close\r\n\r\n".encode()
            + b_enc,
        )
        record(
            "T5 Case-insensitive content-length + URL decode",
            st == "HTTP/1.1 200 OK" and b"Login Success" in body,
            f"status={st}",
        )

        # T6: Fragmented POST (headers, 100ms, body part 1, 50ms, body part 2)
        with socket.create_connection((HOST, PORT), timeout=5.0) as s:
            s.settimeout(5.0)
            s.sendall(
                f"POST /dopost HTTP/1.1\r\nHost: localhost\r\nContent-Length: {len(b_ok)}\r\nConnection: close\r\n\r\n".encode()
            )
            time.sleep(0.1)
            s.sendall(b_ok[:10])
            time.sleep(0.05)
            s.sendall(b_ok[10:])
            st, _, body, _ = recv_http_response(s)
        record(
            "T6 Fragmented POST across 3 TCP packets",
            st == "HTTP/1.1 200 OK" and b"Login Success" in body,
            f"status={st}",
        )

        # T7: HTTP/1.1 Keep-Alive connection reuse (5 requests on 1 socket + HEAD + query string)
        with socket.create_connection((HOST, PORT), timeout=5.0) as s:
            s.settimeout(5.0)
            s.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
            st1, h1, bd1, _ = recv_http_response(s)

            s.sendall(b"GET /info/server HTTP/1.1\r\nHost: localhost\r\n\r\n")
            st2, h2, bd2, _ = recv_http_response(s)

            s.sendall(b"HEAD /assets/logo.jpg HTTP/1.1\r\nHost: localhost\r\n\r\n")
            st3, h3, bd3, _ = recv_http_response(s, head_only=True)

            s.sendall(
                f"POST /dopost HTTP/1.1\r\nHost: localhost\r\nContent-Length: {len(b_ok)}\r\n\r\n".encode()
                + b_ok
            )
            st4, h4, bd4, _ = recv_http_response(s)

            s.sendall(b"GET /index.html?v=2&debug=1 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
            st5, h5, bd5, _ = recv_http_response(s)

        ka_ok = (
            st1 == "HTTP/1.1 200 OK" and bd1 == expected_html and h1.get("connection") == "keep-alive"
            and st2 == "HTTP/1.1 200 OK" and bd2 == expected_txt and h2.get("connection") == "keep-alive"
            and st3 == "HTTP/1.1 200 OK" and int(h3.get("content-length", "0")) == len(expected_jpg) and len(bd3) == 0
            and st4 == "HTTP/1.1 200 OK" and b"Login Success" in bd4
            and st5 == "HTTP/1.1 200 OK" and bd5 == expected_html and h5.get("connection") == "close"
        )
        record(
            "T7 Keep-Alive (5 reqs/1 sock + HEAD + query)",
            ka_ok,
            f"statuses={[st1, st2, st3, st4, st5]}, HEAD_len={h3.get('content-length')}",
        )

        # T8: HTTP/1.1 Pipelining (2 requests in 1 sendall)
        with socket.create_connection((HOST, PORT), timeout=5.0) as s:
            s.settimeout(5.0)
            pipelined = (
                b"GET /info/server HTTP/1.1\r\nHost: localhost\r\n\r\n"
                b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
            )
            s.sendall(pipelined)
            st1, h1, bd1, extra = recv_http_response(s)
            # Parse second response (may already start in `extra`)
            buf = extra
            while b"\r\n\r\n" not in buf:
                chunk = s.recv(65536)
                if not chunk:
                    break
                buf += chunk
            hdr_raw, rest = buf.split(b"\r\n\r\n", 1)
            lines = hdr_raw.decode("iso-8859-1").split("\r\n")
            st2 = lines[0]
            h2 = dict(line.split(":", 1) for line in lines[1:] if ":" in line)
            cl2 = int({k.strip().lower(): v.strip() for k, v in h2.items()}.get("content-length", "0"))
            bd2 = rest
            while len(bd2) < cl2:
                chunk = s.recv(65536)
                if not chunk:
                    break
                bd2 += chunk
            bd2 = bd2[:cl2]
        record(
            "T8 HTTP/1.1 Pipelining (2 reqs in 1 packet)",
            st1 == "HTTP/1.1 200 OK" and bd1 == expected_txt and st2 == "HTTP/1.1 200 OK" and bd2 == expected_html,
            f"st1={st1}, st2={st2}",
        )

        # T9: Protocol / security edge cases
        st_neg, _, _ = single_request(
            PORT, b"POST /dopost HTTP/1.1\r\nHost: localhost\r\nContent-Length: -5\r\n\r\n"
        )
        st_big, _, _ = single_request(
            PORT, b"POST /dopost HTTP/1.1\r\nHost: localhost\r\nContent-Length: 999999999\r\n\r\n"
        )
        st_put, h_put, _ = single_request(
            PORT, b"PUT / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
        )
        st_post_static, h_ps, _ = single_request(
            PORT, b"POST /index.html HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
        )
        st_bad_line, _, _ = single_request(PORT, b"GARBAGE\r\n\r\n")
        record(
            "T9 Protocol edge cases (400/413/405)",
            st_neg == "HTTP/1.1 400 Bad Request"
            and st_big == "HTTP/1.1 413 Payload Too Large"
            and st_put == "HTTP/1.1 405 Method Not Allowed"
            and st_post_static == "HTTP/1.1 405 Method Not Allowed"
            and st_bad_line == "HTTP/1.1 400 Bad Request",
            f"neg={st_neg}, big={st_big}, put={st_put}, post_static={st_post_static}, bad={st_bad_line}",
        )

        # T10: SIGPIPE resilience (RST mid-transfer on large file)
        for _ in range(20):
            s = socket.create_connection((HOST, PORT), timeout=2.0)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            s.sendall(b"GET /assets/logo.jpg HTTP/1.1\r\nHost: localhost\r\n\r\n")
            s.close()  # triggers TCP RST -> EPIPE / ECONNRESET on server
        time.sleep(0.1)
        st_alive, _, body_alive = single_request(
            PORT, b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
        )
        record(
            "T10 SIGPIPE resilience (20 abrupt RSTs)",
            proc.poll() is None and st_alive == "HTTP/1.1 200 OK" and body_alive == expected_html,
            f"server_alive={proc.poll() is None}, post_rst_status={st_alive}",
        )

        # T11: High concurrency (>255 simultaneous open connections, breaks uint8_t limit!)
        n_conns = 300
        open_sockets = []
        try:
            for _ in range(n_conns):
                s = socket.create_connection((HOST, PORT), timeout=5.0)
                s.settimeout(10.0)
                open_sockets.append(s)

            def fetch_on_sock(sock):
                sock.sendall(b"GET /info/server HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
                st, _, bd, _ = recv_http_response(sock)
                return st == "HTTP/1.1 200 OK" and bd == expected_txt

            t0 = time.monotonic()
            with concurrent.futures.ThreadPoolExecutor(max_workers=32) as ex:
                outcomes = list(ex.map(fetch_on_sock, open_sockets))
            dt = time.monotonic() - t0
        finally:
            for s in open_sockets:
                s.close()
        passed_300 = sum(1 for x in outcomes if x)
        record(
            "T11 300 simultaneous connections (>255 limit)",
            passed_300 == n_conns,
            f"{passed_300}/{n_conns} succeeded in {dt:.3f}s",
        )

        # T12: Keep-Alive throughput burst (500 requests across 10 persistent clients)
        def ka_worker(n_reqs: int):
            ok_cnt = 0
            with socket.create_connection((HOST, PORT), timeout=5.0) as s:
                s.settimeout(5.0)
                for i in range(n_reqs):
                    conn_hdr = "close" if i == n_reqs - 1 else "keep-alive"
                    s.sendall(
                        f"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: {conn_hdr}\r\n\r\n".encode()
                    )
                    st, _, bd, _ = recv_http_response(s)
                    if st == "HTTP/1.1 200 OK" and bd == expected_html:
                        ok_cnt += 1
            return ok_cnt

        t0 = time.monotonic()
        with concurrent.futures.ThreadPoolExecutor(max_workers=10) as ex:
            total_ok = sum(ex.map(ka_worker, [50] * 10))
        dt = time.monotonic() - t0
        rps = total_ok / dt if dt > 0 else 0
        record(
            "T12 Keep-Alive burst benchmark (500 reqs)",
            total_ok == 500,
            f"{total_ok}/500 in {dt:.3f}s ({rps:.0f} req/s)",
        )

        # T13: Graceful stdin exit with 5 idle clients attached (previously deadlocked!)
        idle_socks = [socket.create_connection((HOST, PORT), timeout=2.0) for _ in range(5)]
        try:
            t0 = time.monotonic()
            assert proc.stdin is not None
            proc.stdin.write(b"exit\n")
            proc.stdin.flush()
            ret = proc.wait(timeout=3.0)
            elapsed = time.monotonic() - t0
        finally:
            for s in idle_socks:
                s.close()
        record(
            "T13 Graceful stdin exit with 5 idle clients",
            ret == 0 and elapsed < 1.5,
            f"exit_code={ret}, shutdown_time={elapsed:.3f}s",
        )
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    # T14: Slowloris (408) & idle Keep-Alive timeout
    proc_to = start_server(TIMEOUT_PORT, extra_env={"LWS_IDLE_TIMEOUT": "2"}, workers=2)
    try:
        s_slow = socket.create_connection((HOST, TIMEOUT_PORT), timeout=2.0)
        s_slow.settimeout(5.0)
        s_slow.sendall(b"GET / HTTP/1.1\r\nHost: slow")  # incomplete header

        s_idle = socket.create_connection((HOST, TIMEOUT_PORT), timeout=2.0)
        s_idle.settimeout(5.0)
        s_idle.sendall(b"GET /info/server HTTP/1.1\r\nHost: localhost\r\n\r\n")
        st_init, _, _, _ = recv_http_response(s_idle)

        time.sleep(3.2)

        st_408, _, _, _ = recv_http_response(s_slow)
        eof_data = s_idle.recv(1024)
        s_slow.close()
        s_idle.close()

        record(
            "T14 Slowloris 408 & idle Keep-Alive timeout",
            st_init == "HTTP/1.1 200 OK" and st_408 == "HTTP/1.1 408 Request Timeout" and eof_data == b"",
            f"slowloris={st_408}, idle_eof={len(eof_data) == 0}",
        )
    finally:
        proc_to.terminate()
        try:
            proc_to.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            proc_to.kill()
            proc_to.wait()

    # T15: Graceful SIGTERM shutdown with 5 idle clients attached
    proc_sig = start_server(SIGTERM_PORT, workers=2)
    idle_socks = [socket.create_connection((HOST, SIGTERM_PORT), timeout=2.0) for _ in range(5)]
    try:
        t0 = time.monotonic()
        proc_sig.send_signal(signal.SIGTERM)
        ret = proc_sig.wait(timeout=3.0)
        elapsed = time.monotonic() - t0
    finally:
        for s in idle_socks:
            s.close()
        if proc_sig.poll() is None:
            proc_sig.kill()
            proc_sig.wait()
    record(
        "T15 Graceful SIGTERM shutdown with 5 idle clients",
        ret == 0 and elapsed < 1.5,
        f"exit_code={ret}, shutdown_time={elapsed:.3f}s",
    )

    print(f"\nALL {len(results)}/{len(results)} INTEGRATION TESTS PASSED!")


if __name__ == "__main__":
    try:
        run_all_tests()
    except Exception as exc:
        print(f"\nTEST SUITE FAILED: {exc}", file=sys.stderr)
        sys.exit(1)
