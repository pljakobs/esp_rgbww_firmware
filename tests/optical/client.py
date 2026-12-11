"""HTTP client for the Lightinator rig: color API, config, FD flicker capture.

Uses only the standard library (urllib) so the harness has no dependencies
beyond numpy for the analysis layer.
"""

from __future__ import annotations

import array
import hashlib
import json
import os
import sys
import time
import urllib.error
import urllib.request
from dataclasses import dataclass
from typing import Any

from . import config

try:  # Optional: only needed for the binary websocket sample stream.
    from websockets.sync.client import connect as _ws_connect
except ImportError:  # pragma: no cover - exercised only on hosts without websockets
    _ws_connect = None


class RigError(RuntimeError):
    """A rig-level failure with a human-readable explanation."""

    def __init__(self, message: str, status: int | None = None):
        super().__init__(message)
        self.status = status


class _StreamingUnavailable(RuntimeError):
    """The websocket streaming path is not available; fall back to HTTP."""


@dataclass
class CaptureResult:
    state: str
    error: str
    sample_count: int
    sample_rate_hz: float
    sample_period_us: int
    gain: int
    fd_time: int
    duration_ms: int
    stats: dict[str, Any]
    samples: list[int]


class LightinatorClient:
    def __init__(self, host: str, timeout: float = config.HTTP_TIMEOUT_S):
        self.base_url = host if host.startswith("http") else f"http://{host}"
        self.timeout = timeout
        self.light_index: int | None = None
        self.light_id: str | None = None
        self.light_name: str | None = None
        self.password = getattr(config, "RIG_PASSWORD", os.environ.get("LIGHTINATOR_RIG_PASSWORD"))
        self._streaming_fallback_warned = False
        self._ws_id = 0

    # -- low-level ---------------------------------------------------------
    def request(self, method: str, path: str, body: dict | None = None) -> dict:
        url = f"{self.base_url}{path}"
        data = json.dumps(body, ensure_ascii=False).encode("utf-8") if body is not None else None
        request = urllib.request.Request(url, data=data, method=method)
        if data is not None:
            request.add_header("Content-Type", "application/json; charset=utf-8")
        try:
            with urllib.request.urlopen(request, timeout=self.timeout) as response:
                payload = response.read().decode("utf-8")
        except urllib.error.HTTPError as error:
            detail = error.read().decode("utf-8", errors="replace")
            raise RigError(f"{method} {path} failed: HTTP {error.code}: {detail}", status=error.code) from error
        except OSError as error:
            raise RigError(f"{method} {path} failed: {error}") from error
        return json.loads(payload) if payload else {}

    def ping(self) -> bool:
        try:
            self.request("GET", "/ping")
            return True
        except RigError:
            return False

    # -- configuration -----------------------------------------------------
    def get_config(self) -> dict:
        return self.request("GET", "/config")

    def post_config(self, update: dict) -> None:
        self.request("POST", "/config", update)

    def restart(self) -> None:
        """Restart the controller and wait until it answers /ping again."""
        self.request("POST", "/system", {"cmd": "restart"})
        time.sleep(config.RESTART_GRACE_S)
        deadline = time.monotonic() + config.RESTART_TIMEOUT_S
        while time.monotonic() < deadline:
            if self.ping():
                return
            time.sleep(1.0)
        raise RigError("device did not come back after restart")

    def get_spread_spectrum(self) -> dict:
        return self.get_config()["hardware"]["pwm"]["spreadSpectrum"]

    def set_spread_spectrum(self, mode: str | None = None, gate: int | None = None) -> None:
        """Update PWM spread-spectrum settings and restart to apply them."""
        update: dict[str, Any] = {}
        if mode is not None:
            update["mode"] = mode
        if gate is not None:
            update["gate"] = gate
        if not update:
            return
        self.post_config({"hardware": {"pwm": {"spreadSpectrum": update}}})
        self.restart()

    # -- virtual light handling ---------------------------------------------
    def lights(self) -> list[dict]:
        return self.get_config()["hardware"]["configuration"].get("lights", [])

    def resolve_light(self, name: str) -> None:
        """Resolve a virtual light by NAME (UTF-8 aware) to its index/id."""
        lights = self.lights()
        matches = [light for light in lights if light.get("name") == name]
        if not matches:
            available = ", ".join(repr(light.get("name", "?")) for light in lights) or "none"
            raise RigError(
                f"virtual light {name!r} not found on {self.base_url}; configured lights: {available}"
            )
        light = matches[0]
        self.light_index = int(light["index"])
        self.light_id = light.get("id")
        self.light_name = name

    def sanity_check_light(self) -> None:
        """Verify the resolved light is controllable: set a brightness, read it back."""
        assert self.light_index is not None, "resolve_light must run first"
        self.set_brightness(30, transition_ms=0)
        time.sleep(0.5)
        value = self.get_brightness()
        if abs(value - 30) > 2:
            raise RigError(
                f"light {self.light_name!r} (index {self.light_index}) did not accept a "
                f"brightness command: set 30, read back {value}"
            )
        self.set_brightness(0, transition_ms=0)

    # -- color commands (always addressed to the resolved light) ------------
    def _light_params(self) -> dict:
        if self.light_index is None:
            raise RigError("no light resolved; call resolve_light first")
        return {"light": self.light_index}

    def _post_color(self, body: dict) -> None:
        """POST /color, retrying while the device's command queue is full.

        Rapid brightness/transition changes (for example a fade immediately
        after a solid set) can fill the controller's small command queue; the
        command was not accepted, so retrying is safe. Without this the next
        test can run against a stale (off) light and produce near-zero counts.
        """
        deadline = time.monotonic() + config.COLOR_QUEUE_TIMEOUT_S
        delay = 0.1
        while True:
            try:
                self.request("POST", "/color", body)
                return
            except RigError as error:
                full = error.status == 400 and "Queue full" in str(error)
                if not full or time.monotonic() >= deadline:
                    raise
                time.sleep(delay)
                delay = min(delay * 1.5, 1.0)

    def set_brightness(self, percent: float, transition_ms: int = 0) -> None:
        # "single" replaces any in-flight transition; "front_reset" makes the
        # controller replay the ramp a second time on this firmware.
        body = {
            **self._light_params(),
            "hsv": {"h": 0, "s": 0, "v": percent},
            "t": transition_ms,
            "cmd": "solid",
            "q": "single",
        }
        self._post_color(body)

    def fade_brightness(self, from_percent: float, to_percent: float, duration_ms: int) -> None:
        # Use the explicit "fade from the current colour" form: the hsv.from
        # variant is rejected by current firmware (the fade result is not
        # propagated, so it always reports "Queue full"). Establish the start
        # level first, then fade the current colour to the target.
        self.set_brightness(from_percent, transition_ms=0)
        self.wait_brightness(from_percent)
        body = {
            **self._light_params(),
            "hsv": {"h": 0, "s": 0, "v": to_percent},
            "t": duration_ms,
            "cmd": "fade",
            "q": "single",
        }
        self._post_color(body)

    def get_brightness(self) -> float:
        response = self.request("GET", f"/color?light={self.light_index}")
        return float(response["hsv"]["v"])

    def wait_brightness(
        self, percent: float, tolerance: float = 1.5, timeout: float = 5.0
    ) -> float:
        """Wait until the controller reports the commanded brightness.

        A queued /color command can be accepted but applied late; capturing
        before the readback agrees would measure the previous (often dark)
        state and look like a sensor fault.
        """
        deadline = time.monotonic() + timeout
        last: float | None = None
        while time.monotonic() < deadline:
            last = self.get_brightness()
            if abs(last - percent) <= tolerance:
                return last
            time.sleep(0.1)
        raise RigError(
            f"light {self.light_name!r} did not reach brightness {percent}: "
            f"read back {last}"
        )

    def light_off(self) -> None:
        self.set_brightness(0, transition_ms=0)

    # -- FD flicker capture --------------------------------------------------
    def start_capture(
        self,
        duration_ms: int,
        gain: int,
        fd_time: int = config.FD_TIME_DEFAULT,
        flash_sigma: int = config.FLASH_SIGMA,
        flash_min_delta: int = config.FLASH_MIN_DELTA,
    ) -> dict:
        body = {
            "duration_ms": duration_ms,
            "gain": gain,
            "fd_time": fd_time,
            "flash_sigma": flash_sigma,
            "flash_min_delta": flash_min_delta,
        }
        # The firmware defers a capture behind an in-flight spectral
        # measurement, so 409 only means another capture is already running
        # (for example a stale one): retry briefly instead of failing.
        for attempt in range(20):
            try:
                return self.request("POST", "/extensions/spectrum-1/flicker_capture", body)
            except RigError as error:
                if error.status != 409 or attempt == 19:
                    raise
                time.sleep(0.3)
        raise RigError("unreachable")

    def wait_capture(self, duration_ms: int) -> dict:
        deadline = time.monotonic() + duration_ms / 1000.0 + 15.0
        time.sleep(duration_ms / 1000.0)
        while time.monotonic() < deadline:
            results = self.request("GET", "/extensions/spectrum-1/flicker_results")
            if results["state"] in ("complete", "error"):
                return results
            time.sleep(0.25)
        raise RigError("flicker capture did not complete in time")

    def fetch_samples(self, total: int) -> list[int]:
        """Fetch the raw capture buffer in bounded chunks."""
        samples: list[int] = []
        while len(samples) < total:
            chunk = self.request(
                "GET",
                f"/extensions/spectrum-1/flicker_samples?offset={len(samples)}&count=256",
            )
            got = chunk["samples"]
            if not got:
                break
            samples.extend(got)
        return samples

    # -- websocket sample stream --------------------------------------------
    def _ws_url(self) -> str:
        base = self.base_url.rstrip("/")
        if base.startswith("https://"):
            return "wss://" + base[len("https://"):] + "/ws"
        if base.startswith("http://"):
            return "ws://" + base[len("http://"):] + "/ws"
        return "ws://" + base + "/ws"

    def _next_ws_id(self) -> int:
        self._ws_id += 1
        return self._ws_id

    def _ws_recv_json(self, ws) -> Any:
        while True:
            message = ws.recv(timeout=self.timeout)
            if isinstance(message, bytes):
                continue
            try:
                return json.loads(message)
            except json.JSONDecodeError:
                continue

    def _ws_request(self, ws, method: str, params: dict, request_id: int) -> Any:
        """Send one JSON-RPC request, completing the auth challenge if needed."""
        request = {"jsonrpc": "2.0", "id": request_id, "method": method, "params": params}
        ws.send(json.dumps(request))
        reply = self._ws_recv_json(ws)
        error = reply.get("error") if isinstance(reply, dict) else None
        if not (isinstance(error, dict) and error.get("code") == -32001):
            return reply
        challenge = error.get("challenge")
        if not challenge:
            raise RigError(f"websocket requires authentication but sent no challenge: {error}")
        # The firmware's challenge/response protocol hashes a single-use
        # challenge with the credential; this is not password storage.
        digest = hashlib.sha256(f"{challenge}:{self.password}".encode()).hexdigest()  # codeql[py/weak-sensitive-data-hashing]
        ws.send(json.dumps({
            "jsonrpc": "2.0",
            "id": self._next_ws_id(),
            "method": "authenticate",
            "params": {"hash": digest},
        }))
        auth = self._ws_recv_json(ws)
        if not isinstance(auth, dict) or "error" in auth:
            raise RigError(f"websocket authentication failed: {auth}")
        request["id"] = self._next_ws_id()
        ws.send(json.dumps(request))
        return self._ws_recv_json(ws)

    def _capture_streaming(
        self,
        duration_ms: int,
        gain: int,
        fd_time: int,
        flash_sigma: int,
        flash_min_delta: int,
        fetch_raw: bool,
    ) -> CaptureResult:
        if _ws_connect is None:
            raise _StreamingUnavailable("the websockets package is not installed")
        params = {
            "duration_ms": duration_ms,
            "gain": gain,
            "fd_time": fd_time,
            "flash_sigma": flash_sigma,
            "flash_min_delta": flash_min_delta,
        }
        try:
            ws = _ws_connect(
                self._ws_url(),
                max_size=None,
                open_timeout=self.timeout,
                close_timeout=2.0,
                ping_interval=None,
            )
        except Exception as error:  # noqa: BLE001 - any connect failure means fall back
            raise _StreamingUnavailable(f"websocket connect failed: {error}") from error
        try:
            try:
                started = self._ws_request(
                    ws, "extensions.flicker_capture", params, self._next_ws_id()
                )
            except (OSError, TimeoutError) as error:
                raise _StreamingUnavailable(f"websocket request failed: {error}") from error
            if not isinstance(started, dict):
                raise _StreamingUnavailable("unexpected websocket start response")
            if "error" in started:
                error = started["error"]
                if error.get("code") == -32601:
                    raise _StreamingUnavailable("device does not support websocket capture streaming")
                raise RigError(
                    f"capture could not be started: {error.get('message', error)}"
                )
            info = started.get("result") or {}

            deadline = time.monotonic() + duration_ms / 1000.0 + 15.0
            payload = bytearray()
            received = 0
            final = None
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    break
                try:
                    message = ws.recv(timeout=remaining)
                except TimeoutError:
                    break
                except Exception as error:  # noqa: BLE001 - connection closed / protocol error
                    raise RigError(f"websocket capture stream failed: {error}") from error
                if isinstance(message, bytes):
                    received += len(message) // 2
                    if fetch_raw:
                        payload.extend(message)
                    continue
                try:
                    envelope = json.loads(message)
                except json.JSONDecodeError:
                    continue
                if envelope.get("method") == "extensions.flicker_result":
                    final = envelope.get("params") or {}
                    break

            if final is None:
                raise RigError("websocket capture did not complete in time")
            if final.get("state") != "complete":
                detail = final.get("error", "unknown error")
                debug = final.get("debug")
                if debug:
                    detail += (
                        f" [ENABLE=0x{debug.get('enable', 0):02x}"
                        f" FD_STATUS=0x{debug.get('fd_status', 0):02x}"
                        f" FIFO_LVL={debug.get('fifo_level', 0)}]"
                    )
                raise RigError(f"capture failed: {detail}")

            sample_count = int(final.get("sample_count", received))
            streamed = int(final.get("streamed_count", received))
            if streamed != sample_count:
                raise RigError(
                    f"capture stream truncated: device sent {streamed} of {sample_count} samples"
                )
            samples = _decode_samples(payload) if fetch_raw else []
            if fetch_raw and len(samples) != sample_count:
                raise RigError(
                    f"capture stream incomplete: decoded {len(samples)} of {sample_count} samples"
                )
            return CaptureResult(
                state=final.get("state", info.get("state", "complete")),
                error=final.get("error", ""),
                sample_count=sample_count,
                sample_rate_hz=float(final.get("sample_rate_hz", info.get("sample_rate_hz", 0.0))),
                sample_period_us=int(final.get("sample_period_us", info.get("sample_period_us", 0))),
                gain=int(final.get("gain", info.get("gain", gain))),
                fd_time=int(final.get("fd_time", info.get("fd_time", fd_time))),
                duration_ms=int(final.get("duration_ms", info.get("duration_ms", duration_ms))),
                stats=final.get("stats") or {},
                samples=samples,
            )
        finally:
            try:
                ws.close()
            except Exception:  # noqa: BLE001 - best effort on a dead connection
                pass

    def capture(
        self,
        duration_ms: int,
        gain: int,
        fd_time: int = config.FD_TIME_DEFAULT,
        fetch_raw: bool = True,
    ) -> CaptureResult:
        """Run a full capture and return stats plus raw samples.

        Samples are streamed over a websocket as binary frames while the capture
        runs, so the device does not have to retain the full 8-16 KB buffer. If
        streaming is unavailable, fall back to the HTTP start/result/samples
        endpoints. The effective sample rate reported by the device is always
        used for the FFT axis.
        """
        if config.STREAM_SAMPLES:
            try:
                return self._capture_streaming(
                    duration_ms,
                    gain,
                    fd_time,
                    config.FLASH_SIGMA,
                    config.FLASH_MIN_DELTA,
                    fetch_raw,
                )
            except _StreamingUnavailable as error:
                if not self._streaming_fallback_warned:
                    print(
                        f"warning: websocket sample streaming unavailable ({error}); "
                        "falling back to HTTP sample fetch"
                    )
                    self._streaming_fallback_warned = True
        return self._capture_http(duration_ms, gain, fd_time, fetch_raw)

    def _capture_http(
        self,
        duration_ms: int,
        gain: int,
        fd_time: int,
        fetch_raw: bool,
    ) -> CaptureResult:
        started = self.start_capture(duration_ms, gain, fd_time)
        if started.get("state") != "capturing":
            raise RigError(f"capture did not start: {started}")
        results = self.wait_capture(duration_ms)
        if results["state"] != "complete":
            detail = results.get("error", "unknown error")
            debug = results.get("debug")
            if debug:
                detail += (
                    f" [ENABLE=0x{debug.get('enable', 0):02x}"
                    f" FD_STATUS=0x{debug.get('fd_status', 0):02x}"
                    f" FIFO_LVL={debug.get('fifo_level', 0)}]"
                )
            raise RigError(f"capture failed: {detail}")
        samples = self.fetch_samples(results["sample_count"]) if fetch_raw else []
        return CaptureResult(
            state=results["state"],
            error=results.get("error", ""),
            sample_count=results["sample_count"],
            sample_rate_hz=float(results["sample_rate_hz"]),
            sample_period_us=results["sample_period_us"],
            gain=results["gain"],
            fd_time=results["fd_time"],
            duration_ms=results["duration_ms"],
            stats=results["stats"],
            samples=samples,
        )


def _decode_samples(payload: bytearray) -> list[int]:
    """Decode the device's raw little-endian uint16 binary frames."""
    values = array.array("H")
    values.frombytes(bytes(payload))
    if sys.byteorder != "little":
        values.byteswap()
    return values.tolist()
