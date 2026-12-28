"""Capture transport contracts; no slicing engine or profiler is launched."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock
import common
import performance


class CaptureLifecycleTests(unittest.TestCase):
    def test_managed_capture_requires_handshake_and_close_markers(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            environment = {'CP_DIAGNOSTICS_TRACY_CAPTURE': '1', 'TRACY_PORT': '12345'}
            for stderr, succeeds in [('', False), ('DIAGNOSTICS_TRACY_CONNECTED\n', False),
                    ('DIAGNOSTICS_TRACY_CONNECTED\nDIAGNOSTICS_TRACY_CLOSED\n', True)]:
                with self.subTest(stderr=stderr), mock.patch.object(performance.subprocess, 'run',
                        return_value=subprocess.CompletedProcess(['slicer'], 0, 'output', stderr)) as run:
                    if succeeds:
                        performance.run_slicer(['slicer'], 1, capture_environment=environment, log_dir=out)
                    else:
                        with self.assertRaises(RuntimeError):
                            performance.run_slicer(['slicer'], 1, capture_environment=environment, log_dir=out)
                    self.assertEqual('12345', run.call_args.kwargs['env']['TRACY_PORT'])
                    self.assertEqual(stderr, (out/'slicer.stderr.log').read_text(encoding='utf-8'))

    def test_warmup_clears_inherited_capture_wait_without_changing_parent(self):
        with mock.patch.dict(os.environ, {'CP_DIAGNOSTICS_TRACY_CAPTURE': '1', 'TRACY_NO_EXIT': '1'}):
            before = dict(os.environ)
            with mock.patch.object(performance.subprocess, 'run',
                    return_value=subprocess.CompletedProcess(['slicer'], 0, '', '')) as run:
                performance.run_slicer(['slicer'], 1)
            self.assertEqual('0', run.call_args.kwargs['env']['CP_DIAGNOSTICS_TRACY_CAPTURE'])
            self.assertEqual('0', run.call_args.kwargs['env']['TRACY_NO_EXIT'])
            self.assertEqual('1', run.call_args.kwargs['env']['TRACY_NO_SYS_TRACE'])
            self.assertEqual(before, dict(os.environ))

    def test_timeout_preserves_partial_logs(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            error = subprocess.TimeoutExpired(['slicer'], 1, output=b'partial output', stderr=b'partial error')
            with mock.patch.object(performance.subprocess, 'run', side_effect=error), self.assertRaises(subprocess.TimeoutExpired):
                performance.run_slicer(['slicer'], 1, log_dir=out)
            self.assertEqual('timeout', common.read_json(out/'execution.json')['status'])
            self.assertEqual('partial error', (out/'slicer.stderr.log').read_text())

    def test_capture_uses_same_private_port_and_no_fixed_startup_sleep(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            collector = mock.Mock(returncode=0)
            collector.poll.return_value = None
            def sliced(*args, **kwargs):
                self.assertEqual({'CP_DIAGNOSTICS_TRACY_CAPTURE': '1', 'TRACY_PORT': '12345'}, kwargs['capture_environment'])
                (out/'performance.tracy').write_bytes(b'trace')
            with mock.patch.object(performance, 'capture_port', return_value=12345), \
                    mock.patch.object(performance.subprocess, 'Popen', return_value=collector) as start, \
                    mock.patch.object(performance, 'run_slicer', side_effect=sliced), \
                    mock.patch.object(performance.time, 'sleep') as sleep:
                self.assertEqual(out/'performance.tracy', performance.capture_run(['slicer'], out, Path('capture.exe'), 10))
                self.assertEqual(['-p', '12345'], start.call_args.args[0][-2:])
                sleep.assert_not_called()
                collector.terminate.assert_called_once()


if __name__ == '__main__':
    unittest.main()
