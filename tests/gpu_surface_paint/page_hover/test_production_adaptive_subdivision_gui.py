"""Regressions for errors reported by the production GUI driver during cleanup."""
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import production_adaptive_subdivision_gui as driver


class CanvasCoordinatesTests(unittest.TestCase):
    def test_sidebar_exclusion_does_not_scale_model_mouse_coordinates(self):
        canvas = dict(client_width=1920, client_height=960,
                      render_width=1536, render_height=960, scale=1.0)
        self.assertEqual(driver.client_pixel(canvas, 768, 400), (768, 400))

    def test_retina_coordinates_use_actual_pixel_scale_with_sidebar(self):
        canvas = dict(client_width=1920, client_height=960,
                      render_width=3072, render_height=1920, scale=2.0)
        self.assertEqual(driver.client_pixel(canvas, 1536, 800), (768, 400))

    def test_generic_brush_uses_the_same_native_canvas_coordinates(self):
        state = dict(canvas=dict(client_width=1920, client_height=960,
                                render_width=1536, render_height=960, scale=1.0),
                     selection_projected_corners=[(700, 100), (800, 900)] * 4)
        calls = []
        app = SimpleNamespace(settled=lambda **options: state,
                              op=lambda name, **args: calls.append((name, args)))
        driver.Application.stroke(app)
        self.assertEqual(calls[0], ('mouse', dict(event='move', x=755, y=380)))


class OwnedGuiCleanupTests(unittest.TestCase):
    def setUp(self):
        temp = self.enterContext(TemporaryDirectory())
        self.directory = Path(temp) / 'owned'
        self.report = {}
        self.enterContext(patch.object(driver, 'active_gui_processes', return_value=[]))
        self.enterContext(patch.object(driver.Application, '__init__', self.setup_app))
        self.enterContext(patch('ledger.inspect_ledger', return_value={
            'verification_passed': True, 'processes': [42],
        }))

    @staticmethod
    def setup_app(app, exe, directory, report, *, filament_colors):
        app.directory, app.report = directory, report
        app.channel = app.output = app.error = app.transcript = None

        def observe_shutdown():
            if app.closing:
                report['first_paint_warning'] = {'error': 'late shutdown warning'}
            return 0

        app.process = SimpleNamespace(pid=42, poll=observe_shutdown, returncode=0)
        app.closing = False

    def test_shutdown_warning_fails_an_otherwise_successful_case(self):
        with self.assertRaisesRegex(RuntimeError, 'late shutdown warning'):
            with driver.owned_gui(None, self.directory, self.report):
                self.assertNotIn('error', self.report)
        self.assertEqual(self.report['status'], 'failed')
        self.assertEqual(self.report['exit_code'], 0)

    def test_shutdown_warning_preserves_primary_case_failure(self):
        with self.assertRaisesRegex(ValueError, 'primary painting failure'):
            with driver.owned_gui(None, self.directory, self.report):
                raise ValueError('primary painting failure')
        self.assertIn('ValueError: primary painting failure', self.report['error'])
        self.assertEqual(self.report['first_paint_warning']['error'], 'late shutdown warning')
        self.assertEqual(self.report['status'], 'failed')


if __name__ == '__main__':
    unittest.main()
