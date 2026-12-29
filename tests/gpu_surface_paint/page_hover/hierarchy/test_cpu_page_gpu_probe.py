import copy
import json
from pathlib import Path
import struct
import tempfile
import unittest
import cpu_page_gpu_probe as probe
import test_cpu_page_reference_raster as strict_fixture


class ProbeEvidenceTests(unittest.TestCase):
    def test_indexed_buffer_effective_range_is_proven_against_storage(self):
        def row(start=0,size=0,storage=64,buffer=11):
            return dict(binding=2,buffer=buffer,raw_indexed_start=start,raw_indexed_size=size,storage_bytes=storage,
                        start=start,size=storage if size==0 else size,
                        size_source='base_zero_sentinel' if size==0 else 'indexed_query',query_error=0,error_before=0,valid=True)
        for valid in (row(),row(size=64),row(start=4,size=32,storage=68)):
            probe.validate_ssbo_binding(valid)
        invalids=[row(buffer=0),row(storage=0),row(start=1),row(size=-1),row(start=-1,size=32),
                  row(start=33,size=32),row(start=(1<<63)-1,size=32)]
        changed=row();changed['size']=32;invalids.append(changed)
        changed=row(size=32);changed['size_source']='explicit_range';invalids.append(changed)
        changed=row();changed['query_error']=1282;invalids.append(changed)
        changed=row();changed['raw_indexed_size']=False;invalids.append(changed)
        changed=row();del changed['storage_bytes'];invalids.append(changed)
        changed=row();del changed['error_before'];invalids.append(changed)
        changed=row();del changed['valid'];invalids.append(changed)
        for invalid in invalids:
            with self.subTest(binding=invalid),self.assertRaises(ValueError):probe.validate_ssbo_binding(invalid)
    def layout(self,program=31):
        return dict(schema='gpu_contour_tf_layout_v1',program=program,current_program=program,linked=1,
            count=2,mode=35980,error_before=0,query_error=0,layout_query_supported=True,
            legacy=[dict(index=0,name='clipped',length=7,size=1,type=5126,error=0),
                    dict(index=1,name='gl_Position',length=11,size=1,type=35666,error=0)],
            varying_resource_count=2,varyings=[dict(index=0,name='clipped',type=5126,array_size=1,offset=16,buffer_index=0,error=0),
                dict(index=1,name='gl_Position',type=35666,array_size=1,offset=0,buffer_index=0,error=0)],
            buffer_resource_count=1,buffers=[dict(index=0,binding=0,stride=20,active_variables=2,error=0)])

    def test_reflection_enumeration_order_never_substitutes_for_exact_byte_layout(self):
        reflected=self.layout();probe.validate_tf_layout(reflected,31)
        reflected['legacy'].reverse();reflected['varyings'].reverse();probe.validate_tf_layout(reflected,31)
        reflected=self.layout();reflected['varyings'][0]['index']=1;reflected['varyings'][1]['index']=0
        probe.validate_tf_layout(reflected,31) # APIs need not associate the same variable with the same index.
        for change in ('swap_offsets','duplicate','missing','type','stride','buffer','program','query_error'):
            invalid=copy.deepcopy(self.layout())
            if change=='swap_offsets':invalid['varyings'][0]['offset'],invalid['varyings'][1]['offset']=0,4
            if change=='duplicate':invalid['varyings'][1]=copy.deepcopy(invalid['varyings'][0])
            if change=='missing':invalid['varyings'].pop()
            if change=='type':invalid['varyings'][1]['type']=5126
            if change=='stride':invalid['buffers'][0]['stride']=24
            if change=='buffer':invalid['varyings'][0]['buffer_index']=1
            if change=='program':invalid['current_program']=32
            if change=='query_error':invalid['varyings'][0]['error']=1282
            with self.subTest(change=change),self.assertRaises(ValueError):probe.validate_tf_layout(invalid,31)
    def evidence(self):
        return dict(schema=probe.SCHEMA,complete=True,capture_vertices=True,capture_samples=True,
                    candidate_performance_evidence=False,link_observation='instrumented_initial_link_not_prior_binary',
                    gpu_limit_bytes=32<<20,gpu_peak_bytes=29_018_176,gpu_live_bytes=1_352_280,
                    retained_reference_bytes=1_352_280,cpu_additional_reservation_bytes=8<<20,
                    cpu_joint_reservation_bytes=16<<20,all_transient_objects_deleted=True,
                    retirement=dict(valid=True,pending_bytes=0,pending_objects=0,admission_blocked=False),
                    width=1535,height=992,samples=4,roi_gl=[688,296,288,128],
                    tf_varyings=['gl_Position','clipped'],tf_stride_bytes=20,
                    draws=dict(actual=dict(complete=True,lines=56345,primitives_written=56345,vertices=112690),
                               reference=dict(complete=True,lines=56345,primitives_written=56345,vertices=112690)),
                    stages={name:dict(complete=True,samples=4,width=1535,height=992,roi_gl=[688,296,288,128],
                                      framebuffer=0,color_internal_format='RGBA8',depth_internal_format='DEPTH24_STENCIL8',
                                      sample_storage='copied_equal_samples_no_resolve',private_rasterized=False)
                            for name in ('actual_base','actual_after','reference_base','reference_after')})

    def test_structural_evidence_requires_all_actual_sample_stages(self):
        evidence=self.evidence();probe.validate_structure(evidence)
        for change in ('resolved','budget','tf_count','missing_stage','relinked','retirement'):
            value=copy.deepcopy(evidence)
            if change=='resolved':value['stages']['actual_base']['sample_storage']='resolved_depth'
            if change=='budget':value['gpu_peak_bytes']=33<<20
            if change=='tf_count':value['draws']['actual']['primitives_written']-=1
            if change=='missing_stage':del value['stages']['reference_base']
            if change=='relinked':value['link_observation']='prior_binary_unchanged'
            if change=='retirement':value['retirement'].update(pending_bytes=25<<20,pending_objects=5,admission_blocked=True)
            with self.subTest(change=change),self.assertRaises(ValueError):probe.validate_structure(value)

    def test_depth_and_color_cannot_coexist_under_cap(self):
        bytes_=1535*992*4*4
        self.assertGreater(bytes_*2,32<<20)
        self.assertLessEqual(bytes_+56345*40+56345*24+288*32*4*16,32<<20)

    def dataset(self,folder):
        path=Path(folder);oracle=strict_fixture.StrictReferenceTests().fixture(folder);identity=oracle['identity']
        data=self.evidence();data.update(width=4,height=2,roi_gl=[0,0,4,2],coverage_semantics='sample_color_changed_mask',directory=folder)
        edges=path/'draw.u32';edges.write_bytes(struct.pack('<8I',4,1,0,0,1<<31,0,0,0))
        roots=path/'source.u32';roots.write_bytes(struct.pack('<4I9f',4,0,1,2,0,0,0,1,0,0,0,1,0))
        bindings=[dict(binding=binding,buffer=buffer,start=0,size=size,raw_indexed_start=0,raw_indexed_size=0,
                       storage_bytes=size,size_source='base_zero_sentinel',query_error=0,error_before=0,valid=True)
                  for binding,buffer,size in ((2,11,32),(5,12,36),(6,13,60))]
        manifest=json.loads(Path(oracle['oracle_manifest_path']).read_text())
        for draw,frame in (('actual',21),('reference',22)):
            tf=path/(draw+'.f32');tf.write_bytes(struct.pack('<10f',-1,-1,0,1,-1,1,-1,0,1,-1))
            data['draws'][draw]=dict(complete=True,lines=1,vertices=2,primitives_written=1,tf_capture=True,
                identity=dict(identity,frame_serial=frame),program=31 if draw=='actual' else 32,vao=41,
                ssbo=bindings,clip_active=False,tf_path=str(tf),tf_bytes=40,tf_stride_bytes=20,
                uniform_bits={k:probe._float_bits(identity[v]) for k,v in
                              (('view_model_matrix','view_model'),('projection_matrix','projection'),('clip_plane','clip_plane'))})
            data['draws'][draw]['tf_reflection']=self.layout(data['draws'][draw]['program'])
        data['draws']['actual'].update(draw_edges_path=str(edges),roi_source_root_count=1,roi_source_record_bytes=52,roi_source_roots_path=str(roots))
        data['draws']['reference'].update(reference_binary_path=manifest['binary_path'],vertex_attrib0=dict(buffer=21,stride=12,size=3,offset=0))
        base=struct.pack('<4f',0,.5,.25,1)*32;after=bytearray(base);after[64:80]=struct.pack('<4f',1,1,1,1)
        depth=struct.pack('<4f',.5,0,0,0)*32
        for name in probe.STAGES:
            stage=data['stages'][name];stage.update(width=4,height=2,roi_gl=[0,0,4,2],private_full_extent=True,private_fixed_sample_locations=True,
                identity=dict(identity,frame_serial=21 if name.startswith('actual') else 22),sample_file_bytes=512,words_per_sample=4)
            for aspect,raw in (('color',after if name.endswith('after') else base),('depth',depth)):
                target=path/(name+'-'+aspect+'.u32');target.write_bytes(raw);stage[aspect+'_path']=str(target)
        return data,identity,oracle['oracle_manifest_path']

    def test_complete_sample_files_produce_observed_write_mask_without_acceptance(self):
        with tempfile.TemporaryDirectory() as folder:
            data,identity,manifest=self.dataset(folder)
            result=probe.validate_gpu_probe(data,identity,manifest,Path(folder)/'analysis')
            self.assertTrue(result['sample_base_color_equal']);self.assertTrue(result['sample_base_depth_equal'])
            self.assertEqual(result['actual_changed_samples'],1);self.assertEqual(result['pixels_with_different_color_write_masks'],0)
            self.assertFalse(result['correctness_qualified']);self.assertFalse(result['candidate_performance_evidence'])

    def test_per_sample_depth_difference_is_retained_even_when_resolved_could_match(self):
        with tempfile.TemporaryDirectory() as folder:
            data,identity,manifest=self.dataset(folder);target=Path(data['stages']['reference_base']['depth_path'])
            value=bytearray(target.read_bytes());struct.pack_into('<f',value,16,.25);target.write_bytes(value)
            result=probe.validate_gpu_probe(data,identity,manifest,Path(folder)/'analysis')
            self.assertTrue(result['complete']);self.assertFalse(result['sample_base_depth_equal'])
            self.assertFalse(result['reference_sample_depth_unchanged']);self.assertFalse(result['correctness_qualified'])

    def test_tf_file_truncation_and_stale_program_uniforms_are_rejected(self):
        with tempfile.TemporaryDirectory() as folder:
            data,identity,manifest=self.dataset(folder);Path(data['draws']['actual']['tf_path']).write_bytes(bytes(20))
            with self.assertRaises(ValueError):probe.validate_gpu_probe(data,identity,manifest,Path(folder)/'analysis')
        with tempfile.TemporaryDirectory() as folder:
            data,identity,manifest=self.dataset(folder);data['draws']['actual']['uniform_bits']['clip_plane'][0]^=1
            with self.assertRaises(ValueError):probe.validate_gpu_probe(data,identity,manifest,Path(folder)/'analysis')


if __name__=='__main__':unittest.main()
