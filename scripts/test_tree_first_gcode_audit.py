"""Literal native-support and event-ledger audit regressions; no slicer oracle."""
import csv
import math
from pathlib import Path
import random
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from audit_organic_slim_gcode import scan
from export_organic_slim_event_audit import events, export

AREA = math.pi * 1.75 ** 2 / 4.


def literal(diameters="1.75,1.75", parts=None):
    parts = [4. * AREA, 0., 0.] if parts is None else parts
    keys = ("native_tree_credit_mm3", "model_credit_mm3", "other_support_credit_mm3")
    split = " ".join(f"{k}={v:.17g}" for k, v in zip(keys, parts))
    return "\n".join(("; gcode_flavor = klipper", f"; filament_diameter = {diameters}",
        "G21", "G90", "M83", "T0", "G92 E0",
        "; FLUSH_RECEIVER_EXECUTION route=full_template_partial old=0 new=1 occurrence=0 state_audit=strict",
        "T1", "; FLUSH_START", "G1 E2", "; FLUSH_END",
        "; FLUSH_RECEIVER_START SUPPORT_BODY", "G1 X1 E4",
        "; TREE_PROGRAM_MEMBER_COMPLETE object=0 instance=0 layer=1 program=1 member=0 root=0 gen=1 tool=1 "
        f"credit_mm3={4.*AREA:.17g} motion_mm3={4.*AREA:.17g}",
        "; FLUSH_RECEIVER_END",
        f"; FLUSH_RECEIVER_EVENT z_key=40000 old=0 new=1 occurrence=0 required_mm3={6.*AREA:.17g} "
        f"floor_mm3=0 credit_mm3={4.*AREA:.17g} actual_external_mm3={2.*AREA:.17g} "
        f"actual_internal_mm3={4.*AREA:.17g} {split} remaining_credit_mm3={2.*AREA:.17g} executed_target_covered=0", ""))


class TreeFirstAudit(unittest.TestCase):
    def run_scan(self, text):
        return scan(Path("literal-native-support.gcode"), 6. * AREA, literal_text=text)

    def test_current_native_three_category_receipts_reconcile_real_motion(self):
        facts, rows = self.run_scan(literal())
        self.assertEqual(facts["events"], 1)
        self.assertAlmostEqual(rows[0]["integrated_internal_mm3"], 4. * AREA)

    def test_native_reference_without_density_target_has_no_full_target_claim(self):
        native = literal().replace("executed_target_covered=0", "density_target=0")
        facts, rows = self.run_scan(native)
        self.assertEqual(facts["complete_internal_events"], 0)
        self.assertEqual(rows[0]["full"], 0)
        with self.assertRaises((ValueError, KeyError)):
            self.run_scan(native.replace("density_target=0", "density_target=1"))

    def test_three_identical_filaments_with_only_two_used(self):
        facts, _ = self.run_scan(literal("1.75,1.75,1.75"))
        self.assertEqual(facts["target_T_commands"], 1)

    def test_reported_member_motion_is_checked_without_retired_duty_fields(self):
        with self.assertRaises(ValueError):
            self.run_scan(literal().replace(f"motion_mm3={4.*AREA:.17g}", f"motion_mm3={5.*AREA:.17g}"))

    def test_native_program_credit_cannot_be_relabelled_as_model_with_same_total(self):
        with self.assertRaises(ValueError):
            self.run_scan(literal(parts=[AREA, 3. * AREA, 0.]))

    def test_retired_nonzero_supplemental_credit_fails_closed(self):
        with self.assertRaises(ValueError):
            self.run_scan(literal().replace("model_credit_mm3=0", "added_tree_credit_mm3=1 model_credit_mm3=0"))

    def test_stock_start_and_end_macros_are_outside_audited_windows(self):
        text = literal().replace("T0\n", "M140 S0\nSTART_PRINT EXTRUDER_TEMP=220 BED_TEMP=55\nT0\n")
        text = text.replace("T1\n", "T1\nSET_PRESSURE_ADVANCE ADVANCE=0.067\n") + "END_PRINT\n"
        self.run_scan(text)
        self.run_scan(text + "M73 P100 R0\n")
        for invalid in (literal().replace("G1 E2", "START_PRINT EXTRUDER_TEMP=220\nG1 E2"), text + "G1 X20 E1\n"):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                self.run_scan(invalid)

    def test_nonuniform_diameter_remains_outside_parser_contract(self):
        with self.assertRaises(ValueError):
            self.run_scan(literal("1.75,2.85,1.75"))

    def test_visible_bed_crossings_are_separate_from_external_events(self):
        text = literal().replace("; filament_diameter", "; bed_shape = 0x0,10x0,10x10,0x10\n; filament_diameter")
        text = text.replace("G92 E0\n", "G92 E0\nG1 X1 Y1\n").replace("T1\n", "G1 X20 Y1\nT1\n")
        facts, _ = self.run_scan(text)
        self.assertEqual(facts["template_bed_exit_endpoints"], 1)
        self.assertEqual(facts["template_bed_return_endpoints"], 1)
        self.assertEqual(facts["visible_bed_exit_endpoints"], 1)
        self.assertEqual(facts["visible_bed_return_endpoints"], 1)
        self.assertEqual(facts["station_entries"], 0)

    def test_credit_partition_is_conserved_for_seeded_mutations(self):
        rng = random.Random(20261024)
        for index in range(40):
            parts = [4. * AREA, 0., 0.]
            parts[rng.randrange(3)] += .01 + rng.random()
            with self.subTest(index=index), self.assertRaises(ValueError):
                self.run_scan(literal(parts=parts))


class NativeEventExport(unittest.TestCase):
    def test_native_receipts_export_without_growth_controls(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            path = directory / "native.gcode"
            path.write_text(literal().replace("executed_target_covered=0", "density_target=0"), encoding="utf-8")
            summaries = export(directory)
            self.assertEqual(len(summaries), 1)
            with (directory / "native_events.csv").open(encoding="utf-8-sig", newline="") as handle:
                rows = list(csv.DictReader(handle))
            self.assertEqual(len(rows), 1)
            self.assertAlmostEqual(float(rows[0]["actual_internal_mm3"]), 4. * AREA)
            self.assertEqual(int(rows[0]["full"]), 0)

    def test_duplicate_receipts_and_false_full_flags_are_rejected(self):
        text = literal()
        receipt = next(line for line in text.splitlines() if line.startswith("; FLUSH_RECEIVER_EVENT "))
        for invalid in (text + receipt, text.replace("executed_target_covered=0", "executed_target_covered=1"),
                        text.replace("executed_target_covered=0", "executed_target_covered=2")):
            with tempfile.TemporaryDirectory() as temporary:
                path = Path(temporary) / "native.gcode"
                path.write_text(invalid, encoding="utf-8")
                with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                    events(path)


if __name__ == "__main__":
    unittest.main()
