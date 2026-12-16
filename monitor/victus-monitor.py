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
# A streak resets only after a category stays quiet for BACKOFF_RESET_S *beyond*
# the backoff it was already owed. Comparing against a bare interval instead
# would let a long backoff satisfy its own reset condition and drop the delay
# straight back to RATE_LIMIT_S, capping the ladder at that interval forever.
BACKOFF_MAX_S = 3600.0
BACKOFF_RESET_S = 900.0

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
        return float(reply)
    except ValueError:
        return None


def parse_rpm(reply):
    if reply is None or reply.startswith("ERROR"):
        return None
    try:
        return int(reply)
    except ValueError:
        return None


def _backoff_s(fire_count):
    """Quiet period required before a category that has already fired
    `fire_count` times may fire again."""
    return min(RATE_LIMIT_S * (2 ** max(0, fire_count - 1)), BACKOFF_MAX_S)


# Notification id the daemon assigned to each slot, so the next alert for that
# slot can refresh the existing bubble instead of posting another one.
_notify_ids = {}


def notify(slot, summary, body):
    """Post, or refresh in place, the one notification belonging to `slot`.

    Always urgency=normal: most notification daemons (GNOME's Shell included)
    ignore -t on critical-urgency notifications and leave them on screen until
    dismissed, defeating the timeout below.

    Expiring a bubble only takes it off the screen -- GNOME and Cinnamon both
    keep it in the notification tray afterwards. So each slot also reuses its
    notification id via --replace-id: the daemon then updates that one entry
    rather than appending a new one, and the tray holds at most one item per
    slot however long the machine runs unattended. Without this, hours of
    hovering near a threshold leave hundreds of entries to dismiss by hand.
    """
    cmd = ["notify-send", "-a", APP_NAME, "-u", "normal",
           "-t", NOTIFY_TIMEOUT_MS, "-i", "sensors-temperature-symbolic"]
    previous = _notify_ids.get(slot)
    if previous is not None:
        cmd += ["-r", str(previous)]
    cmd += ["-p", summary, body]

    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=5.0)
    except (OSError, subprocess.SubprocessError):
        return
    # -p echoes the id the daemon used. A daemon restart invalidates it, and the
    # spec says an unknown replace-id is simply treated as a new notification.
    assigned = result.stdout.strip()
    if assigned.isdigit():
        _notify_ids[slot] = int(assigned)


class Category:
    """Tracks per-alert hysteresis + rate limiting."""

    def __init__(self, threshold_c):
        self.threshold_c = threshold_c
        self.armed = True
        self.last_fired = 0.0
        self.fire_count = 0

    def should_fire(self, driving_temp_c, now):
        if driving_temp_c is None:
            return False
        # Re-arm once we've cooled well below the threshold.
        if not self.armed and driving_temp_c <= self.threshold_c - REARM_MARGIN_C:
            self.armed = True
        if not self.armed:
            return False
        if driving_temp_c < self.threshold_c:
            return False
        if now - self.last_fired >= _backoff_s(self.fire_count) + BACKOFF_RESET_S:
            self.fire_count = 0
        if now - self.last_fired < _backoff_s(self.fire_count):
            return False
        self.armed = False
        self.last_fired = now
        self.fire_count += 1
        return True


class SustainedAlert:
    """Fires when temp stays above threshold continuously for required_secs.

    Resets the timer as soon as temp drops below (threshold - REARM_MARGIN_C),
    so a brief dip prevents a re-fire until the temp climbs and holds again.
    Rate-limited independently per instance.
    """

    def __init__(self, threshold_c, required_secs):
        self.threshold_c = threshold_c
        self.required_secs = required_secs
        self.above_since = None   # monotonic timestamp when streak started
        self.last_fired = 0.0
        self.armed = True
        self.fire_count = 0

    def update(self, temp_c, now):
        """Call every poll tick. Returns True exactly when alert should fire."""
        if temp_c is None:
            self.above_since = None
            return False

        if not self.armed:
            if temp_c <= self.threshold_c - REARM_MARGIN_C:
                self.armed = True
            return False

        if temp_c >= self.threshold_c:
            if self.above_since is None:
                self.above_since = now
            elapsed = now - self.above_since
            if now - self.last_fired >= _backoff_s(self.fire_count) + BACKOFF_RESET_S:
                self.fire_count = 0
            if (elapsed >= self.required_secs
                    and now - self.last_fired >= _backoff_s(self.fire_count)):
                self.last_fired = now
                self.fire_count += 1
                self.above_since = None
                self.armed = False
                return True
        elif temp_c <= self.threshold_c - REARM_MARGIN_C:
            self.above_since = None

        return False


def main():
    if shutil.which("notify-send") is None:
        print("victus-monitor: notify-send not found (install libnotify); exiting",
              file=sys.stderr)
        return 1

    cooling = Category(min(CPU_HOT_C, GPU_HOT_C))

    cpu_85 = SustainedAlert(85.0, CPU_SUSTAINED_85_SECS)
    cpu_90 = SustainedAlert(90.0, CPU_SUSTAINED_90_SECS)
    cpu_95 = SustainedAlert(95.0, CPU_SUSTAINED_95_SECS)
    cpu_100 = SustainedAlert(100.0, CPU_SUSTAINED_100_SECS)
    gpu_80 = SustainedAlert(80.0, GPU_SUSTAINED_80_SECS)
    gpu_85 = SustainedAlert(85.0, GPU_SUSTAINED_85_SECS)

    print("victus-monitor: watching temperatures", file=sys.stderr)

    while True:
        now = time.monotonic()

        cpu = parse_temp(query("GET_CPU_TEMP"))
        gpu = parse_temp(query("GET_GPU_TEMP"))
        mode = query("GET_FAN_MODE")
        fan1 = parse_rpm(query("GET_FAN_SPEED 1"))
        fan2 = parse_rpm(query("GET_FAN_SPEED 2"))

        # Sustained-temperature alerts (fire regardless of fan/mode state).
        if cpu_85.update(cpu, now):
            notify("cpu",
                   "CPU running hot",
                   f"CPU above 85 °C for {CPU_SUSTAINED_85_SECS:.0f} s (now {cpu:.0f} °C). "
                   f"Check active workloads.")

        if cpu_90.update(cpu, now):
            notify("cpu",
                   "CPU very hot",
                   f"CPU above 90 °C for {CPU_SUSTAINED_90_SECS:.0f} s (now {cpu:.0f} °C). "
                   f"Close heavy workloads.")

        if cpu_95.update(cpu, now):
            notify("cpu",
                   "CPU critical temperature",
                   f"CPU above 95 °C for {CPU_SUSTAINED_95_SECS:.0f} s (now {cpu:.0f} °C). "
                   f"Close heavy workloads immediately.")

        if cpu_100.update(cpu, now):
            notify("cpu",
                   "CPU dangerously hot",
                   f"CPU above 100 °C for {CPU_SUSTAINED_100_SECS:.0f} s (now {cpu:.0f} °C). "
                   f"System may throttle or shut down.")

        if gpu_80.update(gpu, now):
            notify("gpu",
                   "GPU running hot",
                   f"GPU above 80 °C for {GPU_SUSTAINED_80_SECS:.0f} s (now {gpu:.0f} °C). "
                   f"Check active workloads.")

        if gpu_85.update(gpu, now):
            notify("gpu",
                   "GPU critical temperature",
                   f"GPU above 85 °C for {GPU_SUSTAINED_85_SECS:.0f} s (now {gpu:.0f} °C). "
                   f"Close heavy workloads immediately.")

        # Cooling-not-engaged warning: hot, but the fans aren't ramping — either
        # they're idling or the user is in MANUAL mode with low fan speeds.
        hottest = max([t for t in (cpu, gpu) if t is not None], default=None)
        fans_idle = (
            (fan1 is not None and fan1 < FAN_IDLE_RPM) and
            (fan2 is not None and fan2 < FAN_IDLE_RPM)
        )
        cooling_not_engaged = fans_idle or (mode == "MANUAL")

        if hottest is not None and cooling_not_engaged and cooling.should_fire(hottest, now):
            reason = "fan mode is MANUAL" if mode == "MANUAL" else "the fans are barely spinning"
            notify("cooling",
                   "Cooling may not keep up",
                   f"{'CPU' if hottest == cpu else 'GPU'} is at {hottest:.0f} °C "
                   f"but {reason}. Consider Better Auto or a higher fan speed.")

        time.sleep(POLL_INTERVAL_S)

    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        pass
