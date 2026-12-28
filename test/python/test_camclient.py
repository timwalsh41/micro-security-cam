"""Pure-Python unit tests for the shared camera HTTP transport.

Exercises request construction and error semantics by mocking
``urllib.request.urlopen`` — no device or network is involved.
"""
import base64
import io
import os
import socket
import sys
import urllib.error

import pytest
from unittest.mock import patch

_SCRIPT_DIR = os.path.abspath(
    os.path.join(os.path.dirname(__file__), "..", "..", "script", "python")
)
if _SCRIPT_DIR not in sys.path:
    sys.path.insert(0, _SCRIPT_DIR)

from camclient import CamClient, CamClientError  # noqa: E402

HOST = "device.example"
PASSWORD = "test-password"
IMAGE_BYTES = b"\xe9\x00\x01\xff\x10\x20\x30" + bytes(range(256)) * 4


def _fake_response(status=200, body=b'{"result":"ok"}', headers=None):
    """Build a context-manager stand-in for an urlopen HTTP response."""
    resp = io.BytesIO(body)
    resp.status = status
    resp.headers = headers or {}
    resp.__enter__ = lambda self: self
    resp.__exit__ = lambda self, *args: False
    return resp


@pytest.fixture
def client():
    """CamClient with synthetic host and credentials."""
    return CamClient(host=HOST, password=PASSWORD)


def test_upload_firmware_posts_raw_image_with_octet_stream_and_auth(
        client, tmp_path):
    """upload_firmware() sends exact image bytes as POST /firmware."""
    image = tmp_path / "firmware.bin"
    image.write_bytes(IMAGE_BYTES)

    with patch(
            "urllib.request.urlopen",
            return_value=_fake_response(
                200, b'{"result":"ok","version":"v0.0.1-abc123"}'
            ),
        ) as urlopen:
        resp = client.upload_firmware(image)

    assert resp.status == 200
    assert resp.json() == {"result": "ok", "version": "v0.0.1-abc123"}

    urlopen.assert_called_once()
    req = urlopen.call_args.args[0]
    assert req.full_url == f"http://{HOST}:80/firmware"
    assert req.get_method() == "POST"
    assert req.get_header("Content-type") == "application/octet-stream"
    assert req.data == IMAGE_BYTES
    expected_auth = "Basic " + base64.b64encode(
        b"admin:test-password"
    ).decode()
    assert req.get_header("Authorization") == expected_auth
    assert urlopen.call_args.kwargs["timeout"] == 60.0


def test_upload_firmware_respects_custom_timeout(client, tmp_path):
    """An explicit upload timeout overrides the 60 s default."""
    image = tmp_path / "firmware.bin"
    image.write_bytes(IMAGE_BYTES)

    with patch(
            "urllib.request.urlopen", return_value=_fake_response()
        ) as urlopen:
        client.upload_firmware(image, timeout=120.0)

    assert urlopen.call_args.kwargs["timeout"] == 120.0


def test_post_binary_uses_octet_stream_and_client_timeout(client):
    """post_binary() sends raw bytes with octet-stream and default timeout."""
    client = CamClient(host=HOST, password=PASSWORD, timeout=25.0)
    with patch(
            "urllib.request.urlopen", return_value=_fake_response()
        ) as urlopen:
        resp = client.post_binary("/firmware", IMAGE_BYTES)

    assert resp.status == 200
    req = urlopen.call_args.args[0]
    assert req.full_url == f"http://{HOST}:80/firmware"
    assert req.get_method() == "POST"
    assert req.get_header("Content-type") == "application/octet-stream"
    assert req.data == IMAGE_BYTES
    assert urlopen.call_args.kwargs["timeout"] == 25.0


@pytest.mark.parametrize("status", [400, 401, 409, 413, 500])
def test_upload_firmware_returns_http_error_response(client, tmp_path, status):
    """HTTP error statuses come back as CamResponse, not exceptions."""
    image = tmp_path / "firmware.bin"
    image.write_bytes(IMAGE_BYTES)
    error_body = b'{"error":"upload rejected"}'
    headers = {"Content-Type": "application/json"}

    def _raise(req, timeout):
        raise urllib.error.HTTPError(
            req.full_url, status, "error", headers, io.BytesIO(error_body)
        )

    with patch("urllib.request.urlopen", side_effect=_raise):
        resp = client.upload_firmware(image)

    assert resp.status == status
    assert resp.body == error_body
    assert resp.header("Content-Type") == "application/json"


@pytest.mark.parametrize(
    "cause",
    [
        urllib.error.URLError(socket.error("connection refused")),
        socket.timeout("timed out"),
        ConnectionResetError("connection reset by peer"),
    ],
)
def test_upload_firmware_raises_cam_client_error_on_connection_failure(
        client, tmp_path, cause):
    """Connection failures raise CamClientError with the underlying reason."""
    image = tmp_path / "firmware.bin"
    image.write_bytes(IMAGE_BYTES)

    with patch("urllib.request.urlopen", side_effect=cause):
        with pytest.raises(CamClientError, match="connection failed"):
            client.upload_firmware(image)


def test_upload_firmware_missing_image_raises_file_not_found(client, tmp_path):
    """A missing image path fails before any network request is made."""
    with patch(
            "urllib.request.urlopen", return_value=_fake_response()
        ) as urlopen:
        with pytest.raises(FileNotFoundError):
            client.upload_firmware(tmp_path / "missing.bin")
    urlopen.assert_not_called()


def test_post_form_preserves_urlencoded_default(client):
    """Existing form POSTs keep urlencoded Content-Type and Basic auth."""
    with patch(
            "urllib.request.urlopen", return_value=_fake_response()
        ) as urlopen:
        resp = client.post_form("/update", {"config": "[camera]\nfps=10\n"})

    assert resp.status == 200
    req = urlopen.call_args.args[0]
    assert req.full_url == f"http://{HOST}:80/update"
    assert req.get_method() == "POST"
    assert req.get_header("Content-type") == \
        "application/x-www-form-urlencoded"
    assert req.data == b"config=%5Bcamera%5D%0Afps%3D10%0A"
    expected_auth = "Basic " + base64.b64encode(
        b"admin:test-password"
    ).decode()
    assert req.get_header("Authorization") == expected_auth


def test_get_sends_no_content_type(client):
    """GET requests remain bodyless with no Content-Type header."""
    with patch(
            "urllib.request.urlopen", return_value=_fake_response()
        ) as urlopen:
        resp = client.get("/status")

    assert resp.status == 200
    req = urlopen.call_args.args[0]
    assert req.get_method() == "GET"
    assert req.data is None
    assert req.get_header("Content-type") is None


def test_request_accepts_explicit_content_type(client):
    """_request() honors a caller-supplied content type for bodied POSTs."""
    with patch(
            "urllib.request.urlopen", return_value=_fake_response()
        ) as urlopen:
        client._request(
            "POST", "/custom", body=b"payload", timeout=None,
            content_type="text/plain",
        )

    req = urlopen.call_args.args[0]
    assert req.get_header("Content-type") == "text/plain"
    assert req.data == b"payload"
