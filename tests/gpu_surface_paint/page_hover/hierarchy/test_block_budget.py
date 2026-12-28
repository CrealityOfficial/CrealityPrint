import unittest
import json
import tempfile
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch
from hierarchy import run_blocks


class BudgetConfiguration(unittest.TestCase):
    def test_failed_owned_session_cannot_be_a_successful_diagnostic(self):
        with tempfile.TemporaryDirectory() as directory:
            args=run_blocks.parse_args(['--stage','scan','--application','unused.exe','--project','unused.3mf',
                '--output',str(Path(directory)/'result'),'--budgets','32'])
            with patch('subprocess.run',return_value=SimpleNamespace(returncode=1)):
                result=run_blocks.native_scan(args)
            self.assertEqual(result,1)
            report=json.loads((args.output/'report.json').read_text())
            self.assertEqual(report['status'],'failed_diagnostic_run')
            self.assertFalse(report['acceptance_complete'])

    def test_mainline_default_and_independent_diagnostics(self):
        self.assertEqual(run_blocks.parse_args(['--stage', 'budget', '--output', 'unused']).budget_mib, 32)
        for size in (32, 64, 128):
            self.assertEqual(run_blocks.parse_args(['--stage', 'budget', '--output', 'unused', '--budget-mib', str(size)]).budget_mib, size)

    def test_unapproved_budget_rejected_before_gpu_work(self):
        for size in ('0', '33', '-1', '32.5', '256'):
            with self.assertRaises(SystemExit):
                run_blocks.parse_args(['--stage', 'budget', '--output', 'unused', '--budget-mib', size])
