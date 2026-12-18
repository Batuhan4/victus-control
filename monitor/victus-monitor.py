#!/usr/bin/env python3
"""Victus Control temperature monitor.

Runs as a per-user systemd service inside the desktop session and watches the
backend's temperature / fan / mode state over the control socket. Fires desktop
notifications when the machine is hot but cooling is not engaged, or when a
temperature is critically high.

It intentionally lives in the user session (not the privileged backend):
- notify-send needs the session D-Bus, which the user already has.
- The backend only samples temperatures while Better Auto is running, so it
  cannot observe the "hot while in MANUAL mode" case this monitor is meant to
  catch. Polling here covers every fan mode.

No root, no sudo, no desktop-specific assumptions beyond a running notification
daemon (KDE, GNOME, etc. all provide one).
"""

from concurrent.futures import ThreadPoolExecutor
import math
import shutil
import socket
import struct
import subprocess
import sys
import time

SOCKET_PATH = "/run/victus-control/victus_backend.sock"
POLL_INTERVAL_S = 3.0

# Per-component thresholds (°C). GPU numbers are lower than CPU because a mobile
# dGPU thermal-throttles far earlier (~87°C on an RTX 4060), so a 100°C GPU
# "critical" would never fire.
CPU_HOT_C = 83.0        # cooling-not-engaged warning trigger
GPU_HOT_C = 83.0

# A fan is considered "not spinning up" below this RPM.
FAN_IDLE_RPM = 2200

# Hysteresis: after a category fires, it re-arms only once the driving
# temperature falls this far below the threshold, so readings that hover near a
# limit don't produce a stream of notifications.
REARM_MARGIN_C = 5.0

# Hard rate limit per category regardless of hysteresis (seconds).
RATE_LIMIT_S = 60.0

# Consecutive firings of one category back off: 60 s, then 2 min, 4 min, ...
# capped at BACKOFF_MAX_S. Hysteresis alone does not stop the monotony, because
# a machine parked just above a threshold keeps dipping into the re-arm window
# and climbing back out, which yields one alert a minute for hours.
#
# Only an observed stretch of cool readings ends the streak. Time spent
# above the limit, with missing data or waiting out backoff is not cooling.
BACKOFF_MAX_S = 3600.0
BACKOFF_RESET_S = 900.0
MAX_BACKOFF_STEPS = math.ceil(math.log2(BACKOFF_MAX_S / RATE_LIMIT_S))
RETRY_S = 15.0

# How long the daemon should keep a bubble on screen.
NOTIFY_TIMEOUT_MS = "5000"

# Sustained-temperature alert thresholds: fire if temp stays above threshold
# for the given duration continuously.
CPU_SUSTAINED_85_SECS = 12.0
CPU_SUSTAINED_90_SECS = 9.0
CPU_SUSTAINED_95_SECS = 6.0
CPU_SUSTAINED_100_SECS = 3.0
GPU_SUSTAINED_80_SECS = 12.0
GPU_SUSTAINED_85_SECS = 9.0

APP_NAME = "Victus Control"


def _select_clock(clock):
    """Choose one monotonic time base for observations and delivery deadlines."""
    try:
        clock_id = clock.CLOCK_BOOTTIME
        read = clock.clock_gettime
        read(clock_id)  # The host kernel must support the advertised clock.
    except (AttributeError, OSError):
        return clock.monotonic
    return lambda: read(clock_id)


# Linux CLOCK_MONOTONIC stops during suspend: samples on either side of
# sleep must not look like a continuous stretch of observed heat or cooling.
_elapsed = _select_clock(time)


def _recv_exact(sock, n):
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("socket closed")
        buf += chunk
    return buf


def query(command):
    """Send one command over the control socket and return the trimmed reply.

    Returns None on any I/O error (backend down, socket missing, etc.) so the
    caller can simply skip a tick rather than crash the service.
    """
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(4.0)
            s.connect(SOCKET_PATH)
            payload = command.encode()
            s.sendall(struct.pack("<I", len(payload)) + payload)
            (resp_len,) = struct.unpack("<I", _recv_exact(s, 4))
            if resp_len == 0 or resp_len > 4096:
                return None
            return _recv_exact(s, resp_len).decode(errors="replace").strip()
    except (OSError, ConnectionError, struct.error):
        return None


def parse_temp(reply):
    """Backend returns an integer, 'IDLE' (suspended GPU), or 'ERROR: ...'."""
    if reply is None or reply == "IDLE" or reply.startswith("ERROR"):
        return None
    try:
        temp = float(reply)
        return temp if math.isfinite(temp) else None
    except ValueError:
        return None


def parse_rpm(reply):
    if reply is None or reply.startswith("ERROR"):
        return None
    try:
        rpm = int(reply)
        return rpm if rpm >= 0 else None
    except ValueError:
        return None


def _backoff_s(fire_count):
    """Cap the exponent as well as the result on long-running desktops."""
    steps = min(max(0, fire_count - 1), MAX_BACKOFF_STEPS)
    return min(RATE_LIMIT_S * (2 ** steps), BACKOFF_MAX_S)


def notify(previous, summary, body):
    """Return a valid replacement ID on success, None on delivery failure.

    Request normal urgency so desktops can honor the timeout. Replacement and
    expiry are ultimately up to the notification server.
    """
    cmd = ["notify-send", "-a", APP_NAME, "-u", "normal",
           "-t", NOTIFY_TIMEOUT_MS, "-i", "sensors-temperature-symbolic"]
    if previous is not None:
        cmd += ["-r", str(previous)]
    cmd += ["-p", summary, body]

    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=5.0)
    except (OSError, subprocess.SubprocessError, UnicodeError):
        return None
    assigned = result.stdout.strip()
    if (result.returncode == 0 and 1 <= len(assigned) <= 10
            and assigned.isascii() and assigned.isdecimal()):
        value = int(assigned)
        if 0 < value <= 0xffffffff:
            return value
    return None


def _deliver(previous, summary, body):
    assigned = notify(previous, summary, body)
    return assigned, _elapsed()


class Alert:
    """One threshold's dwell, hysteresis and successful-delivery history."""

    def __init__(self, threshold_c, required_secs, summary, advice=""):
        self.threshold_c = threshold_c
        self.required_secs = required_secs
        self.summary = summary
        self.advice = advice
        self.armed = True
        self.above_since = None
        self.cool_since = None
        self.last_sample = None
        self.last_fired = None
        self.fire_count = 0
        self.retry_at = 0.0

    def observe(self, temp, now):
        # An unobserved gap proves neither sustained heat nor continuous cooling.
        if self.last_sample is not None and now - self.last_sample > 2 * POLL_INTERVAL_S:
            self.above_since = None
            self.cool_since = None
        self.last_sample = now
        if temp is None or temp < self.threshold_c:
            self.above_since = None
        elif self.above_since is None:
            self.above_since = now

        if temp is None or temp > self.threshold_c - REARM_MARGIN_C:
            self.cool_since = None
        else:
            self.armed = True
            if self.cool_since is None:
                self.cool_since = now
            elif now - self.cool_since >= BACKOFF_RESET_S:
                self.fire_count = 0
                self.last_fired = None

    def sustained(self, now):
        return self.above_since is not None and now - self.above_since >= self.required_secs

    def ready(self, now):
        return now >= self.retry_at and (
            self.last_fired is None or now - self.last_fired >= _backoff_s(self.fire_count)
        )


class Slot:
    """One bubble per component. Only the polling thread mutates alert state."""

    def __init__(self, *alerts):
        self.alerts = sorted(alerts, key=lambda a: a.threshold_c, reverse=True)
        self.notify_id = None
        self.replacement_failed = False
        self.pending = None

    def sample(self, temp, now):
        if self.pending is not None:
            alert, future = self.pending
            if future.done():
                self.pending = None
                assigned, finished = future.result()
                if assigned is None:
                    # Retry a transient failure with the same ID. After two
                    # failed replacements the server may no longer know it;
                    # let the next scheduled attempt request a fresh ID.
                    if self.replacement_failed:
                        self.notify_id = None
                    self.replacement_failed = self.notify_id is not None
                    alert.armed = True
                    alert.retry_at = finished + RETRY_S
                else:
                    self.notify_id = assigned
                    self.replacement_failed = False
                    alert.last_fired = finished
                    alert.fire_count += 1

        # Even while a delivery is pending or fans are active, sample every
        # threshold. A failed send must not require another cold/hot cycle.
        for alert in self.alerts:
            alert.observe(temp, now)
        if self.pending is not None:
            return None
        for alert in self.alerts:
            # Never overwrite a still-active hotter alert with a milder one
            # whose longer dwell expires on a later tick.
            if not alert.armed:
                return None
            if alert.sustained(now):
                return alert if alert.ready(now) else None
        return None

    def send(self, pool, alert, body):
        # Reserve this slot, not a successful firing. A cool sample during
        # delivery can still re-arm it; a failure releases it for retry.
        future = pool.submit(_deliver, self.notify_id, alert.summary, body)
        self.pending = alert, future
        alert.armed = False

    def check_temperature(self, pool, component, temp):
        alert = self.sample(temp, _elapsed())
        if alert is not None:
            self.send(pool, alert,
                      f"{component} at least {alert.threshold_c:.0f} °C for "
                      f"{alert.required_secs:.0f} s (now {temp:.0f} °C). {alert.advice}")


def monitor(pool):
    cpu_slot = Slot(
        Alert(85, CPU_SUSTAINED_85_SECS, "CPU running hot", "Check active workloads."),
        Alert(90, CPU_SUSTAINED_90_SECS, "CPU very hot", "Close heavy workloads."),
        Alert(95, CPU_SUSTAINED_95_SECS, "CPU critical temperature",
              "Close heavy workloads immediately."),
        Alert(100, CPU_SUSTAINED_100_SECS, "CPU dangerously hot",
              "System may throttle or shut down."),
    )
    gpu_slot = Slot(
        Alert(80, GPU_SUSTAINED_80_SECS, "GPU running hot", "Check active workloads."),
        Alert(85, GPU_SUSTAINED_85_SECS, "GPU critical temperature",
              "Close heavy workloads immediately."),
    )
    hot_limit = min(CPU_HOT_C, GPU_HOT_C)
    cooling = Slot(Alert(hot_limit, 0, "Cooling may not keep up"))
    hot_sensors = set()

    while True:
        # Timestamp each temperature when it arrives, not before socket I/O.
        cpu = parse_temp(query("GET_CPU_TEMP"))
        cpu_slot.check_temperature(pool, "CPU", cpu)
        gpu_reply = query("GET_GPU_TEMP")
        gpu = parse_temp(gpu_reply)
        gpu_slot.check_temperature(pool, "GPU", gpu)

        hottest = max((t for t in (cpu, gpu) if t is not None), default=None)
        # A sensor that went missing while hot cannot prove cooling. An
        # absent optional sensor that never ran hot must not block re-arming.
        for name, reading in (("CPU", cpu), ("GPU", gpu)):
            if reading is not None and reading >= hot_limit:
                hot_sensors.add(name)
            elif reading is not None and reading <= hot_limit - REARM_MARGIN_C:
                hot_sensors.discard(name)
        if gpu_reply == "IDLE":
            hot_sensors.discard("GPU")
        if hot_sensors and hottest is not None and hottest < hot_limit:
            hottest = None
        alert = cooling.sample(hottest, _elapsed())
        mode = query("GET_FAN_MODE")
        fan1 = parse_rpm(query("GET_FAN_SPEED 1"))
        fan2 = parse_rpm(query("GET_FAN_SPEED 2"))
        fans_idle = (
            (fan1 is not None and fan1 < FAN_IDLE_RPM) and
            (fan2 is not None and fan2 < FAN_IDLE_RPM)
        )
        if alert is not None and (fans_idle or mode == "MANUAL"):
            reason = "fan mode is MANUAL" if mode == "MANUAL" else "the fans are barely spinning"
            cooling.send(pool, alert,
                         f"{'CPU' if hottest == cpu else 'GPU'} is at {hottest:.0f} °C "
                         f"but {reason}. Consider Better Auto or a higher fan speed.")

        time.sleep(POLL_INTERVAL_S)


def main():
    if shutil.which("notify-send") is None:
        print("victus-monitor: notify-send not found (install libnotify); exiting",
              file=sys.stderr)
        return 1

    print("victus-monitor: watching temperatures", file=sys.stderr)
    # One in-flight job per slot, no backlog and no waiting in the poll loop.
    with ThreadPoolExecutor(max_workers=3) as pool:
        monitor(pool)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        pass
