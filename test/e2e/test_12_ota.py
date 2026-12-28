"""E2E: opt-in over-the-air firmware upload on real hardware.

Runs last (numbered 12) and never auto-restores the flashed build:
an OTA replaces the running application, so build-identity preflight
in `conftest.py` must observe the pre-upload build for all earlier
tests. Set both ``CAM_OTA_IMAGE`` (path to the raw firmware image) and
``CAM_OTA_EXPECT_GIT`` (expected git identity of that image) to enable.
"""
import os

import pytest

from conftest import (
    _build_identity_matches,
    _reported_build_identity,
    parse_ini_values,
)
from test_11_reboot import _wait_for_reboot

OTA_IMAGE = os.environ.get("CAM_OTA_IMAGE", "")
OTA_EXPECT_GIT = os.environ.get("CAM_OTA_EXPECT_GIT", "")

pytestmark = pytest.mark.skipif(
    not (OTA_IMAGE and OTA_EXPECT_GIT),
    reason="opt-in OTA e2e requires CAM_OTA_IMAGE and CAM_OTA_EXPECT_GIT",
)


def test_firmware_upload_reboots_into_expected_build_with_config_intact(
        client):
    """Upload a raw image, wait for reboot, and verify identity and config."""
    before_version = client.version()
    before_config = client.config()
    before_values = parse_ini_values(before_config)
    print(
        f"\nOTA: uploading {OTA_IMAGE}; pre-upload build "
        f"{before_version!r}, expecting {OTA_EXPECT_GIT!r}\n"
    )

    resp = client.upload_firmware(OTA_IMAGE)
    assert resp.status == 200, (
        f"firmware upload rejected: HTTP {resp.status} {resp.text()}"
    )

    _wait_for_reboot(client)

    version_data = client.version()
    reported = _reported_build_identity(version_data)
    assert reported and _build_identity_matches(reported, OTA_EXPECT_GIT), (
        f"OTA build identity mismatch: device reports {version_data!r}, "
        f"expected {OTA_EXPECT_GIT!r} (pre-upload {before_version!r})"
    )

    status = client.status()
    assert status.get("ota_status") == "idle", (
        f"expected ota_status == 'idle' after reboot, got {status!r}"
    )

    after_values = parse_ini_values(client.config())
    assert after_values == before_values, (
        "configuration did not survive the OTA update: "
        f"before={before_values!r}, after={after_values!r}"
    )
