"""Independent CPU audit of real packed binary records, with hand-built fixtures."""
import copy
import hashlib
import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest


HERE=Path(__file__).resolve().parent


class PackedAuditControls(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        path=HERE/'packed_audit.py'
        cls.audit=None
        if path.is_file():
            spec=importlib.util.spec_from_file_location('packed_audit_controls',path)
            cls.audit=importlib.util.module_from_spec(spec);spec.loader.exec_module(cls.audit)

    def decode(self,*args,**kwargs):
        self.assertIsNotNone(self.audit,'independent packed auditor is not implemented')
        return self.audit.decode_packed(*args,**kwargs)

    def matrix(self,records):
        self.assertIsNotNone(self.audit,'independent packed auditor is not implemented')
        return self.audit.audit_matrix(records)

    def packed(self,path,nodes=None,links=None,begin=0,count=2):
        nodes=[(1,0,0,0,3),(0,0,0,0,3)] if nodes is None else nodes
        links=[(0,1,0x80000000)] if links is None else links
        words=[1,begin,count,len(nodes),len(links),6+5*len(nodes)+3*len(links)]
        words += [word for node in nodes for word in node]
        words += [word for link in links for word in link]
        path.write_bytes(struct.pack('<'+'I'*len(words),*words))
        return path

    def record(self,path,mode='baseline'):
        row=dict(begin=0,count=2,status=[2,1,0,1,2,1,76,2],disposition='accepted',
                 retained=mode=='retain_valid',artifact_file=str(path),gpu_interval_ms=[1]*6)
        return dict(window='ordinary',mode=mode,bindings=dict(source_manifest_sha256='a'*64,
            executable_sha256='b'*64,asset_sha256='c'*64,shader_sha256={name:'d'*64 for name in
            ('canonical.cs','block_source.cs','block_build.cs','block_pack.cs')}),
            report=dict(config=dict(diagnostics=dict(artifact_directory=str(path.parent)))),
            native_window=dict(block_window=dict(source_root_begin=0,next_source_root=2,
                processed_source_roots=2,source=dict(identity=[1,8461756,7]),
                diagnostics=dict(ledger=[row],final_ranges=[[0,2]]))))

    def test_reordering_undirected_endpoints_and_signed_zero_normalize(self):
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp)
            a=self.packed(root/'a.packed')
            b=self.packed(root/'b.packed',[(0,0,0,0,3),(1,0,0,0,3)],[(1,0,0)])
            first,second=self.decode(a),self.decode(b)
            self.assertEqual(first['nodes'],[(0,0,0,0,3),(1,0,0,0,3)])
            self.assertEqual(first['links'],[(0,1,0)])
            self.assertEqual(first['nodes'],second['nodes'])
            self.assertEqual(first['links'],second['links'])

    def test_every_header_key_endpoint_and_weight_is_validated(self):
        with tempfile.TemporaryDirectory() as temp:
            path=self.packed(Path(temp)/'a.packed')
            original=path.read_bytes()
            # version, range count, node root, unused path bits, depth, material,
            # link endpoint and NaN must all fail independently.
            for offset,value in ((0,2),(2,0),(6,2),(7,1),(9,32),(10,130),(16,2),(18,0x7fc00000)):
                raw=bytearray(original);struct.pack_into('<I',raw,offset*4,value);path.write_bytes(raw)
                with self.subTest(offset=offset),self.assertRaises(ValueError):self.decode(path)
            path.write_bytes(original+b'\0\0\0\0')
            with self.assertRaises(ValueError):self.decode(path)

    def test_duplicate_canonical_keys_and_wrong_range_or_digest_fail(self):
        with tempfile.TemporaryDirectory() as temp:
            path=self.packed(Path(temp)/'a.packed',[(0,0,0,0,3),(0,0,0,0,2)])
            with self.assertRaises(ValueError):self.decode(path)
            self.packed(path)
            with self.assertRaises(ValueError):self.decode(path,expected_range=(1,2))
            with self.assertRaises(ValueError):self.decode(path,expected_sha256='0'*64)

    def test_file_size_limit_is_checked_before_decoding(self):
        with tempfile.TemporaryDirectory() as temp:
            path=Path(temp)/'huge.packed'
            with path.open('wb') as stream:stream.truncate(33554436)
            with self.assertRaises(ValueError):self.decode(path)

    def test_links_must_form_a_same_material_forest(self):
        with tempfile.TemporaryDirectory() as temp:
            path=Path(temp)/'a.packed'
            self.packed(path,[(0,0,0,0,3),(1,0,0,0,5)])
            with self.assertRaises(ValueError):self.decode(path)
            nodes=[(0,0,0,1,3),(0,1,0,1,3),(0,2,0,1,3),(0,3,0,1,3)]
            self.packed(path,nodes,[(0,1,0),(1,2,0),(2,0,0)])
            with self.assertRaises(ValueError):self.decode(path)

    def test_exact_logical_outputs_and_replayed_artifacts_verify_same_work(self):
        with tempfile.TemporaryDirectory() as temp:
            path=self.packed(Path(temp)/'a.packed')
            baseline=self.record(path)
            candidate=self.record(path,'retain_valid')
            row=candidate['native_window']['block_window']['diagnostics']['ledger'][0]
            discarded=copy.deepcopy(row);discarded['disposition']='discarded';discarded['retained']=True
            row['disposition']='replayed'
            candidate['native_window']['block_window']['diagnostics']['ledger'].insert(0,discarded)
            result=self.matrix([baseline,candidate])
            self.assertEqual(result['status'],'same_work_verified')
            self.assertTrue(result['windows']['ordinary']['same_work'])
            self.assertEqual(result['windows']['ordinary']['retain_valid']['discarded_artifacts'],1)

    def test_same_partition_different_material_or_link_fails(self):
        with tempfile.TemporaryDirectory() as temp:
            a=self.packed(Path(temp)/'a.packed')
            b=self.packed(Path(temp)/'b.packed',[(1,0,0,0,5),(0,0,0,0,3)])
            result=self.matrix([self.record(a),self.record(b,'retain_valid')])
            self.assertEqual(result['status'],'failed_output_audit')
            self.assertFalse(result['windows']['ordinary']['same_work'])
            self.packed(b,links=[(0,1,0x3f000000)])
            self.assertEqual(self.matrix([self.record(a),self.record(b,'retain_valid')])['status'],
                             'failed_output_audit')

    def test_missing_or_different_partition_and_identity_do_not_claim_equal_work(self):
        with tempfile.TemporaryDirectory() as temp:
            path=self.packed(Path(temp)/'a.packed')
            baseline=self.record(path);candidate=self.record(path,'retain_valid')
            for change in ('missing','partition','identity','binding'):
                item=copy.deepcopy(candidate)
                if change=='missing':item['native_window']['block_window']['diagnostics']['ledger'][0]['artifact_file']=None
                if change=='partition':item['native_window']['block_window']['diagnostics']['final_ranges']=[[0,1],[1,1]]
                if change=='identity':item['native_window']['block_window']['source']['identity']=[9]
                if change=='binding':item['bindings']['executable_sha256']='different'
                with self.subTest(change=change):
                    self.assertEqual(self.matrix([baseline,item])['status'],'comparison_unavailable')

    def test_discarded_artifact_corruption_is_not_ignored(self):
        with tempfile.TemporaryDirectory() as temp:
            path=self.packed(Path(temp)/'a.packed');bad=Path(temp)/'bad.packed';bad.write_bytes(b'bad')
            baseline=self.record(path);candidate=self.record(path,'retain_valid')
            row=copy.deepcopy(baseline['native_window']['block_window']['diagnostics']['ledger'][0])
            row.update(disposition='discarded',artifact_file=str(bad))
            baseline['native_window']['block_window']['diagnostics']['ledger'].append(row)
            self.assertEqual(self.matrix([baseline,candidate])['status'],'failed_output_audit')

    def test_missing_artifact_directory_is_unavailable_and_path_escape_fails(self):
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp);path=self.packed(root/'a.packed')
            baseline=self.record(path);candidate=self.record(path,'retain_valid')
            del candidate['report']['config']['diagnostics']
            self.assertEqual(self.matrix([baseline,candidate])['status'],'comparison_unavailable')
            candidate=self.record(path,'retain_valid')
            other=root/'isolated';other.mkdir()
            candidate['report']['config']['diagnostics']['artifact_directory']=str(other)
            self.assertEqual(self.matrix([baseline,candidate])['status'],'failed_output_audit')

    def test_ledger_limits_and_global_identity_binding_prerequisites(self):
        with tempfile.TemporaryDirectory() as temp:
            path=self.packed(Path(temp)/'a.packed')
            baseline=self.record(path);candidate=self.record(path,'retain_valid')
            for size in (65,1025):
                item=copy.deepcopy(candidate)
                ledger=item['native_window']['block_window']['diagnostics']['ledger']
                item['native_window']['block_window']['diagnostics']['ledger']=ledger*size
                self.assertEqual(self.matrix([baseline,item])['status'],'failed_output_audit')
            other=copy.deepcopy(baseline);other['window']='overflow'
            other['native_window']['block_window']['source']['identity']=[9]
            other_candidate=copy.deepcopy(other);other_candidate['mode']='retain_valid'
            self.assertEqual(self.matrix([baseline,candidate,other,other_candidate])['status'],
                             'comparison_unavailable')
            baseline['bindings']['executable_sha256']='invalid'
            candidate['bindings']['executable_sha256']='invalid'
            self.assertEqual(self.matrix([baseline,candidate])['status'],'comparison_unavailable')


if __name__=='__main__':unittest.main()
