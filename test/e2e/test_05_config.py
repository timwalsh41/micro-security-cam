"""E2E: config get/set over the web transport on real hardware."""
import time

import camclient

from conftest import parse_ini_values


def test_config_get_value_round_trip(client, guard):
    """A set value reads back, and the guard restores the original."""
    key = "camera.jpeg_quality"
    original = client.config_get_value(key)
    changed = "63" if original != "63" else "10"

    guard.set_config(key, changed)
    assert client.config_get_value(key) == changed


def test_config_set_value_string_key_idempotent(client):
    """Plain string keys accept a set (regression: the device used to
    answer INVALID_ARGS for every key/value pair). Setting the current
    value back is a round trip with no configuration change."""
    key = "wifi.ssid"
    original = client.config_get_value(key)
    client.config_set_value(key, original)
    assert client.config_get_value(key) == original


def test_config_set_value_range_rejection(client, guard):
    """Out-of-range values are refused and leave the key unchanged."""
    key = "web.max_streams"
    original = client.config_get_value(key)
    resp = client.control_raw(
        "config_set_value", extra={"key": key, "value": "5"}
    )
    assert resp.status == 200
    data = resp.json()
    assert data.get("result") == "error", \
        f"out-of-range value was accepted: {data!r}"
    assert client.config_get_value(key) == original


def test_config_get_value_unknown_key_rejected(client):
    """Reading an unknown key is an INVALID_ARGS error, not a crash."""
    resp = client.control_raw(
        "config_get_value", extra={"key": "nosuch.key"}
    )
    assert resp.status == 200
    assert resp.json().get("result") == "error"


def test_config_set_value_unknown_key_rejected(client):
    """Writing an unknown key is an INVALID_ARGS error, not a crash."""
    resp = client.control_raw(
        "config_set_value", extra={"key": "nosuch.key", "value": "1"}
    )
    assert resp.status == 200
    assert resp.json().get("result") == "error"


def test_config_time_keys_round_trip(client, guard):
    """The [time] keys round-trip through the value API (MSC-002)."""
    guard.set_config("time.ntp_mode", "startup")
    guard.set_config("time.ntp_server", "time.google.com")

    assert client.config_get_value("time.ntp_mode") == "startup"
    assert client.config_get_value("time.ntp_server") == "time.google.com"


def test_config_ntp_mode_invalid_rejected(client, guard):
    """An unrecognized time.ntp_mode value is refused and leaves the
    live key unchanged."""
    original = client.config_get_value("time.ntp_mode")
    resp = client.control_raw(
        "config_set_value",
        extra={"key": "time.ntp_mode", "value": "sometimes"},
    )
    assert resp.status == 200
    assert resp.json().get("result") == "error", \
        f"invalid ntp_mode was accepted: {resp.json()!r}"
    assert client.config_get_value("time.ntp_mode") == original


def test_ntp_sync_sets_clock(client, guard):
    """cmd=ntp_sync syncs the wall clock against a reachable server.

    The on-demand command works regardless of time.ntp_mode, so the
    server is configured but auto sync is left as found.
    """
    guard.set_config("time.ntp_mode", "off")

    data = client.ntp_sync(timeout=15.0)
    assert data.get("synced") is True, \
        f"ntp_sync did not complete against a reachable server: {data!r}"

    device_time = data.get("time")
    assert isinstance(device_time, (int, float))
    # The device clock should now agree with the host within a
    # generous skew bound (round trips + SNTP application latency).
    assert abs(device_time - time.time()) < 120, \
        f"device clock {device_time} diverges from host {time.time()}"


def test_config_full_ini_round_trip(client, guard):
    """The full INI dump parses into the same key the value API sees."""
    values = parse_ini_values(client.config())
    assert "camera.jpeg_quality" in values
    assert values["camera.jpeg_quality"] == \
        client.config_get_value("camera.jpeg_quality")
