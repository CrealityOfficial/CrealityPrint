"""Protocol and boundary tests; never launch the GUI or sample the machine."""
import json
import sys
import unittest
from unittest.mock import MagicMock, patch

sys.dont_write_bytecode = True
import gui_resources as gui
import resources
import main as engine_main
import common


class GuiResourceTests(unittest.TestCase):
    def test_legacy_socket_uses_original_wire_format(self):
        client = gui.Client.__new__(gui.Client)
        client.socket = MagicMock()
        client.socket.recv.return_value = b'query_status;{"code":0,"payload":"ready"}'
        with patch.object(gui.select, 'select', return_value=([client.socket], [], [])):
            self.assertEqual(client.call('query_status', {'type': 0}, 1), 'ready')
        self.assertEqual(client.socket.sendall.call_args.args[0], b'query_status;{"type": 0}')

    def test_legacy_startup_uses_existing_ready_interface(self):
        process, client = MagicMock(), MagicMock()
        process.poll.return_value = None
        client.call.return_value = 'application-id'
        with patch.object(gui, 'Client', return_value=client):
            self.assertIs(gui.connect_application(process, 1), client)
        self.assertEqual(client.call.call_args.args[:2], ('query_status', {'type': 0}))

    def test_legacy_single_plate_waits_for_result_and_render(self):
        client, recorder = MagicMock(), MagicMock()
        client.call.side_effect = [
            {'plate_number': 1}, {'all_plate_finished': False}, {'data': []},
            {'all_plate_finished': True}, {}]
        gui.slice_with_legacy_api(client, 1, 10, recorder)
        self.assertEqual([c.args[0] for c in client.call.call_args_list],
                         ['trigger_slice_plate', 'get_slicing_progress', 'get_error',
                          'get_slicing_progress', 'set_capture_mode'])
        self.assertEqual(client.call.call_args_list[1].args[1], {'plate_number': 1})

    def test_legacy_all_plates_requires_completion_reply(self):
        client = MagicMock()
        client.call.return_value = {'status': 'sliced'}
        gui.slice_with_legacy_api(client, 0, 10, MagicMock())
        self.assertEqual(client.call.call_args.args[0], 'trigger_slice')
        client.call.return_value = {}
        with self.assertRaises(ValueError):
            gui.slice_with_legacy_api(client, 0, 10, MagicMock())

    def test_legacy_missing_completion_is_not_treated_as_success(self):
        client = MagicMock()
        client.call.side_effect = [{'plate_number': 1}, {'progress': 100}]
        with self.assertRaises(ValueError):
            gui.slice_with_legacy_api(client, 1, 10, MagicMock())

    def test_resource_command_reuses_common_options(self):
        args = engine_main.create_parser().parse_args([
            "resource-test", "--case", "support-gojira-hybrid", "--count", "3",
            "--work-dir", "results", "--timeout", "60"])
        self.assertEqual(args.report_type, "resource")
        engine_main.validate_mode(engine_main.create_parser(), args)
        self.assertEqual(args.manifest, common.DEFAULT_CASE_PACK / "manifest.json")
        self.assertEqual(args.selected_cases, ["support-gojira-hybrid"])
        self.assertEqual(args.count, 3)
        self.assertEqual(args.timeout, 60)

    def test_existing_performance_command_keeps_defaults(self):
        args = engine_main.create_parser().parse_args(["performance-test", "--module", "support"])
        self.assertEqual(args.count, 5)
        self.assertEqual(args.report_type, "performance")

    def test_split_reply_at_every_byte(self):
        data = ("cmd_respone;" + json.dumps({"code": 0, "payload": {"status": "完成"}},
                                         ensure_ascii=False)).encode("utf-8")
        for split in range(len(data)):
            self.assertIsNone(gui.decode_reply(data[:split]))
        name, response = gui.decode_reply(data)
        self.assertEqual(name, "cmd_respone")
        self.assertEqual(response["payload"]["status"], "完成")

    def test_extra_response_is_not_silently_consumed(self):
        with self.assertRaises(ValueError):
            gui.decode_reply(b'cmd_respone;{"code":0}cmd_respone;{"code":0}')

    def test_window_identity_clock_and_bounds(self):
        valid = dict(run_id="run", pid=11, clock=resources.CLOCK, start=12., end=17.)
        self.assertEqual(gui.validate_window(valid, "run", 11, 10, 20), (12., 17.))
        for field, value in (("run_id", "old"), ("pid", 12), ("clock", "utc"),
                             ("start", 9.), ("end", 21.), ("end", float("nan"))):
            with self.assertRaises(ValueError):
                gui.validate_window(dict(valid, **{field: value}), "run", 11, 10, 20)

    def test_mode_comes_only_from_manifest_plate(self):
        for plate, mode in ((0, "all_plates"), (1, "single_plate")):
            row = gui.phase_row(dict(name="case", plate=plate), 2, "operation", (10, 20), [])
            self.assertEqual(row["mode"], mode)
            self.assertEqual(row["round"], 2)
            self.assertIsNone(row["cpu_pct_max"])

    def test_missing_plate_defaults_to_first_plate(self):
        row = gui.phase_row(dict(name="case"), 1, "operation", (10, 20), [])
        self.assertEqual(row["plate"], 1)
        self.assertEqual(row["mode"], "single_plate")


if __name__ == "__main__":
    unittest.main()
