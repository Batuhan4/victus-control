"""Run with python3 -B -m unittest discover -s monitor/tests -v.

No backend, D-Bus or hardware required. The polling loop receives scripted
readings and a fake clock. Only the last test needs real worker threads.
"""

from concurrent.futures import Future
import importlib.util
import pathlib
import subprocess
import threading
import unittest
from unittest.mock import Mock, patch


path = pathlib.Path(__file__).resolve().parents[1] / "victus-monitor.py"
spec = importlib.util.spec_from_file_location("victus_monitor", path)
monitor = importlib.util.module_from_spec(spec)
spec.loader.exec_module(monitor)


class InlinePool:
    def submit(self, func, *args):
        future = Future()
        future.set_result(func(*args))
        return future


class EndTrace(Exception):
    pass


def row(cpu, gpu="IDLE", mode="AUTO", fan1=3000, fan2=3000):
    return {
        "GET_CPU_TEMP": str(cpu) if cpu is not None else None,
        "GET_GPU_TEMP": str(gpu) if gpu is not None else None,
        "GET_FAN_MODE": mode,
        "GET_FAN_SPEED 1": str(fan1),
        "GET_FAN_SPEED 2": str(fan2),
    }


def result(stdout, code=0):
    return subprocess.CompletedProcess([], code, stdout=stdout)


class MonitorTests(unittest.TestCase):
    def trace(self, rows, responses=(), delays=None, suspends=None):
        deliveries = []
        tick = 0
        now = 0
        suspended = 0

        def read(command):
            nonlocal now
            if delays:
                now += delays.get((tick, command), 0)
            return rows[tick][command]

        def advance(seconds):
            nonlocal tick, now, suspended
            self.assertEqual(seconds, 3)
            tick += 1
            pause = (suspends or {}).get(tick, 0)
            suspended += pause
            now += seconds + pause
            if tick == len(rows):
                raise EndTrace

        def run(cmd, **kwargs):
            self.assertEqual(kwargs, dict(capture_output=True, text=True, timeout=5.0))
            previous = cmd[cmd.index("-r") + 1] if "-r" in cmd else None
            deliveries.append((now, cmd[-2], previous))
            i = len(deliveries) - 1
            answer = responses[i] if i < len(responses) else result(str(i + 1))
            if isinstance(answer, Exception):
                raise answer
            return answer

        clock = Mock(CLOCK_BOOTTIME=7, clock_gettime=lambda _: now,
                     monotonic=lambda: now - suspended, sleep=advance)
        with patch.object(monitor, "_elapsed", monitor._select_clock(clock)), \
                patch.object(monitor, "time", clock), patch.object(monitor, "query", read), \
                patch.object(monitor.subprocess, "run", run), self.assertRaises(EndTrace):
            monitor.monitor(InlinePool())
        return deliveries

    def test_steady_heat_never_downgrades_or_crosses_slots(self):
        hot = row(105, 86, "MANUAL")
        cool = row(70, 60)
        self.assertEqual(self.trace([hot] * 5 + [cool] * 21 + [hot] * 6), [
            (0, "Cooling may not keep up", None),
            (3, "CPU dangerously hot", None),
            (9, "GPU critical temperature", None),
            (78, "Cooling may not keep up", "1"),
            (81, "CPU dangerously hot", "2"),
            (87, "GPU critical temperature", "3"),
        ])

    def test_each_sustained_boundary(self):
        for reading, when, title in [
            (row(85), 12, "CPU running hot"),
            (row(90), 9, "CPU very hot"),
            (row(95), 6, "CPU critical temperature"),
            (row(100), 3, "CPU dangerously hot"),
            (row(60, 80), 12, "GPU running hot"),
            (row(60, 85), 9, "GPU critical temperature"),
        ]:
            with self.subTest(title=title):
                self.assertEqual(self.trace([reading] * 10), [(when, title, None)])

    def test_escalation_and_genuine_mild_episode_after_clear(self):
        rows = [row(86)] * 5 + [row(105)] * 5 + [row(70)] * 16 + [row(86)] * 5
        self.assertEqual(self.trace(rows), [
            (12, "CPU running hot", None),
            (18, "CPU dangerously hot", "1"),
            (90, "CPU running hot", "2"),
        ])

    def test_hysteresis_is_not_a_dwell_allowance(self):
        for interrupt in (84, None, "nan", "inf", "ERROR: unavailable"):
            with self.subTest(interrupt=interrupt):
                rows = [row(85)] * 4 + [row(interrupt)] + [row(85)] * 5
                self.assertEqual(self.trace(rows), [(27, "CPU running hot", None)])

    def test_timestamps_follow_sensor_replies(self):
        # Slow first query must not count towards the CPU dwell.
        self.assertEqual(self.trace([row(85)] * 5, delays={(0, "GET_CPU_TEMP"): 4}),
                         [(16, "CPU running hot", None)])

    def test_poll_gap_restarts_cpu_and_gpu_dwell(self):
        # Samples at 0, 3, 10, 13, ...: only the stretch from 10 is continuous.
        self.assertEqual(self.trace([row(85, 80)] * 7, delays={(2, "GET_CPU_TEMP"): 4}), [
            (22, "CPU running hot", None),
            (22, "GPU running hot", None),
        ])

    def test_suspend_restarts_both_temperature_dwells(self):
        # Awake clock: 0, 3, 6, 9, ...; boot clock jumps an hour at tick 3.
        self.assertEqual(self.trace([row(85, 80)] * 8, suspends={3: 3600}), [
            (3621, "CPU running hot", None), (3621, "GPU running hot", None),
        ])

    def test_delivery_backoff_after_resume_uses_the_same_clock(self):
        hot, cool = row(83, mode="MANUAL"), row(70)
        self.assertEqual(self.trace([cool, hot, cool] + [hot] * 19, suspends={1: 3600}), [
            (3603, "Cooling may not keep up", None),
            (3663, "Cooling may not keep up", "1"),
        ])

    def test_elapsed_clock_falls_back_when_boottime_is_unavailable(self):
        missing = Mock(spec=["monotonic"])
        unsupported = Mock(spec=["CLOCK_BOOTTIME", "clock_gettime", "monotonic"])
        unsupported.clock_gettime.side_effect = OSError("unsupported clock")
        for clock in (missing, unsupported):
            self.assertIs(monitor._select_clock(clock), clock.monotonic)

    def test_exactly_two_poll_intervals_preserve_dwell(self):
        # The accepted gap is inclusive: samples at 0, 3, 9 and 12.
        self.assertEqual(self.trace([row(85)] * 4, delays={(2, "GET_CPU_TEMP"): 3}),
                         [(12, "CPU running hot", None)])

    def test_fans_gate_emission_not_cooling_history(self):
        hot = row(83, fan1=2199, fan2=2199)
        self.assertEqual(self.trace([hot] + [row(78)] * 19 + [hot] * 2), [
            (0, "Cooling may not keep up", None),
            (60, "Cooling may not keep up", "1"),
        ])
        self.assertEqual(self.trace([hot] + [row(79)] * 21 + [hot]),
                         [(0, "Cooling may not keep up", None)])

    def test_missing_sensor_does_not_prove_cooling(self):
        hot = row(60, 83, "MANUAL")
        rows = [hot] + [row(60, None)] * 400 + [hot]
        self.assertEqual(self.trace(rows), [(0, "Cooling may not keep up", None)])

    def test_cpu_only_machine_can_rearm_when_gpu_never_reported(self):
        hot = row(83, None, "MANUAL")
        self.assertEqual(self.trace([hot] + [row(70, None)] * 19 + [hot]), [
            (0, "Cooling may not keep up", None),
            (60, "Cooling may not keep up", "1"),
        ])

    def test_pending_success_does_not_erase_a_cool_sample(self):
        alert = monitor.Alert(83, 0, "Test")
        slot = monitor.Slot(alert)
        future = Future()
        pool = Mock()
        pool.submit.return_value = future
        slot.send(pool, slot.sample(85, 0), "Test")
        self.assertIsNone(slot.sample(78, 3))
        future.set_result((42, 5))
        self.assertIsNone(slot.sample(85, 6))
        self.assertIsNone(slot.sample(85, 64))
        self.assertIs(slot.sample(85, 65), alert)
        self.assertEqual(slot.notify_id, 42)

    def test_invalid_readings_do_not_fabricate_heat_or_idle_fans(self):
        for value in (None, "ERROR", "IDLE", "NaN", "+inf", "-inf", "bad"):
            self.assertIsNone(monitor.parse_temp(value))
        for value in (None, "ERROR", "-1", "bad"):
            self.assertIsNone(monitor.parse_rpm(value))
        self.assertEqual(self.trace([row(83, fan1=-1, fan2=0)]), [])
        self.assertEqual(self.trace([row(83, fan1=0, fan2=2200)]), [])
        self.assertEqual(self.trace([row(83, fan1=0, fan2=0)]),
                         [(0, "Cooling may not keep up", None)])

    def test_backoff_ladder_and_bounded_exponent(self):
        self.assertEqual([monitor._backoff_s(i) for i in range(10)],
                         [60, 60, 120, 240, 480, 960, 1920, 3600, 3600, 3600])
        self.assertEqual(monitor._backoff_s(100_000), 3600)

    def test_long_observed_cooling_overrides_backoff_for_both_kinds(self):
        for hot, title, dwell in [
            (row(83, mode="MANUAL"), "Cooling may not keep up", 0),
            (row(100), "CPU dangerously hot", 3),
        ]:
            with self.subTest(title=title):
                rows = [hot] * (1 + dwell // 3)
                expected = [dwell]
                for interval in [60, 120, 240, 480, 960, 1920]:
                    rows += [row(70)] + [hot] * (interval // 3 - 1)
                    expected.append(expected[-1] + interval)
                rows += [row(70)] * 400
                expected.append(len(rows) * 3 + dwell)
                rows += [hot] * (1 + dwell // 3)
                self.assertEqual([(t, name) for t, name, _ in self.trace(rows)],
                                 [(t, title) for t in expected])

    def test_reset_starts_at_first_cool_sample_not_last_send(self):
        alert = monitor.Alert(85, 0, "Test")
        alert.fire_count, alert.last_fired = 7, 0
        for t in range(3, 1204, 3):
            alert.observe(85, t)
        for t in range(1206, 2106, 3):
            alert.observe(80, t)
        self.assertEqual(alert.fire_count, 7)
        alert.observe(80, 2106)
        self.assertEqual(alert.fire_count, 0)
        self.assertIsNone(alert.last_fired)

    def test_unknown_warm_or_unobserved_breaks_cool_streak(self):
        for interruption in (None, 81, 85, "gap"):
            with self.subTest(interruption=interruption):
                alert = monitor.Alert(85, 0, "Test")
                alert.fire_count, alert.last_fired = 7, 0
                for t in range(3, 1204, 3):
                    if t == 600 and interruption == "gap":
                        continue
                    if t == 603 and interruption == "gap":
                        continue
                    alert.observe(interruption if t == 600 else 80, t)
                self.assertEqual(alert.fire_count, 7)
                self.assertFalse(alert.ready(1206))

    def test_valid_id_and_notify_options(self):
        with patch.object(monitor.subprocess, "run", return_value=result("4294967295\n")) as run:
            self.assertEqual(monitor.notify(42, "Title", "Body"), 4294967295)
            self.assertEqual(run.call_args[0][0], [
                "notify-send", "-a", "Victus Control", "-u", "normal", "-t", "5000",
                "-i", "sensors-temperature-symbolic", "-r", "42", "-p", "Title", "Body",
            ])

    def test_failures_retry_without_cooling_or_storing_bad_ids(self):
        for failure in [
            subprocess.TimeoutExpired("notify-send", 5), OSError("unavailable"),
            result("800", 1), result(""), result("0"), result("-1"), result("4294967296"),
            result("²"), result("8\n9"), result("9" * 5000),
        ]:
            with self.subTest(failure=type(failure).__name__):
                self.assertEqual(self.trace([row(105)] * 31, [failure]), [
                    (3, "CPU dangerously hot", None), (18, "CPU dangerously hot", None),
                ])

    def test_nonzero_does_not_poison_existing_slot(self):
        hot, cold = row(100), row(70)
        rows = [hot] * 2 + [cold] * 18 + [hot] * 10
        self.assertEqual(self.trace(rows, [result("41"), result("800", 1)]), [
            (3, "CPU dangerously hot", None),
            (63, "CPU dangerously hot", "41"),
            (78, "CPU dangerously hot", "41"),
        ])

    def test_repeated_replacement_failures_recover_without_resetting_backoff(self):
        hot, cold = row(100), row(70)
        rows = [hot] * 2 + [cold] * 18 + [hot] * 12 + [cold] + [hot] * 39
        rejected = result("", 1)
        self.assertEqual(self.trace(rows, [result("41"), rejected, rejected, result("42")]), [
            (3, "CPU dangerously hot", None),
            (63, "CPU dangerously hot", "41"),
            (78, "CPU dangerously hot", "41"),
            (93, "CPU dangerously hot", None),
            (213, "CPU dangerously hot", "42"),
        ])

    def test_success_breaks_replacement_failure_streak(self):
        hot, cold = row(100), row(70)
        rows = [hot] * 2 + [cold] * 18 + [hot] * 7 + [cold] + [hot] * 44
        rejected = result("", 1)
        self.assertEqual(self.trace(rows, [result("41"), rejected, result("42"), rejected]), [
            (3, "CPU dangerously hot", None),
            (63, "CPU dangerously hot", "41"),
            (78, "CPU dangerously hot", "41"),
            (198, "CPU dangerously hot", "42"),
            (213, "CPU dangerously hot", "42"),
        ])

    def test_real_pool_keeps_polling_with_all_three_slots_blocked(self):
        blocked = threading.Event()
        release = threading.Event()
        calls, timed_out = [], []
        now = 0

        def slow_send(cmd, **kwargs):
            calls.append(cmd[-2])
            if len(calls) == 3:
                blocked.set()
            if not release.wait(3):
                timed_out.append(True)
            return result("1")

        def advance(seconds):
            nonlocal now
            now += seconds
            if now == 30:
                try:
                    self.assertTrue(blocked.wait(1))
                finally:
                    release.set()
                raise EndTrace

        clock = Mock(monotonic=lambda: now, sleep=advance)
        with patch.object(monitor, "_elapsed", lambda: now), patch.object(monitor, "time", clock), \
                patch.object(monitor, "query", row(105, 86, "MANUAL").get), \
                patch.object(monitor.shutil, "which", return_value="notify-send"), \
                patch.object(monitor.subprocess, "run", slow_send), self.assertRaises(EndTrace):
            monitor.main()
        self.assertEqual(timed_out, [])
        self.assertCountEqual(calls, ["Cooling may not keep up", "CPU dangerously hot",
                                      "GPU critical temperature"])


if __name__ == "__main__":
    unittest.main()
