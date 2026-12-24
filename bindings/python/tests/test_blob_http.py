"""External blobs (blob v2 kind 3) whose URI is http:// or https://.

nanolance reads them with HTTP range requests (src/io/http_range.cpp). pylance 12.0.0 refuses such a URI
when it writes ("Unknown scheme: https"), so this is a nanolance read: the checks compare with the bytes
served, not with pylance. A local server that answers Range requests covers http://, redirects and the
errors; the Wikipedia check reads a real https:// object and runs when NANOLANCE_NETWORK_TESTS=1.
"""

from __future__ import annotations

import os
import re
import threading
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import pyarrow as pa
import pytest

import nanolance
import nanolance.lance as nl

PAYLOAD = bytes((i * 7 + 3) % 256 for i in range(300_000))  # fits in one 4 MiB read-ahead window
RANGE = re.compile(r"bytes=(\d+)-(\d+)$")


class _Handler(BaseHTTPRequestHandler):
    requests: list[tuple[str, str, str | None]] = []

    def log_message(self, *args):  # keep pytest output quiet
        pass

    def _route(self):
        _Handler.requests.append((self.command, self.path, self.headers.get("Range")))
        if self.path == "/moved":
            self.send_response(302)
            self.send_header("Location", "/blob.bin")
        elif self.path == "/to-file":
            self.send_response(302)
            self.send_header("Location", "file:///etc/hostname")
        elif self.path in ("/blob.bin", "/norange.bin"):
            return self._serve(self.path == "/blob.bin")
        else:
            self.send_response(404)
        self.send_header("Content-Length", "0")
        self.end_headers()
        return None

    def _serve(self, ranges):
        match = RANGE.match(self.headers.get("Range") or "")
        body = PAYLOAD
        if ranges and match:
            start, end = int(match[1]), min(int(match[2]), len(PAYLOAD) - 1)
            body = PAYLOAD[start:end + 1]
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {start}-{end}/{len(PAYLOAD)}")
        else:
            self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        return body

    def do_HEAD(self):
        self._route()

    def do_GET(self):
        body = self._route()
        if body:
            self.wfile.write(body)


@pytest.fixture(scope="module")
def server():
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), _Handler)
    thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    thread.start()
    yield f"http://127.0.0.1:{httpd.server_address[1]}"
    httpd.shutdown()


def _write(tmp_path, values, name="d"):
    path = str(tmp_path / name)
    table = pa.table({"id": range(len(values)), "blob": nl.blob_array(values)},
                     schema=pa.schema([pa.field("id", pa.int64()), nl.blob_field("blob")]))
    nl.write_dataset(table, path, allow_external_blob_outside_bases=True)
    return nl.dataset(path)


def _expect(ds, expected):
    files = ds.take_blobs("blob", indices=list(range(len(expected))))
    assert [None if f is None else f.readall() for f in files] == expected
    assert ds.to_table(blob_handling="all_binary")["blob"].to_pylist() == expected


def test_http_whole_object_ranges_and_redirect(tmp_path, server):
    Blob = nl.blob.Blob
    values = [Blob.from_uri(f"{server}/blob.bin"), Blob.from_uri(f"{server}/blob.bin", position=5, size=10),
              Blob.from_uri(f"{server}/blob.bin", position=len(PAYLOAD) - 7, size=7), None,
              Blob.from_uri(f"{server}/moved", position=100, size=3)]
    ds = _write(tmp_path, values)
    expected = [PAYLOAD, PAYLOAD[5:15], PAYLOAD[-7:], None, PAYLOAD[100:103]]
    _Handler.requests.clear()
    _expect(ds, expected)
    assert ds.take_blobs("blob", indices=[0])[0].size() == len(PAYLOAD)  # size 0: the object, sized by HEAD
    # Every GET of the object asked for a range; none fetched it without one.
    gets = [r for r in _Handler.requests if r[0] == "GET" and r[1] == "/blob.bin"]
    assert gets and all(rng is not None for _, _, rng in gets)
    assert ds.read_blob_ranges("blob", [(1, 2, 3), (4, 0, 3)], selector="indices") == \
        [(0, 1, PAYLOAD[7:10]), (1, 4, PAYLOAD[100:103])]  # (request, row, bytes)


def test_slices_of_one_object_share_a_window(tmp_path, server):
    """Many small slices of one object cost one HEAD and one range GET, not a request per row."""
    Blob = nl.blob.Blob
    values = [Blob.from_uri(f"{server}/blob.bin", position=i * 1000, size=100) for i in range(200)]
    ds = _write(tmp_path, values)
    nanolance.set_threads(1)
    try:
        _Handler.requests.clear()
        _expect(ds, [PAYLOAD[i * 1000:i * 1000 + 100] for i in range(200)])
    finally:
        nanolance.set_threads(0)
    blob_requests = [r for r in _Handler.requests if r[1] == "/blob.bin"]
    assert len(blob_requests) <= 4, blob_requests


@pytest.mark.parametrize("path, message", [
    ("/missing.bin", "HTTP 404"),
    ("/norange.bin", "does not answer range requests"),
    ("/to-file", 'Protocol "file" not supported'),  # a redirect to file:// is not followed
])
def test_http_errors_are_named(tmp_path, server, path, message):
    ds = _write(tmp_path, [nl.blob.Blob.from_uri(f"{server}{path}", position=10, size=5)])
    with pytest.raises(Exception, match=message):  # the type follows pylance's error mapping
        ds.take_blobs("blob", indices=[0])[0].readall()


@pytest.mark.skipif(os.environ.get("NANOLANCE_NETWORK_TESTS") != "1", reason="NANOLANCE_NETWORK_TESTS is not 1")
def test_wikipedia_https_blob(tmp_path):
    url = "https://upload.wikimedia.org/wikipedia/commons/4/47/PNG_transparency_demonstration_1.png"
    agent = "nanolance-tests/1.0 (blob v2 https read)"
    whole = urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": agent}), timeout=60).read()
    Blob = nl.blob.Blob
    ds = _write(tmp_path, [Blob.from_uri(url), Blob.from_uri(url, position=0, size=8),
                           Blob.from_uri(url, position=len(whole) - 12, size=12)])
    _expect(ds, [whole, b"\x89PNG\r\n\x1a\n", whole[-12:]])
