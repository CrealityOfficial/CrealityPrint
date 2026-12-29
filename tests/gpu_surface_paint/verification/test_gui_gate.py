"""Offline negatives for the real GUI driver's transport and evidence boundary.

No GUI or native process is launched. These exercise the actual decoder,
reply validator, fixture checks and semantic witness validation.
"""
import datetime as dt
import collections
import copy
import importlib
import io
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock
import zipfile

gui = importlib.import_module("gui_gate")


def encoded(command, payload):
    return (command + ";" + json.dumps(payload, ensure_ascii=False, separators=(",", ":"))).encode("utf-8")


class GuiProtocolTests(unittest.TestCase):
    def test_arbitrary_byte_fragmentation_including_multibyte_utf8(self):
        expected = {"code": 0, "payload": {"request_id": "r1", "native_pid": 123,
                    "text": "绘制数据保留；切割😀", "nested": {"text": "a;b}c"}}}
        stream = encoded("cmd_respone", expected)
        protocol, messages = gui.Protocol(), []
        for value in stream:
            messages.extend(protocol.feed(bytes([value])))
        self.assertEqual(messages, [("cmd_respone", expected)])
        self.assertEqual(protocol.feed(b""), [])

    def test_coalesced_messages_and_fragmented_trailing_message(self):
        first, second, third = {"code": 0}, {"code": 1, "error": "still loading"}, {"code": 0, "payload": {"text": "色"}}
        data = encoded("app_ready", first) + encoded("app_ready", second) + encoded("cmd_respone", third)
        # One read can contain complete replies followed by a partial UTF-8 reply.
        split = len(data) - 4
        decoder = gui.Protocol()
        self.assertEqual(decoder.feed(data[:split]), [("app_ready", first), ("app_ready", second)])
        self.assertEqual(decoder.feed(data[split:]), [("cmd_respone", third)])

    def test_json_semicolons_are_not_transport_delimiters(self):
        value = {"code": 0, "payload": {"text": "a;b;c", "quoted": 'a;"b'}}
        self.assertEqual(gui.Protocol().feed(encoded("cmd_respone", value)), [("cmd_respone", value)])

    def test_top_level_nonobject_is_rejected(self):
        for value in ([], 1, "reply", None):
            with self.subTest(value=value), self.assertRaises(RuntimeError):
                gui.Protocol().feed(encoded("cmd_respone", value))

    def test_invalid_utf8_is_rejected(self):
        with self.assertRaises((RuntimeError, UnicodeError)):
            gui.Protocol().feed(b'cmd_respone;{"payload":"\xff"}')

    def test_unbounded_incomplete_response_is_rejected(self):
        with self.assertRaises(RuntimeError):
            gui.Protocol().feed(b"cmd_respone;" + b"x" * (16 * 1024 * 1024))


class GuiReplyTests(unittest.TestCase):
    def setUp(self):
        self.pid = 1234
        self.request = {"op": "state", "request_id": "r00001", "native_pid": self.pid}
        self.reply = {"code": 0, "payload": {"request_id": "r00001", "native_pid": self.pid, "state": {}}}

    def validate(self, reply=None, name="cmd_respone", command="gpu_paint_test", value=None):
        return gui.validate_reply(command, self.request if value is None else value,
                                  name, self.reply if reply is None else reply, self.pid)

    def test_current_native_reply_is_accepted(self):
        self.validate()

    def test_wrong_response_command_is_rejected(self):
        with self.assertRaises(RuntimeError):
            self.validate(name="unrelated")

    def test_wrong_native_pid_is_rejected(self):
        reply = {**self.reply, "payload": {**self.reply["payload"], "native_pid": self.pid + 1}}
        with self.assertRaises(RuntimeError):
            self.validate(reply)

    def test_wrong_request_id_is_rejected(self):
        reply = {**self.reply, "payload": {**self.reply["payload"], "request_id": "old-response"}}
        with self.assertRaises(RuntimeError):
            self.validate(reply)

    def test_missing_request_id_is_rejected(self):
        reply = {**self.reply, "payload": {"native_pid": self.pid}}
        with self.assertRaises(RuntimeError):
            self.validate(reply)

    def test_nonobject_payload_cannot_bypass_pid_and_request_checks(self):
        for payload in (None, [], "ok", 1):
            with self.subTest(payload=payload), self.assertRaises(RuntimeError):
                self.validate({"code": 0, "payload": payload})

    def test_unrelated_async_reply_is_rejected(self):
        with self.assertRaises(RuntimeError):
            self.validate({"code": 0, "payload": {"status": "loaded"}}, name="save_project",
                          command="trigger_load_project2", value={"file": "test.3mf"})


class GuiRequestTests(unittest.TestCase):
    def setUp(self):
        # Only transport handles are mocked. The production driver request,
        # decoder, queue, transcript and validator execute unchanged.
        self.app = gui.Application.__new__(gui.Application)
        self.app.process = mock.Mock(pid=1234)
        self.app.process.poll.return_value = None
        self.app.channel = mock.Mock()
        self.app.decoder = gui.Protocol()
        self.app.pending = collections.deque()
        self.app.transcript = io.StringIO()
        self.app.report = {}
        temporary = tempfile.TemporaryDirectory(prefix='gui-callback-transport-')
        self.addCleanup(temporary.cleanup)
        self.app.directory = Path(temporary.name)

    @staticmethod
    def request_value(number):
        return {"op": "state", "native_pid": 1234, "request_id": f"r{number}"}

    @staticmethod
    def reply(number, code=0):
        return {"code": code, "error": "failure" if code else "",
                "payload": {"native_pid": 1234, "request_id": f"r{number}", "text": "保留绘制😀"}}

    def test_request_keeps_coalesced_second_response_for_next_request(self):
        self.app.channel.recv.return_value = encoded("cmd_respone", self.reply(1)) + encoded("cmd_respone", self.reply(2))
        first = self.app.request("gpu_paint_test", self.request_value(1))
        second = self.app.request("gpu_paint_test", self.request_value(2))
        self.assertEqual(first, self.reply(1))
        self.assertEqual(second, self.reply(2))
        self.assertEqual(self.app.channel.recv.call_count, 1)

    def test_stale_coalesced_second_response_is_not_accepted(self):
        self.app.channel.recv.return_value = encoded("cmd_respone", self.reply(1)) + encoded("cmd_respone", self.reply(99))
        self.app.request("gpu_paint_test", self.request_value(1))
        with self.assertRaises(RuntimeError):
            self.app.request("gpu_paint_test", self.request_value(2))
        self.assertEqual(self.app.channel.recv.call_count, 1)

    def test_request_handles_a_multibyte_character_split_between_receives(self):
        stream = encoded("cmd_respone", self.reply(1))
        split = stream.index("保".encode("utf-8")) + 1
        self.app.channel.recv.side_effect = [stream[:split], stream[split:]]
        self.assertEqual(self.app.request("gpu_paint_test", self.request_value(1)), self.reply(1))

    def test_nonzero_reply_cannot_be_misreported_as_success(self):
        self.app.channel.recv.return_value = encoded("cmd_respone", self.reply(1, code=7))
        with self.assertRaises(RuntimeError):
            self.app.request("gpu_paint_test", self.request_value(1))

    def test_unsolicited_callback_notice_coalesced_with_ack_is_recorded_and_not_returned(self):
        notice = {"code": 0, "error": "", "payload": "callback completed"}
        self.app.channel.recv.return_value = encoded("handle_app_cmd", notice) + encoded("cmd_respone", self.reply(1))
        self.assertEqual(self.app.request("gpu_paint_test", self.request_value(1)), self.reply(1))
        self.assertEqual(self.app.channel.recv.call_count, 1)
        responses = [json.loads(line)["value"] for line in self.app.transcript.getvalue().splitlines()
                     if json.loads(line)["kind"] == "response"]
        self.assertEqual(responses, [{"command": "handle_app_cmd", "payload": notice},
                                     {"command": "cmd_respone", "payload": self.reply(1)}])

    def test_unsolicited_callback_notice_in_separate_packet_waits_for_actual_ack(self):
        notice = {"code": 0, "error": "", "payload": "callback completed"}
        self.app.channel.recv.side_effect = [encoded("handle_app_cmd", notice), encoded("cmd_respone", self.reply(1))]
        self.assertEqual(self.app.request("gpu_paint_test", self.request_value(1)), self.reply(1))
        self.assertEqual(self.app.channel.recv.call_count, 2)
        responses = [json.loads(line)["value"] for line in self.app.transcript.getvalue().splitlines()
                     if json.loads(line)["kind"] == "response"]
        self.assertEqual([row["command"] for row in responses], ["handle_app_cmd", "cmd_respone"])
        self.assertEqual(responses[0]["payload"], notice)

    def test_other_unsolicited_command_is_not_silently_filtered(self):
        notice = {"code": 1, "error": "unknown callback", "payload": ""}
        self.app.channel.recv.return_value = encoded("unexpected_app_notice", notice) + encoded("cmd_respone", self.reply(1))
        with self.assertRaises(RuntimeError):
            self.app.request("gpu_paint_test", self.request_value(1))

    def test_known_notice_does_not_relax_next_ack_identity(self):
        notice = {"code": 0, "error": "", "payload": "callback completed"}
        for field, wrong in (("request_id", "old-request"), ("native_pid", 9999)):
            with self.subTest(field=field):
                self.app.pending.clear()
                self.app.decoder = gui.Protocol()
                reply = self.reply(1)
                reply["payload"][field] = wrong
                self.app.channel.recv.return_value = encoded("handle_app_cmd", notice) + encoded("cmd_respone", reply)
                with self.assertRaises(RuntimeError):
                    self.app.request("gpu_paint_test", self.request_value(1))

    def test_missing_registry_callback_fails_immediately_without_waiting_for_timeout(self):
        notice = {"code": 1, "error": "unknown app callback", "payload": ""}
        self.app.channel.recv.side_effect = [encoded("handle_app_cmd", notice), AssertionError("must not wait for another receive")]
        with self.assertRaisesRegex(gui.GuiTransportError, 'callback delivery failed'):
            self.app.request("gpu_paint_test", self.request_value(1), timeout=600)
        self.assertEqual(self.app.channel.recv.call_count, 1)
        evidence = json.loads((self.app.directory/'transport-failure.json').read_text())
        self.assertEqual(evidence['native_pid'], 1234)
        self.assertEqual(evidence['outstanding_request']['request_id'], 'r1')
        self.assertEqual(evidence['callback_response'], notice)
        self.assertEqual(self.app.report['transport_failure'], evidence)

    def test_failed_callback_cannot_be_hidden_by_a_coalesced_successful_ack(self):
        notice = {"code": 1, "error": "unknown app callback", "payload": ""}
        self.app.channel.recv.return_value = encoded("handle_app_cmd", notice) + encoded("cmd_respone", self.reply(1))
        with self.assertRaises(gui.GuiTransportError):
            self.app.request("gpu_paint_test", self.request_value(1))
        self.assertEqual(len(self.app.pending), 1)
        self.assertIn('transport_failure', self.app.report)


class GuiNotificationTests(unittest.TestCase):
    def test_actual_notification_type_is_rejected_without_localized_message(self):
        with self.assertRaises(RuntimeError):
            gui.verify_notifications({"notifications": [{"type": "gpu_paint_preview_incomplete", "text": ""}]})

    def test_english_incomplete_preview_is_rejected(self):
        with self.assertRaises(RuntimeError):
            gui.verify_notifications({"notifications": [{"text": "The painting preview is incomplete. Your painting is retained."}]})

    def test_custom_notification_of_failed_paint_preparation_is_rejected(self):
        with self.assertRaises(RuntimeError):
            gui.verify_notifications({"notifications": [{"type": "custom", "text":
                "Painting data could not be prepared. Your painting is retained. Please retry the operation."}]})

    def test_unrelated_custom_notification_is_allowed(self):
        gui.verify_notifications({"notifications": [{"type": "custom", "text": "Project saved"}]})

    def test_unrelated_notification_is_allowed(self):
        gui.verify_notifications({"notifications": [{"type": "slicing_progress", "text": "Preparing"}]})


class GuiSemanticTests(unittest.TestCase):
    def initial_default_state(self, target='seam'):
        canonical = {'seam': 'seam', 'support': 'fdm_supports', 'fuzzy': 'fuzzy_skin'}[target]
        return {'painter_on': True, 'painter_kind': target, 'painter_annotation_target': canonical,
                'painter': {'meshes': [{'volume_id': 78, 'source_facets': 12, 'initialized': True,
                    'page_native': True, 'mesh_hash_valid': True, 'annotation_target': canonical,
                    'mesh_owner_matches_model': True, 'committed_revision': 1, 'dispatch_count': 0,
                    'model_annotation_timestamp': 150, 'initial_default_semantic': {
                        'schema': 'committed_source_mirror_page_semantic_v2', 'version': 2,
                        'roots': 12, 'mirror_roots': 12, 'nodes': 12, 'default_state': 0,
                        'mirror_commit_revision': 1,
                        'visible_hash': 17017412631683514756}}]},
                'volumes': [{'volume_id': 78, 'source_facets': 12, 'registry_annotation_target': canonical,
                    'paint_annotations': {kind: {'annotation_hash_schema': 'fnv1a64_triangle_splitting_data_v1_le',
                        'annotation_hash': 100 + index, 'annotation_timestamp': 150,
                        'annotation_empty': kind != 'paint', 'annotation_mapping_count': 0,
                        'annotation_bitstream_bits': 0}
                        for index, kind in enumerate(('paint', 'seam', 'support', 'fuzzy'))}}]}

    def test_valid_residency_witness_is_used(self):
        state = {"painter": {"meshes": [{"residency_semantic_valid": True,
                    "residency_semantic": {"visible_hash": 17017412631683514756}}]}}
        self.assertEqual(gui.identity(state), [17017412631683514756])

    def test_structural_witness_is_used_when_residency_is_unavailable(self):
        state = {"painter": {"meshes": [{"residency_semantic_valid": False,
                    "structural_store": {"visible_hash": 17017412631683514756}}]}}
        self.assertEqual(gui.identity(state), [17017412631683514756])

    def test_no_mesh_is_rejected(self):
        with self.assertRaises(RuntimeError):
            gui.identity({"painter": {"meshes": []}})

    def test_no_semantic_witness_is_rejected(self):
        with self.assertRaises(RuntimeError):
            gui.identity({"painter": {"meshes": [{}]}})

    def test_empty_or_invalid_semantic_hash_cannot_compare_equal(self):
        for value in (None, "", {}, [], False):
            with self.subTest(value=value), self.assertRaises(RuntimeError):
                gui.identity({"painter": {"meshes": [{"residency_semantic_valid": True,
                              "residency_semantic": {"visible_hash": value}}]}})

    def test_initial_empty_non_mmu_roots_have_the_same_hash_domain_as_gpu_pages(self):
        for target in ('seam', 'support', 'fuzzy'):
            state = self.initial_default_state(target)
            baseline = gui.non_mmu_page_identity(state, allow_initial_default=True)
            mesh = state['painter']['meshes'][0]
            mesh['residency_semantic_valid'] = True
            mesh['residency_semantic'] = {'version': 2, 'roots': 12, 'default_state': 0,
                'nodes': 12, 'visible_hash': 17017412631683514756, 'structure_hash': 100,
                'revision': {'commit': 1}}
            # Merely bootstrapping a Page must not manufacture a paint change.
            with self.subTest(target=target):
                self.assertEqual(gui.non_mmu_page_identity(state), baseline)
                mesh['residency_semantic']['visible_hash'] += 1
                self.assertNotEqual(gui.non_mmu_page_identity(state), baseline)

    def test_default_root_proof_cannot_represent_nonempty_or_wrong_epoch_annotations(self):
        for key, value in (('annotation_empty', False), ('annotation_mapping_count', 1),
                           ('annotation_bitstream_bits', 4), ('annotation_timestamp', 151)):
            state = self.initial_default_state()
            state['volumes'][0]['paint_annotations']['seam'][key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                gui.identity(state)

    def test_initial_default_proof_requires_actual_matching_owner_root_count_and_target(self):
        changes = [('initialized', False), ('page_native', False), ('mesh_hash_valid', False),
                   ('source_facets', 13), ('source_facets', 4097), ('volume_id', 79),
                   ('annotation_target', 'mmu_segmentation'), ('model_annotation_timestamp', True)]
        for key, value in changes:
            state = self.initial_default_state()
            state['painter']['meshes'][0][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                gui.identity(state)

    def test_initial_default_proof_rejects_incomplete_mirror_wrong_default_and_invalid_hash(self):
        for key, value in (('schema', 'unknown'), ('version', 1), ('roots', 11),
                           ('mirror_roots', 0), ('nodes', 0), ('default_state', 1),
                           ('visible_hash', None), ('visible_hash', True)):
            state = self.initial_default_state()
            state['painter']['meshes'][0]['initial_default_semantic'][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                gui.identity(state)

    def test_initial_default_proof_rejects_wrong_model_or_active_painter_scope(self):
        for key, value in (('painter_on', False), ('painter_kind', 'none'),
                           ('painter_annotation_target', 'mmu_segmentation')):
            state = self.initial_default_state()
            state[key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                gui.identity(state)
        for key, value in (('source_facets', 11), ('registry_annotation_target', 'mmu_segmentation')):
            state = self.initial_default_state()
            state['volumes'][0][key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                gui.identity(state)

    def test_initial_default_mirror_revision_is_the_actual_fresh_revision_one(self):
        # GUI RED baseline admission independently observed expected_commit_revision=1.
        for value in (None, True, 0, 2, -1, 2**64):
            state = self.initial_default_state()
            mesh = state['painter']['meshes'][0]
            mesh['committed_revision'] = value
            mesh['initial_default_semantic']['mirror_commit_revision'] = value
            with self.subTest(value=value), self.assertRaises(RuntimeError):
                gui.non_mmu_page_identity(state, allow_initial_default=True)
        state = self.initial_default_state()
        state['painter']['meshes'][0]['initial_default_semantic']['mirror_commit_revision'] = 2
        with self.assertRaises(RuntimeError):
            gui.non_mmu_page_identity(state, allow_initial_default=True)

    def test_initial_default_cannot_reuse_a_dispatched_or_different_mesh_owner(self):
        for key, value in (('dispatch_count', 1), ('dispatch_count', False),
                           ('mesh_owner_matches_model', False), ('mesh_owner_matches_model', 1)):
            state = self.initial_default_state()
            state['painter']['meshes'][0][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                gui.non_mmu_page_identity(state, allow_initial_default=True)

    def committed_page_state(self, target='seam'):
        state = self.initial_default_state(target)
        mesh = state['painter']['meshes'][0]
        mesh.pop('initial_default_semantic')
        mesh.update(committed_revision=2, dispatch_count=3, residency_semantic_valid=True,
                    residency_semantic={'version': 2, 'roots': 12, 'default_state': 0,
                        'nodes': 100, 'visible_hash': 123456789, 'structure_hash': 987654321,
                        'revision': {'commit': 2}})
        return state

    def test_actual_valid_non_mmu_page_v2_is_accepted_for_all_three_targets(self):
        for target in ('seam', 'support', 'fuzzy'):
            with self.subTest(target=target):
                self.assertEqual(gui.non_mmu_page_identity(self.committed_page_state(target)), [123456789])

    def test_non_mmu_committed_or_reentered_state_cannot_fallback_to_structural_hash(self):
        for allow_initial in (False, True):
            state = self.committed_page_state()
            mesh = state['painter']['meshes'][0]
            mesh['residency_semantic_valid'] = False
            mesh['structural_store'] = {'visible_hash': 123456789}
            with self.subTest(allow_initial=allow_initial), self.assertRaises(RuntimeError):
                gui.non_mmu_page_identity(state, allow_initial_default=allow_initial)
        # A true fresh default-root proof is still forbidden after a stroke.
        with self.assertRaises(RuntimeError):
            gui.non_mmu_page_identity(self.initial_default_state())

    def test_non_mmu_page_rejects_different_hash_schema_roots_and_stale_commit(self):
        changes = (('version', 3), ('version', True), ('roots', 13), ('default_state', 1),
                   ('nodes', 0), ('structure_hash', None), ('visible_hash', True),
                   ('visible_hash', 0), ('revision', {'commit': 1}), ('revision', {'commit': True}))
        for key, value in changes:
            state = self.committed_page_state()
            state['painter']['meshes'][0]['residency_semantic'][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                gui.non_mmu_page_identity(state)

    def test_non_mmu_page_requires_same_live_mesh_shared_owner_and_target_partition(self):
        for key, value in (('mesh_owner_matches_model', False), ('mesh_owner_matches_model', 1),
                           ('annotation_target', 'mmu_segmentation'), ('committed_revision', None),
                           ('committed_revision', True)):
            state = self.committed_page_state()
            state['painter']['meshes'][0][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                gui.non_mmu_page_identity(state)


class GuiCpuAnnotationTests(unittest.TestCase):
    SCHEMA = "fnv1a64_triangle_splitting_data_v1_le"

    def state(self, value=17017412631683514756, schema=SCHEMA):
        return {"volumes": [{"annotation_hash_schema": schema, "annotation_hash": value}]}

    def test_actual_annotation_uint64_content_witness_is_accepted(self):
        self.assertEqual(gui.cpu_annotation(self.state()), [17017412631683514756])

    def test_each_volume_content_hash_is_retained_in_order(self):
        state = self.state()
        state["volumes"].append({"annotation_hash_schema": self.SCHEMA, "annotation_hash": 123})
        self.assertEqual(gui.cpu_annotation(state), [17017412631683514756, 123])

    def test_no_model_volume_cannot_claim_unchanged_cpu_annotations(self):
        with self.assertRaises(RuntimeError):
            gui.cpu_annotation({"volumes": []})

    def test_none_bool_container_and_string_are_not_content_hashes(self):
        for value in (None, False, True, "17017412631683514756", "", {}, [], 1.5):
            with self.subTest(value=value), self.assertRaises(RuntimeError):
                gui.cpu_annotation(self.state(value=value))

    def test_hash_must_fit_actual_uint64_domain(self):
        for value in (-1, 2**64):
            with self.subTest(value=value), self.assertRaises(RuntimeError):
                gui.cpu_annotation(self.state(value=value))

    def test_missing_or_different_schema_cannot_validate_annotation_contents(self):
        for schema in (None, "", "fnv1a64", "fnv1a64_triangle_splitting_data_v0_le"):
            with self.subTest(schema=schema), self.assertRaises(RuntimeError):
                gui.cpu_annotation(self.state(schema=schema))
        state = self.state()
        state["volumes"][0].pop("annotation_hash_schema")
        with self.assertRaises(RuntimeError):
            gui.cpu_annotation(state)

    def test_one_bad_volume_invalidates_a_multivolume_witness(self):
        state = self.state()
        state["volumes"].append({"annotation_hash_schema": self.SCHEMA, "annotation_hash": None})
        with self.assertRaises(RuntimeError):
            gui.cpu_annotation(state)


class GuiIndependentAnnotationTests(unittest.TestCase):
    def setUp(self):
        self.state = {"volumes": [{"volume_id": 123, "paint_annotations": {
            target: {"annotation_hash_schema": "fnv1a64_triangle_splitting_data_v1_le",
                     "annotation_hash": index + 10, "annotation_empty": target != 'paint',
                     "annotation_timestamp": index + 100}
            for index, target in enumerate(('paint', 'seam', 'support', 'fuzzy'))}}]}

    def test_all_four_actual_annotation_channels_are_retained(self):
        result = gui.paint_annotations(self.state)
        self.assertEqual(set(result), {'paint', 'seam', 'support', 'fuzzy'})
        self.assertEqual(result['paint'], [(123, 10, False, 100)])
        self.assertEqual(result['seam'], [(123, 11, True, 101)])

    def test_missing_channel_cannot_be_treated_as_unchanged(self):
        for target in ('paint', 'seam', 'support', 'fuzzy'):
            state = copy.deepcopy(self.state)
            state['volumes'][0]['paint_annotations'].pop(target)
            with self.subTest(target=target), self.assertRaises(RuntimeError):
                gui.paint_annotations(state)

    def test_channel_schema_and_hash_are_validated_independently(self):
        for target in ('paint', 'seam', 'support', 'fuzzy'):
            for value in (None, True, '', {}, -1, 2**64):
                state = copy.deepcopy(self.state)
                state['volumes'][0]['paint_annotations'][target]['annotation_hash'] = value
                with self.subTest(target=target, value=value), self.assertRaises(RuntimeError):
                    gui.paint_annotations(state)
        self.state['volumes'][0]['paint_annotations']['seam']['annotation_hash_schema'] = 'unknown'
        with self.assertRaises(RuntimeError):
            gui.paint_annotations(self.state)

    def test_empty_marker_requires_a_boolean_not_a_missing_or_numeric_value(self):
        for value in (None, 0, 1, 'true'):
            state = copy.deepcopy(self.state)
            state['volumes'][0]['paint_annotations']['support']['annotation_empty'] = value
            with self.subTest(value=value), self.assertRaises(RuntimeError):
                gui.paint_annotations(state)

    def test_each_annotation_timestamp_is_a_required_uint64_epoch(self):
        for value in (None, True, False, '', '100', 1.5, {}, [], -1, 2**64):
            state = copy.deepcopy(self.state)
            state['volumes'][0]['paint_annotations']['fuzzy']['annotation_timestamp'] = value
            with self.subTest(value=value), self.assertRaises(RuntimeError):
                gui.paint_annotations(state)
        self.state['volumes'][0]['paint_annotations']['fuzzy'].pop('annotation_timestamp')
        with self.assertRaises(RuntimeError):
            gui.paint_annotations(self.state)

    def test_touch_only_unrelated_channel_epoch_change_is_rejected(self):
        before = gui.paint_annotations(self.state)
        for target in ('paint', 'support', 'fuzzy'):
            state = copy.deepcopy(self.state)
            state['volumes'][0]['paint_annotations'][target]['annotation_timestamp'] += 1
            after = gui.paint_annotations(state)
            self.assertEqual(before[target][0][:3], after[target][0][:3])
            with self.subTest(target=target), self.assertRaises(RuntimeError):
                gui.require_unchanged_channels(before, after, 'seam')

    def test_channel_witnesses_are_bound_to_unique_actual_model_volumes(self):
        self.state['volumes'].append(copy.deepcopy(self.state['volumes'][0]))
        with self.assertRaises(RuntimeError):
            gui.paint_annotations(self.state)

    def test_only_the_selected_channel_may_change(self):
        before = gui.paint_annotations(self.state)
        for target in ('seam', 'support', 'fuzzy'):
            after = copy.deepcopy(before)
            after[target] = [(123, 1000, False, 200)]
            gui.require_unchanged_channels(before, after, target)

    def test_non_mmu_paint_cannot_overwrite_existing_mmu_annotation(self):
        before = gui.paint_annotations(self.state)
        after = copy.deepcopy(before)
        after['seam'] = [(123, 1000, False, 200)]
        after['paint'] = [(123, 1001, False, 201)]
        with self.assertRaises(RuntimeError):
            gui.require_unchanged_channels(before, after, 'seam')

    def test_unrelated_support_or_fuzzy_change_is_also_rejected(self):
        before = gui.paint_annotations(self.state)
        for changed in ('support', 'fuzzy'):
            after = copy.deepcopy(before)
            after[changed] = [(123, 1001, False, 201)]
            with self.subTest(changed=changed), self.assertRaises(RuntimeError):
                gui.require_unchanged_channels(before, after, 'seam')

    def test_incomplete_comparison_cannot_hide_a_different_channel(self):
        before = gui.paint_annotations(self.state)
        after = copy.deepcopy(before)
        after.pop('paint')
        with self.assertRaises(RuntimeError):
            gui.require_unchanged_channels(before, after, 'seam')


class GuiGpuStrokeEvidenceTests(unittest.TestCase):
    def setUp(self):
        self.state = {"painter": {
            "last_stroke": {"gpu_supported_scope": True, "commit_route": "page_native",
                            "gpu_samples": 7, "fallback_count": 0},
            "meshes": [{"dispatch_count": 100, "last_render_used_gpu": True,
                        "last_render_provisional": False, "lookup_fault_latched": False}]}}

    def test_page_native_commit_and_real_gpu_renderer_are_accepted(self):
        gui.require_gpu_stroke(self.state)

    def test_gpu_readback_is_also_a_legitimate_gpu_commit(self):
        self.state["painter"]["last_stroke"]["commit_route"] = "gpu_readback"
        gui.require_gpu_stroke(self.state)

    def test_host_dispatch_counter_cannot_replace_actual_gpu_samples(self):
        self.state["painter"]["meshes"][0]["dispatch_count"] = 1000000
        self.state["painter"]["last_stroke"]["gpu_samples"] = 0
        with self.assertRaises(RuntimeError):
            gui.require_gpu_stroke(self.state)

    def test_cpu_replay_cannot_pass_even_when_it_rendered_on_gpu(self):
        self.state["painter"]["last_stroke"]["commit_route"] = "cpu_replay_fallback"
        with self.assertRaises(RuntimeError):
            gui.require_gpu_stroke(self.state)

    def test_aborted_or_missing_commit_is_not_a_gpu_success(self):
        for route in ("aborted", "none", ""):
            state = copy.deepcopy(self.state)
            state["painter"]["last_stroke"]["commit_route"] = route
            with self.subTest(route=route), self.assertRaises(RuntimeError):
                gui.require_gpu_stroke(state)

    def test_unsupported_scope_cannot_pass_with_a_stale_gpu_route(self):
        self.state["painter"]["last_stroke"]["gpu_supported_scope"] = False
        with self.assertRaises(RuntimeError):
            gui.require_gpu_stroke(self.state)

    def test_gpu_route_with_any_stroke_fallback_is_rejected(self):
        for route in ("page_native", "gpu_readback"):
            state = copy.deepcopy(self.state)
            state["painter"]["last_stroke"].update(commit_route=route, fallback_count=1)
            with self.subTest(route=route), self.assertRaises(RuntimeError):
                gui.require_gpu_stroke(state)

    def test_gpu_commit_without_an_actual_gpu_render_is_rejected(self):
        self.state["painter"]["meshes"][0]["last_render_used_gpu"] = False
        with self.assertRaises(RuntimeError):
            gui.require_gpu_stroke(self.state)

    def test_provisional_render_cannot_satisfy_committed_gpu_display(self):
        self.state["painter"]["meshes"][0]["last_render_provisional"] = True
        with self.assertRaises(RuntimeError):
            gui.require_gpu_stroke(self.state)

    def test_lookup_fault_rejects_a_gpu_route_and_gpu_render(self):
        self.state["painter"]["meshes"][0]["lookup_fault_latched"] = True
        with self.assertRaises(RuntimeError):
            gui.require_gpu_stroke(self.state)

    def test_empty_mesh_list_cannot_claim_gpu_presentation(self):
        self.state["painter"]["meshes"] = []
        with self.assertRaises(RuntimeError):
            gui.require_gpu_stroke(self.state)


class GuiFreshProjectTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="gui-fixture-audit-unit-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.report = self.root / "regression-report.json"
        self.stdout = self.root / "pipeline.stdout.log"
        self.artifacts = self.root / "pipeline"
        self.canonical = self.artifacts / "canonical"
        self.canonical.mkdir(parents=True)
        self.project = self.canonical / "painted-project.3mf"
        with zipfile.ZipFile(self.project, "w") as archive:
            archive.writestr("3D/3dmodel.model", "<model/>")
        (self.canonical / "expected-model.json").write_text("{}")
        (self.canonical / "child-result.json").write_text("{}")
        self.started = dt.datetime.now(dt.timezone.utc)
        self.stdout.write_text("ApplicationPipeline artifacts=" + str(self.artifacts) + "\n")
        self.value = {"started_at": self.started.isoformat(), "tests": [
            {"name": "gpu_paint_application_pipeline", "status": "passed", "stdout": str(self.stdout)}]}
        self.write_report()

    def write_report(self):
        self.report.write_text(json.dumps(self.value))

    def test_fresh_retained_project_is_accepted(self):
        self.assertEqual(gui.fresh_project(self.report), self.project.resolve())

    def test_old_project_from_previous_run_is_rejected(self):
        old = self.started.timestamp() - 3600
        os.utime(self.project, (old, old))
        with self.assertRaises(RuntimeError):
            gui.fresh_project(self.report)

    def test_missing_child_or_semantic_fixture_is_rejected(self):
        (self.canonical / "expected-model.json").unlink()
        with self.assertRaises(RuntimeError):
            gui.fresh_project(self.report)

    def test_duplicate_pipeline_artifact_announcements_are_rejected(self):
        self.stdout.write_text(self.stdout.read_text() * 2)
        with self.assertRaises(RuntimeError):
            gui.fresh_project(self.report)

    def test_failed_component_cannot_supply_gui_fixture(self):
        self.value["tests"][0]["status"] = "failed"
        self.write_report()
        with self.assertRaises(RuntimeError):
            gui.fresh_project(self.report)

    def test_stdout_from_outside_this_gate_is_rejected(self):
        self.value["tests"][0]["stdout"] = str(self.root.parent / "unrelated.stdout.log")
        self.write_report()
        with self.assertRaises(RuntimeError):
            gui.fresh_project(self.report)

    def test_in_gate_stdout_cannot_reference_an_external_artifact_tree(self):
        external = tempfile.TemporaryDirectory(prefix="gui-external-artifacts-unit-")
        self.addCleanup(external.cleanup)
        directory = Path(external.name)
        canonical = directory / "canonical"
        canonical.mkdir()
        # All witnesses are fresh and structurally valid; only their ownership
        # directory differs. The previous stdout-only containment check accepted it.
        for path in self.canonical.iterdir():
            (canonical / path.name).write_bytes(path.read_bytes())
        self.stdout.write_text("ApplicationPipeline artifacts=" + str(directory) + "\n")
        with self.assertRaisesRegex(RuntimeError, "outside"):
            gui.fresh_project(self.report)

    def test_corrupt_project_is_rejected(self):
        self.project.write_bytes(b"not a ZIP3MF")
        with self.assertRaises((RuntimeError, zipfile.BadZipFile)):
            gui.fresh_project(self.report)


class GuiReportAuditTests(unittest.TestCase):
    REQUIRED_IDS = ("gpu_clear_reentry_history", "gpu_history_tools_cut_save",
                    "gpu_saved_new_process_reopen_and_actual_slice", "cpu_fallback_lifecycle",
                    "gpu_seam_exit_reentry", "gpu_support_exit_reentry", "gpu_fuzzy_exit_reentry")

    def setUp(self):
        self.source, self.executable = "a" * 64, "b" * 64
        temporary = tempfile.TemporaryDirectory(prefix='gui-active-save-report-')
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        rows = []
        for index, identifier in enumerate(self.REQUIRED_IDS):
            pid = 12000 + index
            row = {"id": identifier, "status": "passed", "native_pid": pid, "exit_code": 0,
                   "executable_sha256": self.executable, "checks": ["observed_business_check"]}
            if identifier.startswith("gpu_"):
                row.update(requires_gpu_lifetime_evidence=True,
                           gl_buffer_lifetimes={"verification_passed": True, "processes": [pid]})
            if identifier == 'gpu_history_tools_cut_save':
                from test_thumbnail_save_evidence import active_save_fixture
                directory = self.directory/'g1'
                row['active_save_receipt'] = active_save_fixture(directory, pid)
                row['artifact_directory'] = str(directory)
                row['profile_sha256'] = gui.sha256(directory/'paint.profile.log')
                row['checks'].append('real_active_painter_save')
            rows.append(row)
        self.report = {"schema_version": 1, "source_manifest_sha256": self.source,
                       "status": "passed", "scenarios": rows}

    def audit(self):
        return gui.audit_gui_report(self.report, self.source, self.executable)

    def assert_rejected(self):
        result = self.audit()
        self.assertEqual(result["status"], "failed", result)
        self.assertTrue(result["issues"], result)

    def test_complete_required_case_report_is_accepted(self):
        result = self.audit()
        self.assertEqual(result["status"], "passed", result)
        self.assertEqual(result["issues"], [])
        self.assertEqual(set(result["required_scenarios"]), set(self.REQUIRED_IDS))
        self.assertEqual(set(result["observed_scenarios"]), set(self.REQUIRED_IDS))

    def test_persisted_complete_required_report_roundtrip_is_accepted(self):
        path = self.directory/'gui-report.json'
        path.write_text(json.dumps(self.report), encoding='utf-8')
        self.report = json.loads(path.read_text(encoding='utf-8'))
        self.assertEqual(self.audit()['status'], 'passed')

    def test_persisted_active_save_annotation_summary_tamper_is_rejected(self):
        self.report = json.loads(json.dumps(self.report))
        receipt = self.report['scenarios'][1]['active_save_receipt']
        receipt['published_annotations']['paint'][0][1] += 1
        self.assert_rejected()

    def test_a_passed_summary_cannot_hide_callback_transport_failure(self):
        self.report['scenarios'][0]['transport_failure'] = {'error': 'unknown app callback'}
        self.assert_rejected()

    def test_original_history_scenario_requires_actual_active_save(self):
        self.report['scenarios'][1].pop('active_save_receipt')
        self.assert_rejected()

    def test_active_save_summary_tamper_cannot_hide_another_page(self):
        self.report['scenarios'][1]['active_save_receipt']['page_identity'] = [999]
        self.assert_rejected()

    def test_active_save_outside_original_case_is_rejected(self):
        self.report['scenarios'][1]['active_save_receipt']['saved_project'] = str(self.directory/'elsewhere.3mf')
        self.assert_rejected()

    def test_each_non_mmu_exit_reentry_case_remains_required(self):
        original = copy.deepcopy(self.report)
        for identifier in ('gpu_seam_exit_reentry', 'gpu_support_exit_reentry', 'gpu_fuzzy_exit_reentry'):
            self.report = copy.deepcopy(original)
            self.report['scenarios'] = [row for row in self.report['scenarios'] if row['id'] != identifier]
            with self.subTest(identifier=identifier):
                self.assert_rejected()

    def test_focused_non_mmu_pass_cannot_claim_complete_gui_acceptance(self):
        self.report['focused_diagnostic'] = True
        self.report['selected_scenarios'] = ['gpu_seam_exit_reentry']
        self.report['scenarios'] = [row for row in self.report['scenarios'] if row['id'] == 'gpu_seam_exit_reentry']
        self.assert_rejected()

    def test_top_passed_cannot_hide_missing_new_process_reload_and_slice(self):
        self.report["scenarios"] = [row for row in self.report["scenarios"]
                                    if row["id"] != "gpu_saved_new_process_reopen_and_actual_slice"]
        self.assert_rejected()

    def test_duplicate_case_cannot_replace_a_required_case(self):
        self.report["scenarios"][2] = copy.deepcopy(self.report["scenarios"][1])
        self.assert_rejected()

    def test_additional_unreviewed_case_is_rejected(self):
        extra = copy.deepcopy(self.report["scenarios"][-1])
        extra.update(id="unreviewed_extra", native_pid=12999)
        self.report["scenarios"].append(extra)
        self.assert_rejected()

    def test_malformed_and_unhashable_case_ids_are_rejected_without_crashing(self):
        for value in (None, [], {}, True, 1):
            with self.subTest(value=value):
                self.report["scenarios"][0]["id"] = value
                self.assert_rejected()

    def test_scenarios_must_be_an_array_of_objects(self):
        for value in (None, {}, "passed", [None], ["passed"]):
            with self.subTest(value=value):
                self.report["scenarios"] = value
                self.assert_rejected()

    def test_schema_is_explicit_integer_one(self):
        for value in (None, True, "1", 2):
            with self.subTest(value=value):
                self.report["schema_version"] = value
                self.assert_rejected()

    def test_source_digest_is_bound_to_this_gate(self):
        self.report["source_manifest_sha256"] = "c" * 64
        self.assert_rejected()

    def test_component_passed_rows_do_not_override_failed_top_level(self):
        self.report["status"] = "failed"
        self.assert_rejected()

    def test_failed_or_incomplete_required_row_is_rejected(self):
        for value in (None, "failed", "incomplete", "skipped"):
            with self.subTest(value=value):
                self.report["scenarios"][2]["status"] = value
                self.assert_rejected()

    def test_native_pid_must_be_positive_integer_not_boolean(self):
        for value in (None, 0, -1, True, "12000"):
            with self.subTest(value=value):
                self.report["scenarios"][0]["native_pid"] = value
                self.assert_rejected()

    def test_fresh_process_cases_cannot_reuse_native_pid(self):
        row = self.report["scenarios"][2]
        row["native_pid"] = self.report["scenarios"][0]["native_pid"]
        row["gl_buffer_lifetimes"]["processes"] = [row["native_pid"]]
        self.assert_rejected()

    def test_successful_exit_requires_integer_zero(self):
        for value in (None, False, "0", 1, 124):
            with self.subTest(value=value):
                self.report["scenarios"][0]["exit_code"] = value
                self.assert_rejected()

    def test_cleanup_error_invalidates_otherwise_passed_row(self):
        self.report["scenarios"][0]["cleanup_error"] = "owned GUI had to be terminated"
        self.assert_rejected()

    def test_first_paint_warning_cannot_be_hidden_by_final_passed_status(self):
        self.report["scenarios"][0]["first_paint_warning"] = {"type": "gpu_paint_preview_incomplete"}
        self.assert_rejected()

    def test_actual_executable_digest_must_match_each_process(self):
        self.report["scenarios"][3]["executable_sha256"] = "d" * 64
        self.assert_rejected()

    def test_empty_or_missing_business_checks_are_rejected(self):
        for value in (None, [], "passed"):
            with self.subTest(value=value):
                self.report["scenarios"][1]["checks"] = value
                self.assert_rejected()

    def test_gpu_case_cannot_disable_its_lifetime_requirement(self):
        self.report["scenarios"][0]["requires_gpu_lifetime_evidence"] = False
        self.assert_rejected()

    def test_missing_or_nonobject_gpu_lifetime_evidence_is_rejected(self):
        for value in (None, [], "passed", True):
            with self.subTest(value=value):
                self.report["scenarios"][0]["gl_buffer_lifetimes"] = value
                self.assert_rejected()

    def test_gpu_lifetime_verification_must_be_actual_boolean_true(self):
        for value in (None, False, 1, "true"):
            with self.subTest(value=value):
                self.report["scenarios"][0]["gl_buffer_lifetimes"]["verification_passed"] = value
                self.assert_rejected()

    def test_gpu_lifetime_log_must_belong_to_exactly_its_owned_process(self):
        for value in ([], [99999], [12000, 99999]):
            with self.subTest(value=value):
                self.report["scenarios"][0]["gl_buffer_lifetimes"]["processes"] = value
                self.assert_rejected()


class GuiArtifactPathTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="gui-path-unit-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.source = self.root / "presets"
        self.relative = Path("nested") / "reviewed-preset.json"
        (self.source / self.relative).parent.mkdir(parents=True)
        (self.source / self.relative).write_text("{}")

    def destination_with_longest_target(self, length, relative=None):
        relative = self.relative if relative is None else Path(relative)
        parent = self.root / "target"
        padding = length - len(str(parent.resolve())) - len(str(relative)) - 2
        self.assertGreater(padding, 0)
        destination = parent / ("d" * padding)
        self.assertEqual(len(str(destination.resolve() / relative)), length)
        return destination

    def test_registered_scenarios_have_short_stable_unique_directories(self):
        expected = {"gpu_clear_reentry_history": "g0", "gpu_history_tools_cut_save": "g1",
                    "gpu_saved_new_process_reopen_and_actual_slice": "r0", "cpu_fallback_lifecycle": "c0",
                    "gpu_seam_exit_reentry": "s0", "gpu_support_exit_reentry": "u0", "gpu_fuzzy_exit_reentry": "f0"}
        observed = {identity: gui.scenario_directory(self.root, identity) for identity in expected}
        self.assertEqual(observed, {identity: self.root / alias for identity, alias in expected.items()})
        self.assertEqual(len(set(observed.values())), 7)
        for identity in expected:
            self.assertEqual(gui.scenario_directory(self.root, identity), observed[identity])

    def test_unknown_scenario_cannot_choose_an_arbitrary_or_escaping_directory(self):
        for identity in ("unknown", "../g0", "", None):
            with self.subTest(identity=identity), self.assertRaises(RuntimeError):
                gui.scenario_directory(self.root, identity)

    def test_real_seed_target_longest_path_259_is_accepted_without_creating_it(self):
        destination = self.destination_with_longest_target(259)
        self.assertEqual(gui.validate_seed_paths(self.source, destination), 259)
        self.assertFalse(destination.exists())

    def test_real_seed_target_paths_at_or_above_max_path_are_rejected(self):
        for length in (260, 261):
            destination = self.destination_with_longest_target(length)
            with self.subTest(length=length), self.assertRaisesRegex(RuntimeError, "MAX_PATH"):
                gui.validate_seed_paths(self.source, destination)
            self.assertFalse(destination.exists())

    def test_seed_guard_accounts_for_nested_relative_path_not_only_destination(self):
        destination = self.destination_with_longest_target(261)
        self.assertLess(len(str(destination)), 260)
        with self.assertRaisesRegex(RuntimeError, "MAX_PATH"):
            gui.validate_seed_paths(self.source, destination)

    def test_empty_source_still_checks_its_destination_path(self):
        empty = self.root / "empty"
        empty.mkdir()
        parent = self.root / "target"
        for length in (259, 260):
            destination = parent / ("d" * (length - len(str(parent.resolve())) - 1))
            self.assertEqual(len(str(destination.resolve())), length)
            if length == 259:
                self.assertEqual(gui.validate_seed_paths(empty, destination), 259)
            else:
                with self.assertRaisesRegex(RuntimeError, "MAX_PATH"):
                    gui.validate_seed_paths(empty, destination)

    def test_seed_profile_rejects_long_paths_before_mkdir_or_copy(self):
        fake_root = self.root / "repository"
        presets = fake_root / "resources/profiles/Creality"
        (presets / self.relative).parent.mkdir(parents=True)
        (presets / self.relative).write_text("{}")
        relative = Path("system/Creality") / self.relative
        destination = self.destination_with_longest_target(261, relative)
        with mock.patch.object(gui, "ROOT", fake_root), \
                mock.patch.object(gui.shutil, "copytree") as copytree, \
                mock.patch.object(gui.shutil, "copy2") as copy2:
            with self.assertRaisesRegex(RuntimeError, "MAX_PATH"):
                gui.seed_profile(destination)
        copytree.assert_not_called()
        copy2.assert_not_called()
        self.assertFalse(destination.exists())


class CleanupContracts(unittest.TestCase):
    def test_primary_save_error_survives_cleanup_failure(self):
        report = dict(status='failed', error='production Save incomplete')
        gui.close_after_case(mock.Mock(close=mock.Mock(side_effect=RuntimeError('quit still pending'))), report)
        self.assertEqual(report['error'], 'production Save incomplete')
        self.assertEqual(report['cleanup_error'], 'quit still pending')

    def test_cleanup_failure_after_success_remains_failure(self):
        report = dict(status='passed')
        with self.assertRaises(RuntimeError): gui.close_after_case(mock.Mock(close=mock.Mock(side_effect=RuntimeError('quit failed'))), report)
        self.assertEqual(report['status'], 'failed')

    def test_inner_cleanup_detail_is_preserved(self):
        report = dict(status='failed', error='first save failure')
        def fail():
            report['cleanup_error'] = 'specific pending publication'; raise RuntimeError('generic no natural close')
        gui.close_after_case(mock.Mock(close=fail), report)
        self.assertEqual(report['cleanup_error'], 'specific pending publication')
        self.assertEqual(report['error'], 'first save failure')

    def test_successful_cleanup_does_not_hide_primary(self):
        report = dict(status='failed', error='first failure')
        gui.close_after_case(mock.Mock(), report)
        self.assertEqual(report['error'], 'first failure')


class LogicalCloseContracts(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(); self.addCleanup(temporary.cleanup)
        self.app = gui.Application.__new__(gui.Application)
        self.app.closing = False; self.app.directory = Path(temporary.name)
        self.app.op = mock.Mock()
        self.closed = dict(gizmo_name='none', gizmo_on=False, paint_on=False,
                           painter_on=False, cut_on=False, project_page_state=0)

    def pending(self, page_state=2):
        return dict(self.closed, gizmo_name='painting', project_page_state=page_state)

    def test_actual_off_ready_then_off_page_zero_waits_readonly_for_undefined(self):
        self.app.state = mock.Mock(side_effect=[self.pending(), self.pending(0), self.closed])
        with mock.patch.object(gui.time, 'sleep'):
            actual = self.app.settled(paint=False, logical_closed=True)
        self.assertEqual(actual, self.closed)
        self.assertEqual(self.app.state.call_count, 3)
        self.assertEqual(self.app.op.call_args_list, [mock.call('render')]*3)

    def reject_retained(self, state):
        self.app.state = mock.Mock(return_value=state)
        with mock.patch.object(gui.time, 'monotonic', side_effect=[0., 0., 2.]), \
                mock.patch.object(gui.time, 'sleep'):
            with self.assertRaisesRegex(RuntimeError, 'never reached settled'):
                self.app.settled(paint=False, logical_closed=True, timeout=1.)
        self.app.op.assert_called_once_with('render')

    def test_off_and_ready_is_not_logical_close(self):
        self.reject_retained(self.pending())

    def test_off_and_page_zero_but_retained_manager_slot_is_not_logical_close(self):
        self.reject_retained(self.pending(0))

    def test_real_undefined_off_notrequired_is_closed(self):
        self.app.state = mock.Mock(return_value=self.closed)
        self.assertEqual(self.app.settled(paint=False, logical_closed=True), self.closed)

    def test_active_cut_keeps_original_paint_false_cut_true_contract(self):
        cut = dict(self.closed, cut_on=True, gizmo_name='cut', gizmo_on=True)
        self.app.state = mock.Mock(return_value=cut)
        self.assertEqual(self.app.settled(paint=False, cut=True), cut)

    def test_cleanup_waits_already_off_retained_slot_without_another_toggle(self):
        self.app.process = mock.Mock(returncode=0)
        self.app.process.poll.return_value = None
        self.app.channel = mock.Mock()
        self.app.output = self.app.error = self.app.transcript = None
        self.app.report = dict(status='passed')
        self.app.state = mock.Mock(return_value=self.pending())
        self.app.settled = mock.Mock(return_value=self.closed)
        self.app.close()
        self.app.settled.assert_called_once_with(paint=False, cut=False, painter=False, logical_closed=True)
        self.app.op.assert_called_once_with('quit')
        self.app.process.terminate.assert_not_called()


if __name__ == "__main__":
    unittest.main()
