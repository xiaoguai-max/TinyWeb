#!/usr/bin/env python3
"""End-to-end smoke test for the TinyWeb server.

Usage:
    python3 tests/smoke_test.py --binary ./build/tinyweb

The test starts the binary on a free loopback port with a temporary upload
directory and exercises the HTTP API, upload/download round trips, Unicode
names, path traversal attempts, duplicate names and concurrent uploads.
Only the Python standard library is required.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import http.client
import json
import os
import pathlib
import socket
import subprocess
import sys
import tempfile
import time
import urllib.parse


BOUNDARY = "----TinyWebSmokeBoundaryV1"
MAX_UPLOAD_MB = 5
MAX_UPLOAD_BYTES = MAX_UPLOAD_MB * 1024 * 1024
JSON_TYPE = "application/json; charset=utf-8"

HOST = "127.0.0.1"
PORT = 0


def check(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def build_multipart(parts, boundary=BOUNDARY):
    out = bytearray()
    for part in parts:
        out += f"--{boundary}\r\n".encode("ascii")
        disposition = f'Content-Disposition: form-data; name="{part["name"]}"'
        if part.get("filename") is not None:
            quoted = part["filename"].replace("\\", "\\\\").replace('"', '\\"')
            disposition += f'; filename="{quoted}"'
        if part.get("filename_star") is not None:
            disposition += f"; filename*=UTF-8''{part['filename_star']}"
        out += disposition.encode("utf-8") + b"\r\n"
        if part.get("content_type"):
            out += f"Content-Type: {part['content_type']}\r\n".encode("ascii")
        out += b"\r\n"
        out += part["data"]
        out += b"\r\n"
    out += f"--{boundary}--\r\n".encode("ascii")
    return bytes(out)


def http_request(method, path, body=None, headers=None, timeout=20):
    connection = http.client.HTTPConnection(HOST, PORT, timeout=timeout)
    try:
        connection.request(method, path, body=body, headers=headers or {})
        response = connection.getresponse()
        data = response.read()
        response_headers = {}
        for name, value in response.getheaders():
            response_headers[name.lower()] = value
        return response.status, response_headers, data
    finally:
        connection.close()


def upload_parts(parts, boundary=BOUNDARY, timeout=30):
    body = build_multipart(parts, boundary)
    headers = {
        "Content-Type": f"multipart/form-data; boundary={boundary}",
        "Content-Length": str(len(body)),
    }
    return http_request("POST", "/api/upload", body=body, headers=headers, timeout=timeout)


def decode_json(body):
    try:
        return json.loads(body.decode("utf-8"))
    except Exception as error:  # pragma: no cover - diagnostic aid
        raise AssertionError(f"response is not valid UTF-8 JSON: {body[:200]!r} ({error})")


def get_files():
    status, headers, body = http_request("GET", "/api/files")
    check(status == 200, f"GET /api/files returned {status}: {body[:200]!r}")
    check(headers.get("content-type", "").startswith("application/json"),
          "file listing should be JSON")
    check(headers.get("cache-control") == "no-store",
          "file listing should not be cached")
    payload = decode_json(body)
    check("files" in payload and isinstance(payload["files"], list),
          "file listing payload has no files array")
    return payload


def file_names(payload):
    return {entry["name"] for entry in payload["files"]}


def download(name):
    encoded = urllib.parse.quote(name, safe="")
    return http_request("GET", f"/files/{encoded}", timeout=30)


def raw_exchange(payload, read_timeout=6.0, half_close=False):
    with socket.create_connection((HOST, PORT), timeout=read_timeout) as sock:
        sock.settimeout(read_timeout)
        sock.sendall(payload)
        if half_close:
            sock.shutdown(socket.SHUT_WR)
        chunks = []
        while True:
            try:
                chunk = sock.recv(65536)
            except socket.timeout:
                break
            except ConnectionResetError:
                break
            if not chunk:
                break
            chunks.append(chunk)
        return b"".join(chunks)


def raw_status(raw):
    head = raw.split(b"\r\n\r\n", 1)[0]
    status_line = head.split(b"\r\n", 1)[0].decode("latin-1")
    pieces = status_line.split()
    check(len(pieces) >= 2 and pieces[0].startswith("HTTP/1."),
          f"response is not HTTP: {status_line!r}")
    return int(pieces[1])


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind((HOST, 0))
        return sock.getsockname()[1]


def find_file(payload, name):
    for entry in payload["files"]:
        if entry["name"] == name:
            return entry
    return None


def wait_until(predicate, description, timeout=3.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if predicate():
            return
        time.sleep(0.02)
    raise AssertionError(description)


class ServerProcess:
    def __init__(self, binary, root):
        self.binary = binary
        self.root = root
        self.log_path = root.parent / "tinyweb-server.log"
        self.log_handle = None
        self.process = None

    def start(self):
        self.log_handle = open(self.log_path, "w", encoding="utf-8")
        self.process = subprocess.Popen(
            [
                str(self.binary),
                "--bind", HOST,
                "--port", str(PORT),
                "--root", str(self.root),
                "--threads", "4",
                "--max-upload-mb", str(MAX_UPLOAD_MB),
            ],
            stdout=self.log_handle,
            stderr=subprocess.STDOUT,
            cwd=str(self.root.parent),
        )
        deadline = time.time() + 12
        last_error = ""
        while time.time() < deadline:
            if self.process.poll() is not None:
                raise AssertionError(
                    f"server exited early with code {self.process.returncode}\n{self.log_tail()}"
                )
            try:
                status, _, _ = http_request("GET", "/api/files", timeout=1)
                if status == 200:
                    return
            except Exception as error:  # server may still be starting
                last_error = str(error)
            time.sleep(0.1)
        raise AssertionError(f"server did not become ready: {last_error}\n{self.log_tail()}")

    def log_tail(self, lines=60):
        if not self.log_path.exists():
            return "(no server log)"
        text = self.log_path.read_text(encoding="utf-8", errors="replace")
        return "\n".join(text.splitlines()[-lines:])

    def stop(self):
        if self.process is not None and self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=5)
        if self.log_handle is not None:
            self.log_handle.close()
            self.log_handle = None


def run_tests(root):
    temp_dir = root / ".tinyweb_tmp"
    check(temp_dir.is_dir(), "temporary upload directory was not created")
    check(not list(temp_dir.iterdir()), "startup did not clean leftover temporary files")

    # ---- Static UI -------------------------------------------------------
    status, headers, body = http_request("GET", "/")
    check(status == 200, f"GET / returned {status}")
    check(headers.get("content-type", "").startswith("text/html"), "index content type")
    check(b"TinyWeb" in body and b'id="dropzone"' in body, "index page content")
    csp = headers.get("content-security-policy", "")
    check("default-src 'self'" in csp and "script-src 'self'" in csp, "index CSP missing")
    check(headers.get("x-content-type-options") == "nosniff", "nosniff header missing")
    index_length = headers.get("content-length")
    check(index_length == str(len(body)), "index Content-Length mismatch")

    status, headers, css = http_request("GET", "/style.css")
    check(status == 200 and headers.get("content-type", "").startswith("text/css"),
          "style.css response")
    check(len(css) > 1000, "style.css is unexpectedly small")

    status, headers, js = http_request("GET", "/app.js")
    check(status == 200 and headers.get("content-type", "").startswith("text/javascript"),
          "app.js response")
    check(b"XMLHttpRequest" in js and b"/api/upload" in js, "app.js upload logic missing")

    status, headers, icon = http_request("GET", "/favicon.svg")
    check(status == 200 and headers.get("content-type", "").startswith("image/svg+xml"),
          "favicon response")
    check(b"<svg" in icon, "favicon content")

    status, headers, head_body = http_request("HEAD", "/")
    check(status == 200 and head_body == b"", "HEAD / must not send a body")
    check(headers.get("content-length") == index_length, "HEAD / Content-Length mismatch")
    print("[ok] static assets, CSP and HEAD")

    # ---- Initial API -----------------------------------------------------
    status, headers, body = http_request("GET", "/api/files")
    check(status == 200, f"initial GET /api/files returned {status}")
    payload = decode_json(body)
    check(payload["files"] == [], f"expected an empty library, got {payload['files']}")
    check(payload["totalSize"] == 0, "initial totalSize should be zero")
    check(payload["maxUploadBytes"] == MAX_UPLOAD_BYTES,
          f"maxUploadBytes is {payload['maxUploadBytes']}, expected {MAX_UPLOAD_BYTES}")
    status, _, query_body = http_request("GET", "/api/files?ignored=1")
    check(status == 200 and decode_json(query_body)["files"] == [],
          "query string should be ignored by the API")
    print("[ok] initial listing and upload limit")

    # ---- Simple upload, listing and download -----------------------------
    hello = b"hello tinyweb\n"
    status, _, body = upload_parts([{
        "name": "file", "filename": "hello.txt", "data": hello, "content_type": "text/plain",
    }])
    check(status == 201, f"hello upload returned {status}: {body[:200]!r}")
    result = decode_json(body)
    check(result["count"] == 1 and result["uploaded"][0]["name"] == "hello.txt",
          f"unexpected upload response: {result}")
    check(result["uploaded"][0]["size"] == len(hello), "uploaded size mismatch")
    check((root / "hello.txt").read_bytes() == hello, "hello.txt was not written to disk")

    payload = get_files()
    entry = find_file(payload, "hello.txt")
    check(entry is not None and entry["size"] == len(hello), "hello.txt missing from listing")
    check(payload["totalSize"] == len(hello), "totalSize after first upload")

    status, headers, data = download("hello.txt")
    check(status == 200 and data == hello, "hello.txt download mismatch")
    check(headers.get("content-type") == "text/plain", f"hello.txt MIME: {headers.get('content-type')}")
    check(headers.get("content-length") == str(len(hello)), "download Content-Length")
    check(headers.get("cache-control") == "no-store", "download should not be cached")
    disposition = headers.get("content-disposition", "")
    check("attachment" in disposition and 'filename="hello.txt"' in disposition,
          f"unexpected Content-Disposition: {disposition}")
    check("filename*=UTF-8''hello.txt" in disposition, "UTF-8 filename parameter missing")

    status, headers, data = http_request("HEAD", "/files/hello.txt")
    check(status == 200 and data == b"", "HEAD download must not return a body")
    check(headers.get("content-length") == str(len(hello)), "HEAD download Content-Length")

    # Multiple requests on one keep-alive connection.
    connection = http.client.HTTPConnection(HOST, PORT, timeout=10)
    try:
        for path in ("/api/files", "/", "/api/files"):
            connection.request("GET", path)
            response = connection.getresponse()
            response.read()
            check(response.status == 200, f"keep-alive request {path} returned {response.status}")
    finally:
        connection.close()
    print("[ok] upload, listing, download, HEAD and keep-alive")

    # ---- Duplicate names -------------------------------------------------
    second = b"second version\n"
    status, _, body = upload_parts([{
        "name": "file", "filename": "hello.txt", "data": second,
    }])
    check(status == 201, f"duplicate upload returned {status}")
    renamed = decode_json(body)["uploaded"][0]["name"]
    check(renamed == "hello (1).txt", f"duplicate was renamed to {renamed!r}")
    check((root / "hello.txt").read_bytes() == hello, "duplicate upload overwrote the original")
    status, _, data = download(renamed)
    check(status == 200 and data == second, "renamed duplicate download mismatch")
    print("[ok] duplicate names are numbered instead of overwritten")

    # ---- Unicode names, binary data and RFC 5987 filenames ---------------
    unicode_name = "测试 文档.bin"
    unicode_data = bytes((index * 37 + 11) % 256 for index in range(5000))
    status, _, body = upload_parts([{
        "name": "file", "filename": unicode_name, "data": unicode_data,
        "content_type": "application/octet-stream",
    }])
    check(status == 201, f"Unicode upload returned {status}: {body[:200]!r}")
    check(decode_json(body)["uploaded"][0]["name"] == unicode_name, "Unicode filename changed")
    status, headers, data = download(unicode_name)
    check(status == 200 and data == unicode_data, "Unicode file download mismatch")
    encoded_name = urllib.parse.quote(unicode_name, safe="")
    check(f"filename*=UTF-8''{encoded_name}" in headers.get("content-disposition", ""),
          "Content-Disposition does not carry the UTF-8 filename")

    extended_name = "éxtended-文件.txt"
    status, _, body = upload_parts([{
        "name": "file",
        "filename_star": urllib.parse.quote(extended_name, safe=""),
        "data": b"from filename*\n",
    }])
    check(status == 201, f"filename* upload returned {status}: {body[:200]!r}")
    check(decode_json(body)["uploaded"][0]["name"] == extended_name,
          "filename* was not decoded correctly")
    status, _, data = download(extended_name)
    check(status == 200 and data == b"from filename*\n", "filename* download mismatch")

    dotfile = ".env"
    status, _, body = upload_parts([{
        "name": "file", "filename": dotfile, "data": b"SECRET=1\n",
    }])
    check(status == 201 and decode_json(body)["uploaded"][0]["name"] == dotfile,
          "dotfile upload failed")
    check(dotfile in file_names(get_files()), "dotfile should be listed")
    print("[ok] Unicode names, filename* and dotfiles")

    # ---- Empty file ------------------------------------------------------
    status, _, body = upload_parts([{
        "name": "file", "filename": "empty.dat", "data": b"",
    }])
    check(status == 201, f"empty file upload returned {status}")
    check(decode_json(body)["uploaded"][0]["size"] == 0, "empty file has non-zero size")
    entry = find_file(get_files(), "empty.dat")
    check(entry is not None and entry["size"] == 0, "empty file missing from listing")
    status, _, data = download("empty.dat")
    check(status == 200 and data == b"", "empty file download mismatch")
    print("[ok] zero-byte files")

    # ---- Boundary-like bytes inside file data ----------------------------
    tricky = (
        b"prefix\r\n--" + BOUNDARY.encode() + b"X-not-a-delimiter\r\n"
        b"--" + BOUNDARY.encode() + b"-tail\r\n"
        + b"A" * 70000
        + b"\r\n--" + BOUNDARY.encode() + b"Z"
        + bytes(range(256)) * 128
        + b"\r\nplain tail\r\n"
    )
    status, _, body = upload_parts([{
        "name": "file", "filename": "tricky-boundary.bin", "data": tricky,
    }])
    check(status == 201, f"tricky upload returned {status}: {body[:200]!r}")
    status, _, data = download("tricky-boundary.bin")
    check(status == 200 and data == tricky,
          "file data containing boundary-like bytes was altered")
    print("[ok] boundary-like bytes inside file data")

    # ---- Multiple files and a form field in one request ------------------
    status, _, body = upload_parts([
        {"name": "note", "data": b"a form field that must be ignored"},
        {"name": "file", "filename": "multi-a.txt", "data": b"alpha"},
        {"name": "file", "filename": "multi-b.bin", "data": b"beta\x00\x01"},
    ])
    check(status == 201, f"multi-file upload returned {status}: {body[:200]!r}")
    uploaded = decode_json(body)["uploaded"]
    check({item["name"] for item in uploaded} == {"multi-a.txt", "multi-b.bin"},
          f"unexpected multi-file result: {uploaded}")
    status, _, data = download("multi-a.txt")
    check(status == 200 and data == b"alpha", "multi-a.txt download mismatch")
    status, _, data = download("multi-b.bin")
    check(status == 200 and data == b"beta\x00\x01", "multi-b.bin download mismatch")
    print("[ok] multiple files and ignored form fields")

    # ---- Path traversal attempts -----------------------------------------
    outside = root.parent / "outside-secret.txt"
    outside.write_bytes(b"TOP SECRET\n")
    status, _, body = upload_parts([{
        "name": "file", "filename": "../outside-secret.txt", "data": b"overwrite attempt\n",
    }])
    check(status == 201, f"traversal upload returned {status}")
    check(decode_json(body)["uploaded"][0]["name"] == "outside-secret.txt",
          "directory components were not stripped from the filename")
    check(outside.read_bytes() == b"TOP SECRET\n",
          "path traversal overwrote a file outside the upload directory")
    check((root / "outside-secret.txt").read_bytes() == b"overwrite attempt\n",
          "sanitised filename was not stored inside the upload directory")

    status, _, body = upload_parts([{
        "name": "file", "filename": "..\\evil2.txt", "data": b"backslash traversal\n",
    }])
    check(status == 201 and decode_json(body)["uploaded"][0]["name"] == "evil2.txt",
          "backslash traversal filename was not sanitised")
    check((root / "evil2.txt").read_bytes() == b"backslash traversal\n",
          "sanitised backslash filename missing")

    for path in ("/files/..%2Foutside-secret.txt", "/files/%2e%2e%2foutside-secret.txt",
                 "/files/.%2e%2Foutside-secret.txt"):
        status, _, body = http_request("GET", path)
        check(status == 404, f"encoded traversal {path} returned {status}")
        check(b"TOP SECRET" not in body, f"encoded traversal {path} leaked file content")

    status, _, body = upload_parts([{
        "name": "file", "filename": "..", "data": b"invalid\n",
    }])
    check(status == 400, f"filename '..' should be rejected, got {status}")
    print("[ok] path traversal attempts are contained")

    # ---- Bad requests and error handling ---------------------------------
    status, headers, body = http_request("GET", "/api/upload")
    check(status == 405 and headers.get("allow") == "POST", "GET /api/upload should be 405")

    status, headers, body = http_request("GET", "/api/does-not-exist")
    check(status == 404 and b"error" in body, "unknown API should be JSON 404")

    status, headers, body = http_request("GET", "/files/does-not-exist.txt")
    check(status == 404, "missing download should be 404")

    status, headers, body = http_request("GET", "/files/%ZZ")
    check(status == 400, "invalid URL escape should be 400")

    status, headers, body = http_request("GET", "/definitely-not-here")
    check(status == 404 and b"error" in body, "unknown page should be 404")

    body_json = b"{}"
    status, headers, body = http_request(
        "POST", "/api/upload", body=body_json,
        headers={"Content-Type": "application/json", "Content-Length": str(len(body_json))},
    )
    check(status == 415, f"non-multipart upload should be 415, got {status}")

    status, headers, body = upload_parts([
        {"name": "note", "data": b"no file here"},
    ])
    check(status == 400, f"request without a file part should be 400, got {status}")

    long_name = "a" * 201 + ".txt"
    status, headers, body = upload_parts([{
        "name": "file", "filename": long_name, "data": b"too long\n",
    }])
    check(status == 400, f"overlong filename should be 400, got {status}")

    # Body with a part but no closing boundary.
    broken = (
        f"--{BOUNDARY}\r\n"
        'Content-Disposition: form-data; name="file"; filename="broken.txt"\r\n'
        "\r\n"
        "this upload never ends\r\n"
    ).encode("utf-8")
    status, headers, body = http_request(
        "POST", "/api/upload", body=broken,
        headers={
            "Content-Type": f"multipart/form-data; boundary={BOUNDARY}",
            "Content-Length": str(len(broken)),
        },
    )
    check(status == 400, f"unterminated multipart body should be 400, got {status}")
    wait_until(lambda: not list(temp_dir.iterdir()),
               "failed upload left temporary files behind")

    # Tiny POST bodies are consumed by the header read, so these error
    # responses are readable even though the server closes the connection.
    status, headers, body = http_request(
        "POST", "/api/files", body=b"x",
        headers={"Content-Type": "text/plain", "Content-Length": "1"},
    )
    check(status == 405 and headers.get("allow") == "GET, HEAD",
          f"POST /api/files should be 405, got {status}")
    print("[ok] error status codes and temporary file cleanup")

    # ---- Raw protocol edge cases -----------------------------------------
    headers_only = (
        f"POST /api/upload HTTP/1.1\r\n"
        f"Host: {HOST}:{PORT}\r\n"
        f"Content-Type: multipart/form-data; boundary={BOUNDARY}\r\n"
        f"Expect: 100-continue\r\n"
        f"Connection: close\r\n"
        f"\r\n"
    ).encode("ascii")
    raw = raw_exchange(headers_only)
    check(raw_status(raw) == 411, f"missing Content-Length should be 411, got {raw[:100]!r}")
    check(b"100 Continue" not in raw, "server must not invite a body without Content-Length")

    headers_only = (
        f"POST /api/upload HTTP/1.1\r\n"
        f"Host: {HOST}:{PORT}\r\n"
        f"Content-Type: multipart/form-data; boundary={BOUNDARY}\r\n"
        f"Transfer-Encoding: chunked\r\n"
        f"Connection: close\r\n"
        f"\r\n"
    ).encode("ascii")
    raw = raw_exchange(headers_only)
    check(raw_status(raw) == 501, f"chunked transfer encoding should be 501, got {raw[:100]!r}")

    headers_only = (
        f"POST /api/upload HTTP/1.1\r\n"
        f"Host: {HOST}:{PORT}\r\n"
        f"Content-Type: multipart/form-data; boundary={BOUNDARY}\r\n"
        f"Content-Length: 5\r\n"
        f"Content-Length: 6\r\n"
        f"Connection: close\r\n"
        f"\r\n"
    ).encode("ascii")
    raw = raw_exchange(headers_only)
    check(raw_status(raw) == 400, f"conflicting Content-Length should be 400, got {raw[:100]!r}")

    raw = raw_exchange(b"GET / HTTP/2.0\r\nHost: test\r\n\r\n")
    check(raw_status(raw) == 505, f"HTTP/2.0 request line should be 505, got {raw[:100]!r}")

    huge_file = b"x" * (MAX_UPLOAD_BYTES + 1024 * 1024 + 64)
    huge_body_length = len(build_multipart([{
        "name": "file", "filename": "too-big.bin", "data": huge_file,
    }]))
    del huge_file
    precheck_headers = (
        f"POST /api/upload HTTP/1.1\r\n"
        f"Host: {HOST}:{PORT}\r\n"
        f"Content-Type: multipart/form-data; boundary={BOUNDARY}\r\n"
        f"Content-Length: {huge_body_length}\r\n"
        f"Expect: 100-continue\r\n"
        f"Connection: close\r\n"
        f"\r\n"
    ).encode("ascii")
    raw = raw_exchange(precheck_headers)
    check(raw_status(raw) == 413, f"oversized upload should be 413, got {raw[:100]!r}")
    check(b"100 Continue" not in raw,
          "server must reject an oversized upload before sending 100 Continue")
    check(not (root / "too-big.bin").exists(), "oversized upload created a file")
    wait_until(lambda: not list(temp_dir.iterdir()),
               "oversized upload left temporary files")

    # Expect: 100-continue on an accepted upload: interim 100, then 201.
    expect_data = b"sent after the interim response\n"
    expect_body = build_multipart([{
        "name": "file", "filename": "expect.txt", "data": expect_data,
    }])
    expect_headers = (
        f"POST /api/upload HTTP/1.1\r\n"
        f"Host: {HOST}:{PORT}\r\n"
        f"Content-Type: multipart/form-data; boundary={BOUNDARY}\r\n"
        f"Content-Length: {len(expect_body)}\r\n"
        f"Expect: 100-continue\r\n"
        f"Connection: close\r\n"
        f"\r\n"
    ).encode("ascii")
    raw = raw_exchange(expect_headers + expect_body)
    check(b"HTTP/1.1 100 Continue" in raw and b"HTTP/1.1 201 Created" in raw,
          f"Expect: 100-continue flow failed: {raw[:160]!r}")
    check((root / "expect.txt").read_bytes() == expect_data,
          "upload after 100 Continue was not saved")

    # A file just over the per-file limit passes the cheap Content-Length
    # precheck and is rejected by the streaming parser. The response must still
    # reach the client even though the server closes with upload bytes in flight.
    near_limit_data = b"y" * (MAX_UPLOAD_BYTES + 128 * 1024)
    near_limit_body = build_multipart([{
        "name": "file", "filename": "too-big-parser.bin", "data": near_limit_data,
    }])
    del near_limit_data
    near_limit_headers = (
        f"POST /api/upload HTTP/1.1\r\n"
        f"Host: {HOST}:{PORT}\r\n"
        f"Content-Type: multipart/form-data; boundary={BOUNDARY}\r\n"
        f"Content-Length: {len(near_limit_body)}\r\n"
        f"Expect: 100-continue\r\n"
        f"Connection: close\r\n"
        f"\r\n"
    ).encode("ascii")
    raw = raw_exchange(near_limit_headers + near_limit_body)
    del near_limit_body
    check(b"HTTP/1.1 100 Continue" in raw and b"HTTP/1.1 413 Payload Too Large" in raw,
          f"per-file size rejection response was not delivered: {raw[:200]!r}")
    check(not (root / "too-big-parser.bin").exists(),
          "file rejected by the streaming parser was still saved")
    wait_until(lambda: not list(temp_dir.iterdir()),
               "file rejected by the streaming parser left temporary files")
    print("[ok] HTTP protocol edge cases and upload size precheck")

    # ---- Concurrent uploads of the same name -----------------------------
    def race_upload(index):
        data = f"race payload {index}\n".encode("ascii")
        result = upload_parts([{
            "name": "file", "filename": "race.txt", "data": data,
        }])
        return result, data

    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as executor:
        race_results = list(executor.map(race_upload, range(4)))
    race_names = set()
    race_payloads = set()
    for (status, _, body), data in race_results:
        check(status == 201, f"concurrent upload returned {status}: {body[:200]!r}")
        race_names.add(decode_json(body)["uploaded"][0]["name"])
        race_payloads.add(data)
    check(len(race_names) == 4, f"concurrent uploads collided on names: {race_names}")
    check(all((root / name).read_bytes() in race_payloads for name in race_names),
          "a concurrent upload was lost or overwritten")
    on_disk = {name: (root / name).read_bytes() for name in race_names}
    check(set(on_disk.values()) == race_payloads, "concurrent upload contents are wrong")
    print("[ok] concurrent uploads receive unique names")

    # ---- Final consistency check ----------------------------------------
    payload = get_files()
    names = [entry["name"] for entry in payload["files"]]
    check(len(names) == len(set(names)), "listing contains duplicate names")
    disk_names = {path.name for path in root.iterdir() if path.is_file()}
    check(set(names) == disk_names,
          f"listing and disk disagree: only listed={set(names) - disk_names}, "
          f"only on disk={disk_names - set(names)}")
    check(payload["totalSize"] == sum(entry["size"] for entry in payload["files"]),
          "totalSize does not match the listed file sizes")
    max_modified = max(entry["modified"] for entry in payload["files"])
    check(max_modified > 0, "file modification timestamps were not reported")
    wait_until(lambda: not list(temp_dir.iterdir()),
               "temporary directory is not empty after all tests")
    print(f"[ok] final consistency check ({len(names)} files)")


def main():
    global PORT
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, help="path to the tinyweb executable")
    args = parser.parse_args()

    binary = pathlib.Path(args.binary).resolve()
    check(binary.is_file(), f"server binary not found: {binary}")
    PORT = free_port()

    with tempfile.TemporaryDirectory(prefix="tinyweb-smoke-") as temporary:
        temporary_path = pathlib.Path(temporary)
        root = temporary_path / "uploads"
        stale_dir = root / ".tinyweb_tmp"
        stale_dir.mkdir(parents=True)
        (stale_dir / "leftover.part").write_bytes(b"stale data")

        server = ServerProcess(binary, root)
        try:
            server.start()
            run_tests(root)
        except Exception:
            print("\n--- server log ---", file=sys.stderr)
            print(server.log_tail(), file=sys.stderr)
            raise
        finally:
            server.stop()

    print("All smoke tests passed.")


if __name__ == "__main__":
    main()
