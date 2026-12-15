"""Regression cases for concurrent capture, drain and trigger accounting."""
from concurrent.futures import Future
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import benchmark_capture as bench
from science import data_port


class BenchmarkTest(unittest.TestCase):
    def test_ctrl_c_keeps_frames_until_idle_and_waits_for_last_ack(self):
        reader = SimpleNamespace(run="a" * 32)
        active = dict(run=reader.run, enabled="1", accepted="1", active="4",
                      stop_pending="0", fault="0", errors="0")
        stopping = dict(active, enabled="0", stop_pending="1")
        idle = dict(stopping, active="-1", stop_pending="0", partial="0")
        commands = [
            (("capture", 1, "start", reader.run), {}),
            (("capture", 1, "status"), active),
            (("gen", "start"), {}),
            (("capture", 1, "status"), active),
            (("capture", 1, "stop"), stopping),
            (("capture", 1, "status"), stopping),
            (("capture", 1, "status"), idle),
            (("gen", "stop"), {}),
            (("capture", 1, "stats"), dict.fromkeys(bench.STAT_FIELDS, "0")),
            (("gen", "stats"), {"ALG_COUNT": "10"}),
            (("ddr", "status", 1), dict(d1_used="1", d1_faulted="0")),
            (("ddr", "status", 1), dict(d1_used="0", d1_faulted="0")),
        ]

        def call(*tokens):
            expected, reply = commands.pop(0)
            self.assertEqual(tokens, expected)
            return reply

        with patch.object(bench, "monitor", side_effect=KeyboardInterrupt):
            with self.assertRaises(KeyboardInterrupt):
                bench.acquire(call, reader, Future(), None)
        self.assertFalse(commands)

    def test_rejected_start_does_not_stop_another_run(self):
        def call(*tokens):
            if tokens == ("capture", 1, "start", "a" * 32):
                raise ValueError("BUSY")
            self.assertEqual(tokens, ("capture", 1, "status"))
            return {"run": "b" * 32}

        with self.assertRaisesRegex(ValueError, "BUSY"):
            bench.acquire(call, SimpleNamespace(run="a" * 32), Future(), None)

    def test_drain_does_not_conceal_backlog_or_inflate_live_throughput(self):
        args = SimpleNamespace(events_per_bank=1000, max_file_bytes=3200000, verify_counter=False)
        reader = SimpleNamespace(run="a" * 32, acked=64000000, rx_seconds=1.6, retries=0)
        rows = [dict(used=1), dict(used=2), dict(used=5, seconds=3, ack_bytes=48000000)]
        stats = dict.fromkeys(bench.STAT_FIELDS, 0)
        stats.update(accepted=20000, fragments=20000, partial=0)
        audit = dict(events=20000, bytes=reader.acked, before_first=0, missing_within=0,
                     missing_between=0, scheduled=20000)
        result = bench.measurement(args, 64, reader, rows, stats, 20004, audit)
        self.assertEqual(result["result"], "BACKLOG")
        self.assertEqual(result["ack_MB_s"], 16)
        self.assertEqual(result["rx_MB_s"], 40)
        self.assertEqual(result["after_last"], 4)
        audit.update(missing_between=1, scheduled=20001)
        self.assertEqual(bench.measurement(args, 64, reader, rows, stats, 20004, audit)["result"], "GAPS")

    def test_local_reader_and_benchmark_exclude_each_other(self):
        for benchmark in (False, True):
            with data_port("127.0.0.1", 59503, benchmark=benchmark):
                with self.assertRaisesRegex(ValueError, "in use"):
                    with data_port("127.0.0.1", 59503, benchmark=not benchmark):
                        self.fail("competing reader admitted")


if __name__ == "__main__":
    unittest.main()
