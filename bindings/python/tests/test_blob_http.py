"""External blobs (blob v2 kind 3) whose URI is http:// or https://.

nanolance reads them with HTTP range requests (nanos3reader::HttpRangeSource). pylance 12.0.0 refuses such a URI
when it writes ("Unknown scheme: https"), so this is a nanolance read: the checks compare with the bytes
served, not with pylance. A local server covers the server behaviours that matter:
- a server that honours ranges, and one that answers 200 with the whole object although it claims
  Accept-Ranges;
- a dynamic page with no Content-Length;
- 429 with Retry-After, a 206 for the wrong range, redirects, an empty object.

The Wikipedia checks read real https:// objects and run when NANOLANCE_NETWORK_TESTS=1.

Each test uses its own query string: whole objects stay in a process-wide cache, so a URL is fetched once.
"""

from __future__ import annotations

import os
import re
import threading
import time
import urllib.request
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import pyarrow as pa
import pytest

import nanolance
import nanolance.lance as nl

PAYLOAD = bytes((i * 7 + 3) % 256 for i in range(300_000))
LOGIN = b"<!doctype html><html><body>Please sign in to download this report.</body></html>"
FAKE_PDF = b"%PDF-1.4\n" + PAYLOAD[:5000] + b"\n%%EOF\n"
BIG = bytes((i * 13 + 1) % 251 for i in range(9 * 1024 * 1024))  # larger than the first request and a window
RANGE = re.compile(r"bytes=(\d+)-(\d+)$")
Blob = nl.blob.Blob


class _Handler(BaseHTTPRequestHandler):
    hits: Counter = Counter()  # (method, path with query) -> count
    ranged: Counter = Counter()  # GETs that carried a Range header
    lock = threading.Lock()
    in_flight = 0
    most_in_flight = 0

    def _counted(self, data):
        with _Handler.lock:
            _Handler.in_flight += 1
            _Handler.most_in_flight = max(_Handler.most_in_flight, _Handler.in_flight)
        time.sleep(0.05)
        with _Handler.lock:  # counted while the client surely waits: before its answer is sent
            _Handler.in_flight -= 1
        self._ranged(data)

    def log_message(self, *args):  # keep pytest output quiet
        pass

    def _send(self, status, body=b"", headers=()):
        self.send_response(status)
        for name, value in headers:
            self.send_header(name, value)
        if not any(name == "Content-Length" for name, _ in headers):
            self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command == "GET":
            self.wfile.write(body)

    def _ranged(self, data, shift=0):  # shift: answer with a range starting `shift` bytes later
        match = RANGE.match(self.headers.get("Range") or "")
        if not match:
            return self._send(200, data)
        if not data:
            return self._send(416, b"<html>empty</html>", [("Content-Range", "bytes */0")])
        start, end = int(match[1]), min(int(match[2]), len(data) - 1)
        body = data[start:end + 1]
        return self._send(206, body, [("Content-Range", f"bytes {start + shift}-{end}/{len(data)}")])

    def do_GET(self):
        path, _, _ = self.path.partition("?")
        with _Handler.lock:
            _Handler.hits[self.path] += 1
            _Handler.ranged[self.path] += self.headers.get("Range") is not None
            count = _Handler.hits[self.path]
        routes = {
            "/blob.bin": lambda: self._ranged(PAYLOAD),
            "/big.bin": lambda: self._ranged(BIG),
            "/empty.bin": lambda: self._ranged(b""),
            # Claims ranges, sends the whole object with 200.
            "/norange.bin": lambda: self._send(200, PAYLOAD, [("Accept-Ranges", "bytes")]),
            "/badrange.bin": lambda: self._ranged(PAYLOAD, shift=1),
            # Slow, so that threads opening it at once overlap.
            "/slow.bin": lambda: (time.sleep(0.3), self._ranged(PAYLOAD)),
            "/counted.bin": lambda: self._counted(PAYLOAD),
            # 206 for the first request, then 200 with the whole object (as a cache or a CDN may answer).
            "/switches.bin": lambda: self._ranged(BIG) if count == 1 else self._send(200, BIG),
            "/busy.bin": lambda: (self._send(429, b"slow down", [("Retry-After", "0")]) if count <= 2
                                  else self._ranged(PAYLOAD)),
            # A login page sent with 200 where a PDF was asked for, and pages that really are HTML.
            "/report.pdf": lambda: self._send(200, LOGIN, [("Content-Type", "text/html; charset=utf-8")]),
            "/page.html": lambda: self._send(200, LOGIN, [("Content-Type", "text/html")]),
            "/article": lambda: self._send(200, LOGIN, [("Content-Type", "text/html")]),
            "/Doc.PDF": lambda: self._send(200, FAKE_PDF, [("Content-Type", "application/pdf")]),
            "/moved": lambda: self._send(302, headers=[("Location", "/blob.bin?moved")]),
            "/to-file": lambda: self._send(302, headers=[("Location", "file:///etc/hostname")]),
        }
        if path == "/dynamic":
            # A generated page: no Content-Length, body ends when the connection closes, Range ignored.
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.end_headers()
            self.wfile.write(PAYLOAD)
            return
        routes.get(path, lambda: self._send(404))()


@pytest.fixture(scope="module")
def server():
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), _Handler)
    thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    thread.start()
    yield f"http://127.0.0.1:{httpd.server_address[1]}"
    httpd.shutdown()


def _hits(url):
    return _Handler.hits[url[url.index("/", len("http://")):]]


def _ranged(url):
    return _Handler.ranged[url[url.index("/", len("http://")):]]


def _write(tmp_path, values, name="d", **kwargs):
    path = str(tmp_path / name)
    table = pa.table({"id": range(len(values)), "blob": nl.blob_array(values)},
                     schema=pa.schema([pa.field("id", pa.int64()), nl.blob_field("blob")]))
    nl.write_dataset(table, path, allow_external_blob_outside_bases=True, **kwargs)
    return nl.dataset(path)


def _read(ds, rows):
    return [None if f is None else f.readall() for f in ds.take_blobs("blob", indices=list(range(rows)))]


def _expect(ds, expected):
    # The scan first: it reads fragments on several threads at once, which is what the shared cache is for.
    assert ds.to_table(blob_handling="all_binary")["blob"].to_pylist() == expected
    assert _read(ds, len(expected)) == expected


def _passages(url, data, count=50, length=40):
    """`count` slices spread over `data`, as passages of one article."""
    step = len(data) // count
    return ([Blob.from_uri(url, position=i * step + 3, size=length) for i in range(count)],
            [data[i * step + 3:i * step + 3 + length] for i in range(count)])


def test_http_whole_object_ranges_redirect_and_empty(tmp_path, server):
    url = f"{server}/blob.bin?basic"
    values = [Blob.from_uri(url), Blob.from_uri(url, position=5, size=10),
              Blob.from_uri(url, position=len(PAYLOAD) - 7, size=7), None,
              Blob.from_uri(f"{server}/moved", position=100, size=3), Blob.from_uri(f"{server}/empty.bin")]
    ds = _write(tmp_path, values)
    _expect(ds, [PAYLOAD, PAYLOAD[5:15], PAYLOAD[-7:], None, PAYLOAD[100:103], b""])
    assert ds.take_blobs("blob", indices=[0])[0].size() == len(PAYLOAD)  # size 0: the object, sized from Content-Range
    assert ds.read_blob_ranges("blob", [(1, 2, 3), (4, 0, 3)], selector="indices") == \
        [(0, 1, PAYLOAD[7:10]), (1, 4, PAYLOAD[100:103])]  # (request, row, bytes)


@pytest.mark.parametrize("path", ["/norange.bin", "/dynamic"])
def test_200_answer_is_cut_to_the_slice(tmp_path, server, path):
    """A 200 to a range request is the whole object: the slice is cut out here, not taken from byte 0."""
    url = f"{server}{path}?cut"
    ds = _write(tmp_path, [Blob.from_uri(url, position=1000, size=16), Blob.from_uri(url, position=7, size=5),
                           Blob.from_uri(url)])
    _expect(ds, [PAYLOAD[1000:1016], PAYLOAD[7:12], PAYLOAD])
    assert _hits(url) == 1  # and it was downloaded once


@pytest.mark.parametrize("path", ["/blob.bin", "/norange.bin", "/dynamic", "/slow.bin"])
def test_passages_of_one_page_download_it_once(tmp_path, server, path):
    """50 passages of one article, read on 8 threads: one download, whatever the server does with ranges."""
    url = f"{server}{path}?passages"
    values, expected = _passages(url, PAYLOAD)
    ds = _write(tmp_path, values, max_rows_per_file=5)  # 10 fragments, so the 8 threads all take part
    nanolance.set_threads(8)
    try:
        _expect(ds, expected)
        _expect(_write(tmp_path, values, name="again", max_rows_per_file=5), expected)  # another dataset, same page: still cached
    finally:
        nanolance.set_threads(0)
    assert _hits(url) == 1, _hits(url)


def test_200_after_206_is_cut_to_the_slice(tmp_path, server):
    """A server that answered a range with 206 may answer the next with 200: the slice is still cut right."""
    url = f"{server}/switches.bin?cut"
    ds = _write(tmp_path, [Blob.from_uri(url, position=5_000_000, size=32), Blob.from_uri(url, position=8, size=4)])
    nanolance.set_threads(1)
    try:
        assert _read(ds, 2) == [BIG[5_000_000:5_000_032], BIG[8:12]]
    finally:
        nanolance.set_threads(0)
    assert _hits(url) == 2  # the 206 at open, then the 200 (kept, so the second slice needs no request)


def test_large_object_is_read_by_windows(tmp_path, server):
    """An object larger than the first request is read in ranged windows, never whole."""
    url = f"{server}/big.bin?windows"
    values, expected = _passages(url, BIG, count=30)
    ds = _write(tmp_path, values + [Blob.from_uri(url, position=len(BIG) - 9, size=9)])
    nanolance.set_threads(1)
    try:
        _expect(ds, expected + [BIG[-9:]])
    finally:
        nanolance.set_threads(0)
    assert _hits(url) == _ranged(url) <= 6, _hits(url)


def test_requests_in_flight_are_limited(tmp_path, server, monkeypatch):
    """40 different pages read on 8 threads: never more requests at once than NANOS3READER_HTTP_MAX_CONNECTIONS."""
    monkeypatch.setenv("NANOS3READER_HTTP_MAX_CONNECTIONS", "2")
    values = [Blob.from_uri(f"{server}/counted.bin?page={i}", position=i, size=8) for i in range(40)]
    ds = _write(tmp_path, values, max_rows_per_file=2)
    _Handler.most_in_flight = 0
    nanolance.set_threads(8)
    try:
        assert ds.to_table(blob_handling="all_binary")["blob"].to_pylist() == [PAYLOAD[i:i + 8] for i in range(40)]
    finally:
        nanolance.set_threads(0)
    assert _Handler.most_in_flight == 2


def test_html_sent_for_a_file_is_refused(tmp_path, server):
    """A 200 HTML page for a .pdf URL is a login or error page: refused, not returned as the PDF's bytes."""
    ds = _write(tmp_path, [Blob.from_uri(f"{server}/report.pdf?id=7", position=0, size=5)])
    with pytest.raises(Exception, match=r"expected a \.pdf file but the server sent an HTML page"):
        _read(ds, 1)


def test_html_pages_and_real_files_still_read(tmp_path, server):
    """HTML is read where HTML is what the URL names; a PDF behind an upper-case extension and a query reads."""
    ds = _write(tmp_path, [Blob.from_uri(f"{server}/page.html"), Blob.from_uri(f"{server}/article", position=16, size=4),
                           Blob.from_uri(f"{server}/Doc.PDF?download=1"),
                           Blob.from_uri(f"{server}/Doc.PDF?download=1", position=0, size=5)])
    _expect(ds, [LOGIN, LOGIN[16:20], FAKE_PDF, b"%PDF-"])


def test_html_check_can_be_turned_off(tmp_path, server, monkeypatch):
    monkeypatch.setenv("NANOS3READER_HTTP_ALLOW_HTML", "1")
    ds = _write(tmp_path, [Blob.from_uri(f"{server}/report.pdf?allowed")])
    assert _read(ds, 1) == [LOGIN]


def test_429_is_retried(tmp_path, server):
    url = f"{server}/busy.bin?retry"
    ds = _write(tmp_path, [Blob.from_uri(url, position=10, size=5)])
    assert _read(ds, 1) == [PAYLOAD[10:15]]
    assert _hits(url) == 3  # two 429s, then the answer


def test_429_retries_are_bounded(tmp_path, server, monkeypatch):
    monkeypatch.setenv("NANOS3READER_HTTP_RETRIES", "1")
    url = f"{server}/busy.bin?giveup"
    ds = _write(tmp_path, [Blob.from_uri(url, position=10, size=5)])
    with pytest.raises(Exception, match="HTTP 429 .* after 2 tries"):
        _read(ds, 1)


@pytest.mark.parametrize("path, message", [
    ("/missing.bin", "HTTP 404"),
    ("/badrange.bin", "the server sent bytes 1-"),  # a 206 for another range is refused, not used
    ("/to-file", 'Protocol "file" not supported'),  # a redirect to file:// is not followed
])
def test_http_errors_are_named(tmp_path, server, path, message):
    ds = _write(tmp_path, [Blob.from_uri(f"{server}{path}", position=10, size=5)])
    with pytest.raises(Exception, match=message):  # the type follows pylance's error mapping
        _read(ds, 1)


NETWORK = pytest.mark.skipif(os.environ.get("NANOLANCE_NETWORK_TESTS") != "1",
                             reason="NANOLANCE_NETWORK_TESTS is not 1")
AGENT = "nanolance-tests/1.0 (blob v2 https read)"


def _download(url):
    """The reference copy, fetched as politely as the reader fetches: a 429 waits for Retry-After and retries."""
    import urllib.error
    for attempt in range(6):
        try:
            return urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": AGENT}), timeout=60).read()
        except urllib.error.HTTPError as exc:
            if exc.code not in (429, 503) or attempt == 5:
                raise
            retry_after = exc.headers.get("Retry-After", "")
            time.sleep(min(int(retry_after), 60) if retry_after.isdigit() else 2 ** attempt)
    raise AssertionError("unreachable")


@NETWORK
def test_wikipedia_https_blob(tmp_path, monkeypatch):
    """A static file on Wikimedia Commons, served with ranges."""
    monkeypatch.setenv("NANOS3READER_HTTP_USER_AGENT", AGENT)
    url = "https://upload.wikimedia.org/wikipedia/commons/4/47/PNG_transparency_demonstration_1.png"
    whole = _download(url)
    ds = _write(tmp_path, [Blob.from_uri(url), Blob.from_uri(url, position=0, size=8),
                           Blob.from_uri(url, position=len(whole) - 12, size=12)])
    _expect(ds, [whole, b"\x89PNG\r\n\x1a\n", whole[-12:]])


@NETWORK
def test_wikimedia_pdf(tmp_path, monkeypatch):
    """A PDF on Wikimedia Commons: its exact bytes, whole and in pieces."""
    monkeypatch.setenv("NANOS3READER_HTTP_USER_AGENT", AGENT)
    url = "https://upload.wikimedia.org/wikipedia/commons/1/13/Example.pdf"
    whole = _download(url)
    assert whole.startswith(b"%PDF-")
    ds = _write(tmp_path, [Blob.from_uri(url), Blob.from_uri(url, position=0, size=8),
                           Blob.from_uri(url, position=len(whole) - 6, size=6)])
    _expect(ds, [whole, whole[:8], whole[-6:]])


@NETWORK
def test_wikipedia_article_passages(tmp_path, monkeypatch):
    """Passages of a Wikipedia article's wikitext (a generated page) at positions found in a fetched copy."""
    monkeypatch.setenv("NANOS3READER_HTTP_USER_AGENT", AGENT)
    import json
    api = "https://en.wikipedia.org/w/api.php?action=query&prop=revisions&titles=Lance&rvprop=ids&format=json"
    page = next(iter(json.loads(_download(api))["query"]["pages"].values()))
    # One revision: the page cannot change between the download below and the reads.
    url = f"https://en.wikipedia.org/w/index.php?action=raw&oldid={page['revisions'][0]['revid']}"
    text = _download(url)
    words = re.findall(rb"[A-Za-z]{6,}", text)[:20]
    values, expected = [], []
    for word in words:
        at = text.index(word)
        values.append(Blob.from_uri(url, position=at, size=len(word)))
        expected.append(word)
    _expect(_write(tmp_path, values), expected)
