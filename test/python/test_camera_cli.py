"""Pure-Python unit tests for the ``ota`` CLI subcommand."""
import json
import os
import sys
from unittest.mock import patch

_SCRIPT_DIR = os.path.abspath(
    os.path.join(os.path.dirname(__file__), "..", "..", "script", "python")
)
if _SCRIPT_DIR not in sys.path:
    sys.path.insert(0, _SCRIPT_DIR)

import camera_cli  # noqa: E402
import camclient  # noqa: E402
from camclient import CamClientError, CamResponse  # noqa: E402

HOST = "device.example"


def _invoke_ota(monkeypatch, path, ip=HOST):
    """Run camera_cli.main() with ``ota PATH`` and return its exit code."""
    monkeypatch.setenv("CAM_PASSWORD", "test-password")
    argv = ["camera_cli.py"]
    if ip is not None:
        argv += ["--ip", ip]
    argv += ["ota", str(path)]
    monkeypatch.setattr(sys, "argv", argv)
    return camera_cli.main()


def test_ota_prints_json_response_and_returns_zero(
        monkeypatch, capsys, tmp_path):
    """A successful upload prints the JSON response and exits 0."""
    image = tmp_path / "firmware.bin"
    image.write_bytes(b"\xe9\x01\x02")
    payload = {"result": "ok", "version": "v0.0.1-abcdef"}

    with patch.object(
        camclient.CamClient, "upload_firmware",
        return_value=CamResponse(200, json.dumps(payload).encode()),
    ) as upload:
        code = _invoke_ota(monkeypatch, image)

    assert code == 0
    assert json.loads(capsys.readouterr().out) == payload
    upload.assert_called_once_with(str(image))


def test_ota_reports_http_error_and_returns_one(
        monkeypatch, capsys, tmp_path):
    """An HTTP error response is printed and exits 1."""
    image = tmp_path / "firmware.bin"
    image.write_bytes(b"\xe9\x01\x02")

    with patch.object(
        camclient.CamClient, "upload_firmware",
        return_value=CamResponse(413, b'{"error":"image too large"}'),
    ):
        code = _invoke_ota(monkeypatch, image)

    assert code == 1
    assert "HTTP 413" in capsys.readouterr().err


def test_ota_reports_connection_error_and_returns_one(
        monkeypatch, capsys, tmp_path):
    """A transport failure is printed and exits 1."""
    image = tmp_path / "firmware.bin"
    image.write_bytes(b"\xe9\x01\x02")

    error = CamClientError("connection failed: timed out")
    error.reason = "timed out"
    with patch.object(
        camclient.CamClient, "upload_firmware", side_effect=error
    ):
        code = _invoke_ota(monkeypatch, image)

    assert code == 1
    assert "Connection failed: timed out" in capsys.readouterr().err


def test_ota_reports_unreadable_image_and_returns_one(
        monkeypatch, capsys, tmp_path):
    """A missing image path fails cleanly before any HTTP request."""
    with patch("urllib.request.urlopen") as urlopen:
        code = _invoke_ota(monkeypatch, tmp_path / "missing.bin")

    assert code == 1
    assert "cannot read firmware image" in capsys.readouterr().err
    urlopen.assert_not_called()


def test_ota_requires_ip_from_flag_or_env(monkeypatch, capsys, tmp_path):
    """Without --ip or CAM_HOST the command exits 1 without uploading."""
    monkeypatch.delenv("CAM_HOST", raising=False)
    monkeypatch.setenv("CAM_PASSWORD", "test-password")
    monkeypatch.setattr(
        sys, "argv", ["camera_cli.py", "ota", str(tmp_path / "fw.bin")]
    )
    with patch.object(camclient.CamClient, "upload_firmware") as upload:
        code = camera_cli.main()

    assert code == 1
    assert "no device address" in capsys.readouterr().err
    upload.assert_not_called()
