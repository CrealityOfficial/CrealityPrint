import copy
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import unittest

import cpu_page_reference_raster as raster


class StrictReferenceTests(unittest.TestCase):
    def test_post_draw_failure_requires_frame_specific_receipt_suppression(self):
        receipt=dict(state='failed',complete=False,fault_after_reference_draw=True,
                     error='injected failure after independent reference draw',
                     candidate_receipt_suppressed=True,reference_frame=True,
                     suppressed_frame_serial=22,candidate_performance_evidence=False)
        self.assertTrue(raster.validate_failed_reference_suppression(receipt,[dict(frame_serial=21)])['complete'])
        with self.assertRaises(ValueError):
            raster.validate_failed_reference_suppression(receipt,[dict(frame_serial=22)])
        receipt['candidate_receipt_suppressed']=False
        with self.assertRaises(ValueError):
            raster.validate_failed_reference_suppression(receipt,[dict(frame_serial=21)])

    def fixture(self, folder):
        path = Path(folder)
        identity = dict(request=7, parameter_generation=3, source_mesh_revision=11,
                        source_commit_revision=19, seed_key=[4, 0, 0, 0], material=4,
                        angle_degrees=30., clip_active=False, clip_plane=[0., 0., 0., 0.],
                        view_model=list(range(16)), projection=list(range(16)), viewport=[0, 0, 4, 2])
        uv = [4, 0, 0, 1 << 31, 0, 5]
        floats = [0., 0., 0., 1., 0., 0.]
        raw_uv, raw_float = struct.pack('<6q', *uv), struct.pack('<6f', *floats)
        header = [raster.MAGIC, 1, 96, 72, 1, 7, 3, 11, 19,
                  raster.fnv(raw_uv), raster.fnv(raw_float), 0]
        binary = path/'oracle.bin'
        binary.write_bytes(struct.pack('<12Q', *header)+raw_uv+raw_float)
        uv_path = path/'boundary.jsonl'
        uv_path.write_text(json.dumps(uv)+'\n')
        manifest = dict(schema=raster.ORACLE_SCHEMA, identity={k:v for k,v in identity.items()
                        if k not in ('view_model', 'projection', 'viewport')}, binary_path=str(binary),
                        root_uv_path=str(uv_path), count=1, production_selector_oracle=True,
                        candidate_members_consumed=False, float_source='production_selector_vertices',
                        root_uv_fnv=f'{header[9]:016x}', float_fnv=f'{header[10]:016x}')
        manifest_path=path/'oracle.json'; manifest_path.write_text(json.dumps(manifest))
        base=bytearray([20, 90, 100, 255]*8); actual=bytearray(base)
        # These two pixels represent the historical adjacent thin-face pixels.
        actual[4:12]=bytes([255]*8)
        depth=struct.pack('<8f', *([.5]*8))
        files={}
        for name,data in dict(base_rgba=base, actual_rgba=actual, reference_rgba=actual,
                              base_depth=depth, actual_depth=depth, reference_depth=depth,
                              reference_base_rgba=base, reference_base_depth=depth).items():
            target=path/(name+'.raw');target.write_bytes(data);files[name]=str(target)
        receipt=dict(schema=raster.RASTER_SCHEMA, complete=True, independent_geometry=True,
                     same_actual_framebuffer=True, base_equal=True, depth_unchanged=True,
                     state_equal=True, candidate_receipt_suppressed=True, reference_frame=True,
                     actual_frame=21, reference_frame_serial=22, identity=identity,
                     width=4, height=2, oracle_manifest_path=str(manifest_path), files=files)
        receipt.update(oracle_root_uv_fnv=manifest['root_uv_fnv'],oracle_float_fnv=manifest['float_fnv'])
        return receipt

    def test_exact_pair_passes_with_thin_adjacent_pixels(self):
        with tempfile.TemporaryDirectory() as folder:
            receipt=self.fixture(folder)
            result=raster.compare_reference_raster(receipt, receipt['identity'])
            self.assertTrue(result['complete']);self.assertEqual(result['expected_white_pixels'], 2)

    def test_candidate_boundary_reference_does_not_claim_membership(self):
        with tempfile.TemporaryDirectory() as folder:
            receipt=self.fixture(folder);path=Path(receipt['oracle_manifest_path'])
            manifest=json.loads(path.read_text())
            manifest.update(schema='gpu_fill_candidate_boundary_selector_f32_v1',
                            production_selector_oracle=False, candidate_boundary_consumed=True,
                            independent_membership=False, root_count=6)
            path.write_text(json.dumps(manifest))
            result=raster.compare_reference_raster(receipt,receipt['identity'])
            self.assertTrue(result['complete'])
            self.assertTrue(result['candidate_boundary_consumed'])
            self.assertFalse(result['independent_membership'])
            for key,value in [('independent_membership',True),('candidate_boundary_consumed',False),
                              ('production_selector_oracle',True),('root_count',4)]:
                bad=dict(manifest);bad[key]=value;path.write_text(json.dumps(bad))
                with self.assertRaises(ValueError):raster.compare_reference_raster(receipt,receipt['identity'])

    def test_missing_historical_pair_is_failure(self):
        with tempfile.TemporaryDirectory() as folder:
            receipt=self.fixture(folder)
            Path(receipt['files']['actual_rgba']).write_bytes(Path(receipt['files']['base_rgba']).read_bytes())
            with self.assertRaisesRegex(ValueError, 'pixel'):
                raster.compare_reference_raster(receipt, receipt['identity'])

    def test_stale_identity_and_incomplete_are_failures(self):
        with tempfile.TemporaryDirectory() as folder:
            receipt=self.fixture(folder)
            for key,value in [('request',8), ('clip_plane',[0.,0.,1.,.37]), ('projection',[0]*16)]:
                changed=copy.deepcopy(receipt['identity']);changed[key]=value
                with self.assertRaises(ValueError):raster.compare_reference_raster(receipt,changed)
            receipt['complete']=False
            with self.assertRaises(ValueError):raster.compare_reference_raster(receipt,receipt['identity'])

    def test_changed_base_or_depth_is_failure(self):
        for name in ('reference_base_rgba','reference_base_depth','actual_depth','reference_depth'):
            with self.subTest(name=name),tempfile.TemporaryDirectory() as folder:
                receipt=self.fixture(folder);target=Path(receipt['files'][name])
                value=bytearray(target.read_bytes());value[0]^=1;target.write_bytes(value)
                with self.assertRaises(ValueError):raster.compare_reference_raster(receipt,receipt['identity'])

    def test_binary_order_hash_and_candidate_source_rejected(self):
        with tempfile.TemporaryDirectory() as folder:
            receipt=self.fixture(folder);manifest_path=Path(receipt['oracle_manifest_path'])
            manifest=json.loads(manifest_path.read_text())
            Path(manifest['root_uv_path']).write_text('[5,0,0,2147483648,0,4]\n')
            with self.assertRaises(ValueError):raster.compare_reference_raster(receipt,receipt['identity'])

    def test_open_other_root_sentinel_matches_protocol(self):
        with tempfile.TemporaryDirectory() as folder:
            receipt=self.fixture(folder);manifest_path=Path(receipt['oracle_manifest_path'])
            manifest=json.loads(manifest_path.read_text());binary=Path(manifest['binary_path'])
            raw=bytearray(binary.read_bytes());uv=list(struct.unpack('<6q',raw[96:144]));uv[5]=0xffffffff
            raw[96:144]=struct.pack('<6q',*uv);digest=raster.fnv(raw[96:144]);struct.pack_into('<Q',raw,72,digest)
            binary.write_bytes(raw);Path(manifest['root_uv_path']).write_text(json.dumps(uv)+'\n')
            manifest['root_uv_fnv']=f'{digest:016x}';manifest_path.write_text(json.dumps(manifest))
            receipt['oracle_root_uv_fnv']=manifest['root_uv_fnv']
            self.assertTrue(raster.compare_reference_raster(receipt,receipt['identity'])['complete'])
            manifest['candidate_members_consumed']=True;manifest_path.write_text(json.dumps(manifest))
            with self.assertRaises(ValueError):raster.compare_reference_raster(receipt,receipt['identity'])


if __name__=='__main__': unittest.main()
