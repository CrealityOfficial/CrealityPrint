"""Bounded current committed Page correctness diagnostic; no GUI/performance acceptance."""
from __future__ import annotations

import argparse
import math
from pathlib import Path
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import run_native_blocks as native
from run_native_component import (GuiPolicyError, diagnostic_qualification,
                                  read_process_metadata, verify_gui_policy)

SCHEMA = 'gpu_fill_current_page_diagnostic_v1'
SOURCE = 'current committed immutable working Page archive'
ENDPOINT = 'cpu_exact_selection'
TIMEOUT_MS = 180000
LARGE_TIMEOUT_MS = 900000
LARGE_PROJECT = Path('D:/tmp2/test-gpu-paint-3mf/test-840M-model-large-area-paint-new-save-8.3mf')
LARGE_PROJECT_SHA = '3393bf8896dce45551634a3e63a2d16e88e1a3ee05567a3856054145e3c2af5e'
REFERENCE_HASHES = {'members.jsonl':'c41141468347eaa4f019c528a83a77a607b602481d4d9f5787e8dc6bb094d37f',
                    'boundary.jsonl':'27ffe7424ff208ebb02cf9cc4caaf9a062d39ab439fb8666a919271d282b075c'}
COST_FIELDS = tuple(kind+'_'+suffix for kind in ('check','authority','memory','page','root','node','neighbor')
                    for suffix in ('calls','ns'))
EXPERIMENT_VARIANTS = (('baseline',8,1,False), ('cache32',32,1,False),
    ('cache48',48,1,False), ('batch48',48,256,False), ('profiled',48,256,True),
    ('new_stroke',48,256,False))
MEMO_VARIANTS = (('baseline',32,1,False), ('memo32',32,1,False),
    ('batch_memo32',32,256,False), ('profiled',32,256,True), ('new_stroke',32,256,False))
GRANULARITY_VARIANTS = (('baseline',4096,False), ('span64',64,False), ('page1',1,False),
    ('profiled',1,True), ('new_stroke',1,False))
GRANULARITY_COUNTERS = tuple('granular_'+key for key in ('canonical_requests', 'fallback_requests',
    'successful_fills', 'span_hits', 'span_misses', 'span_refills', 'span_evictions',
    'generated_pages', 'unique_generated_pages', 'unique_requested_pages', 'unique_spans',
    'unique_blocks', 'original_block_revisits', 'cache_peak_bytes', 'encoding_ns', 'lookup_ns',
    'failures', 'diagnostic_bytes', 'diagnostic_peak_bytes'))


def validate_large_metrics(data):
    require(isinstance(data,dict),'large metrics must be an object')
    for key,value in dict(schema='gpu_fill_current_page_large_cost_v1',endpoint=ENDPOINT,
        acceptance_complete=False,gui_tested=False,full_snapshot_prepared=False,
        original_annotation_retained=True,wire_roots_disjoint=True,material5_previously_unused=True,
        history_transactions=1,semantic_identity_changed=True,source_provenance=3,work_prefix_drained=True,
        canonical_nodes=99472248,facets=8461756,vertices=4244886,
        annotation_token=15439889346104766820).items():
        require(type(data.get(key)) is type(value) and data[key]==value,'large proof/scope differs: '+key)
    require(native.integer(data.get('wire_segments'),1) and
        native.integer(data.get('work_applied_segments'),1) and data['work_applied_segments']==data['wire_segments'] and
        type(data.get('work_update_serial')) is int and data['work_update_serial']==1,
        'large terminal requires complete nonempty WORK prefix')
    rows=data.get('queries')
    require(isinstance(rows,list) and [row.get('name') for row in rows]==['baseline','profiled','new_stroke'],
            'large queries missing/duplicated/out of order')
    complete=True
    for row in rows:
        require(type(row.get('complete')) is bool,'large query completion missing')
        complete=complete and row['complete']
        require(type(row.get('cpu_selection_ms')) in (int,float) and math.isfinite(row['cpu_selection_ms']) and
                row['cpu_selection_ms']>0,'large timing invalid')
        for key in ('host_peak_bytes','page_reads','registered_groups','member_count','boundary_count','cursor_cache_peak_bytes'):
            require(native.integer(row.get(key)),'large counter invalid: '+key)
        require(row.get('source_provenance')==3 and type(row['source_provenance']) is int and
            row['host_peak_bytes']<=128*1024*1024 and row['cursor_cache_peak_bytes']<=16*1024*1024,
            'large source/caps differ')
        expected_material=5 if row['name']=='new_stroke' else 4
        require(type(row.get('material')) is int and row['material']==expected_material and
                isinstance(row.get('seed'),list) and len(row['seed'])==4 and
                all(native.integer(word) for word in row['seed']),'large query seed/material invalid')
        if row['name']!='new_stroke':
            require(row['seed']==[1141818,0,0,0],'large fixed seed differs')
        if row['complete']:
            require(row['member_count']>0 and not row.get('error'),'complete large query has no members or retained an error')
        if not row['complete']:
            require(isinstance(row.get('error'),str) and row['error'],'incomplete query missing error')
            require(not row.get('members_path') and not row.get('boundary_path'),'partial query exported records')
        if row['name']=='profiled':
            require(isinstance(row.get('costs'),dict) and all(native.integer(row['costs'].get(key)) for key in COST_FIELDS),
                    'large optional costs missing/invalid')
            require(row['costs']['check_calls']>0 and row['costs']['memory_calls']>0 and
                    row['costs']['page_calls']==row['page_reads'],'large profile counters inconsistent')
    status='recorded_complete' if complete else 'recorded_incomplete'
    require(data.get('status')==status,'large status promotes incomplete selection')
    return dict(status=status,selection_complete=complete,correctness_qualified=False,
        performance_qualified=False,acceptance_complete=False,gui_tested=False,gpu_outline_tested=False)


def compare_large_records(data, freeze, output):
    from run_native_component import compare_records
    reference=dict(complete=True,members_path=freeze['large_reference']['members.jsonl'],
                   boundary_path=freeze['large_reference']['boundary.jsonl'])
    comparisons={}
    for row in data['queries'][:2]:
        if row['complete']:
            comparison=compare_records(row,reference,output)
            require(comparison['member_count']==137147 and comparison['normalized_boundary_count']==47870,
                    'large original oracle count differs')
            comparisons[row['name']]=comparison
    return comparisons


def large_observation(data, freeze, output):
    result=validate_large_metrics(data)
    result['record_comparisons']=compare_large_records(data,freeze,output)
    # New-stroke evidence is limited to a nonempty material5 component on affected roots.
    result['correctness_qualified']=result['selection_complete'] and len(result['record_comparisons'])==2
    result['correctness_scope']='original material4 complete members and normalized boundaries only; new material5 traversal proof is limited'
    baseline,profiled=data['queries'][:2]
    result['profile_probe_overhead_ratio']=(profiled['cpu_selection_ms']/baseline['cpu_selection_ms']
        if result['correctness_qualified'] else None)
    result['profile_probe_overhead_scope']='fresh source repeated query; includes wall-clock variability; requires both complete equal original-oracle outputs' 
    return result


def validate_experiment_metrics(data, *, memoized=False):
    require(isinstance(data,dict),'experiment metrics must be an object')
    schema='gpu_fill_current_page_memo_v1' if memoized else 'gpu_fill_current_page_experiments_v1'
    variants=MEMO_VARIANTS if memoized else EXPERIMENT_VARIANTS
    for key,value in dict(schema=schema,endpoint=ENDPOINT,
        acceptance_complete=False,gui_tested=False,full_snapshot_prepared=False,
        original_annotation_retained=True,wire_roots_disjoint=True,material5_previously_unused=True,
        history_transactions=1,semantic_identity_changed=True,source_provenance=3,work_prefix_drained=True,
        canonical_nodes=99472248,facets=8461756,vertices=4244886,
        annotation_token=15439889346104766820).items():
        require(type(data.get(key)) is type(value) and data[key]==value,'experiment proof/scope differs: '+key)
    require(native.integer(data.get('wire_segments'),1) and
        native.integer(data.get('work_applied_segments'),1) and data['work_applied_segments']==data['wire_segments'] and
        type(data.get('work_update_serial')) is int and data['work_update_serial']==1,
        'experiment terminal requires complete nonempty WORK prefix')
    rows=data.get('queries')
    require(isinstance(rows,list) and len(rows)==len(variants) and
        all(isinstance(row,dict) for row in rows) and
        [row.get('name') for row in rows]==[variant[0] for variant in variants],
        'experiment queries missing/duplicated/out of order')
    complete=True
    for row,(name,blocks,batch,profile) in zip(rows,variants):
        for key,value in dict(cache_blocks_requested=blocks,cache_blocks_selected=blocks,
                              validation_batch=batch,profile_enabled=profile).items():
            require(type(row.get(key)) is type(value) and row[key]==value,'experiment option differs: '+key+' '+name)
        require(type(row.get('complete')) is bool,'experiment query completion missing')
        complete=complete and row['complete']
        require(type(row.get('cpu_selection_ms')) in (int,float) and math.isfinite(row['cpu_selection_ms']) and
            row['cpu_selection_ms']>0,'experiment timing invalid')
        for key in ('host_peak_bytes','page_reads','registered_groups','member_count','boundary_count',
            'cursor_cache_peak_bytes','authority_checks','cursor_cache_hits','cursor_cache_misses',
            'cursor_cold_blocks','cursor_cold_read_bytes','cursor_encoded_blocks','cursor_materialized_pages',
            'cursor_cache_evictions','cursor_cache_allocated_blocks','cursor_cache_admission_fallbacks',
            'cursor_cache_failed_blocks','cursor_cache_memory_denied_blocks','cursor_cache_allocation_failed_blocks',
            'cursor_encode_us','cursor_cold_read_us'):
            require(native.integer(row.get(key)),'experiment counter invalid: '+key+' '+name)
        require(type(row.get('source_provenance')) is int and row['source_provenance']==3 and
            row['host_peak_bytes']<=128*1024*1024 and row['cursor_cache_peak_bytes']<=16*1024*1024 and
            row['cursor_cache_allocated_blocks']<=blocks,'experiment source/caps differ')
        if memoized:
            enabled=name!='baseline'
            require(row.get('children_memo_enabled') is enabled and
                type(row.get('children_memo_capacity')) is int and
                row['children_memo_capacity']==(131072 if enabled else 0),'memo configuration differs')
            for key in ('children_memo_bytes','children_memo_hits','children_memo_entries'):
                require(native.integer(row.get(key)),'memo counter invalid: '+key+' '+name)
            memo_bytes=row['children_memo_bytes']
            expected_bytes=2621472 if enabled else 0
            require(memo_bytes in ((expected_bytes,) if row['complete'] or not enabled else (0,expected_bytes)),
                'memo payload missing/partial/oversized')
            require(row['children_memo_entries']<=min(row['children_memo_capacity'],row['registered_groups']),
                'memo entries exceed capacity/registered groups')
            if not enabled or memo_bytes==0:
                require(row['children_memo_hits']==0 and row['children_memo_entries']==0,
                    'unallocated memo retained hit/entry counters')
            if enabled and row['complete']:
                require(row['children_memo_entries']>0 and (name=='new_stroke' or row['children_memo_hits']>0),
                    'complete memo experiment lacks reuse evidence')
            require(row['cursor_cache_peak_bytes']+memo_bytes<=16*1024*1024 and
                blocks*327712+memo_bytes<=16*1024*1024,'combined memo/cache content budget exceeded')
        require(type(row.get('material')) is int and row['material']==(5 if name=='new_stroke' else 4) and
            isinstance(row.get('seed'),list) and len(row['seed'])==4 and
            all(native.integer(word) for word in row['seed']),'experiment query seed/material invalid')
        if name!='new_stroke':
            require(row['seed']==[1141818,0,0,0],'experiment fixed seed differs')
        if row['complete']:
            require(row['member_count']>0 and not row.get('error'),'complete experiment has no members or retained an error')
            if name!='new_stroke':
                require(all(isinstance(row.get(key),str) and row[key] for key in ('members_path','boundary_path')),
                    'complete experiment missing original-oracle exports')
            else:
                require(isinstance(row.get('limited_new_stroke_evidence'),str) and row['limited_new_stroke_evidence'],
                    'new stroke limited traversal proof missing')
        else:
            require(isinstance(row.get('error'),str) and row['error'],'incomplete experiment missing error')
            require(not row.get('members_path') and not row.get('boundary_path'),'partial experiment exported records')
        if profile:
            require(isinstance(row.get('costs'),dict) and all(native.integer(row['costs'].get(key)) for key in COST_FIELDS),
                'experiment optional costs missing/invalid')
            require(row['costs']['page_calls']==row['page_reads'] and (not row['complete'] or
                row['costs']['check_calls']>0 and row['costs']['memory_calls']>0),
                'experiment profile counters inconsistent')
        else:
            require(row.get('costs') is None,'unprofiled experiment retained optional costs')
    status='recorded_complete' if complete else 'recorded_incomplete'
    require(data.get('status')==status,'experiment status promotes incomplete selection')
    return dict(status=status,selection_complete=complete,correctness_qualified=False,
        performance_qualified=False,acceptance_complete=False,gui_tested=False,gpu_outline_tested=False)


def validate_memo_metrics(data):
    return validate_experiment_metrics(data,memoized=True)


def experiment_observation(data, freeze, output, *, memoized=False):
    from run_native_component import compare_records
    result=validate_experiment_metrics(data,memoized=memoized)
    reference=dict(complete=True,members_path=freeze['large_reference']['members.jsonl'],
                   boundary_path=freeze['large_reference']['boundary.jsonl'])
    comparisons={}
    original_queries=4 if memoized else 5
    for row in data['queries'][:original_queries]:
        if row['complete']:
            comparison=compare_records(row,reference,output)
            require(comparison['member_count']==137147 and comparison['normalized_boundary_count']==47870,
                'experiment original oracle count differs')
            comparisons[row['name']]=comparison
    result['record_comparisons']=comparisons
    result['correctness_qualified']=result['selection_complete'] and len(comparisons)==original_queries
    if memoized:
        result['correctness_scope']='all four original material4 complete members and normalized boundaries; new material5 traversal proof is limited'
        baseline,memo32,batch_memo32,profiled=data['queries'][:4]
        ratios=(('memo32_vs_baseline_ratio',memo32,baseline), ('batch_memo32_vs_memo32_ratio',batch_memo32,memo32),
            ('profile_probe_overhead_ratio',profiled,batch_memo32))
        result['profile_probe_overhead_scope']='profiled versus unprofiled batch_memo32 fresh source; includes wall-clock variability; requires all queries complete and all four equal original-oracle outputs'
    else:
        result['correctness_scope']='all five original material4 complete members and normalized boundaries; new material5 traversal proof is limited'
        baseline,cache32,cache48,batch48,profiled=data['queries'][:5]
        ratios=(('cache32_vs_baseline_ratio',cache32,baseline), ('cache48_vs_baseline_ratio',cache48,baseline),
            ('batch48_vs_cache48_ratio',batch48,cache48), ('profile_probe_overhead_ratio',profiled,batch48))
        result['profile_probe_overhead_scope']='profiled versus unprofiled batch48 fresh source; includes wall-clock variability; requires all queries complete and all five equal original-oracle outputs'
    for key,numerator,denominator in ratios:
        result[key]=(numerator['cpu_selection_ms']/denominator['cpu_selection_ms']
            if result['correctness_qualified'] else None)
    return result


def memo_observation(data, freeze, output):
    return experiment_observation(data,freeze,output,memoized=True)


def _validate_granularity_metrics(data, schema, variants):
    require(isinstance(data,dict),'granularity metrics must be an object')
    for key,value in dict(schema=schema,endpoint=ENDPOINT,
        acceptance_complete=False,gui_tested=False,full_snapshot_prepared=False,
        original_annotation_retained=True,wire_roots_disjoint=True,material5_previously_unused=True,
        history_transactions=1,semantic_identity_changed=True,source_provenance=3,work_prefix_drained=True,
        canonical_nodes=99472248,facets=8461756,vertices=4244886,
        annotation_token=15439889346104766820).items():
        require(type(data.get(key)) is type(value) and data[key]==value,'granularity proof/scope differs: '+key)
    require(native.integer(data.get('wire_segments'),1) and
        native.integer(data.get('work_applied_segments'),1) and data['work_applied_segments']==data['wire_segments'] and
        type(data.get('work_update_serial')) is int and data['work_update_serial']==1,
        'granularity terminal requires complete nonempty WORK prefix')
    rows=data.get('queries')
    require(isinstance(rows,list) and len(rows)==len(variants) and all(isinstance(row,dict) for row in rows) and
        [row.get('name') for row in rows]==[variant[0] for variant in variants],
        'granularity queries missing/duplicated/out of order')
    complete=True
    for row,(name,width,profile) in zip(rows,variants):
        fallback_blocks=32 if width==4096 else 8
        for key,value in dict(cache_blocks_requested=32,cache_blocks_selected=32,validation_batch=256,
            profile_enabled=profile,encoding_pages=width,fallback_cache_blocks=fallback_blocks,
            children_memo_enabled=True,children_memo_capacity=131072,origin_index_prepared=False).items():
            require(type(row.get(key)) is type(value) and row[key]==value,
                'granularity option differs: '+key+' '+name)
        require(type(row.get('complete')) is bool and type(row.get('canonical_available')) is bool,
            'granularity completion/canonical availability missing')
        complete=complete and row['complete']
        require(type(row.get('cpu_selection_ms')) in (int,float) and math.isfinite(row['cpu_selection_ms']) and
            row['cpu_selection_ms']>0,'granularity timing invalid')
        for key in ('host_peak_bytes','page_reads','registered_groups','member_count','boundary_count',
            'cursor_cache_peak_bytes','authority_checks','cursor_cache_hits','cursor_cache_misses',
            'cursor_cold_blocks','cursor_cold_read_bytes','cursor_encoded_blocks','cursor_materialized_pages',
            'cursor_cache_evictions','cursor_cache_allocated_blocks','cursor_cache_admission_fallbacks',
            'cursor_cache_failed_blocks','cursor_cache_memory_denied_blocks','cursor_cache_allocation_failed_blocks',
            'cursor_encode_us','cursor_cold_read_us','children_memo_bytes','children_memo_hits',
            'children_memo_entries','source_content_peak_bytes','configured_source_content_bytes')+GRANULARITY_COUNTERS:
            require(native.integer(row.get(key)),'granularity counter invalid: '+key+' '+name)
        memo_bytes=row['children_memo_bytes']
        require(memo_bytes in ((2621472,) if row['complete'] else (0,2621472)),
            'granularity memo payload missing/partial/oversized')
        require(row['children_memo_entries']<=min(131072,row['registered_groups']) and
            (memo_bytes>0 or row['children_memo_hits']==0 and row['children_memo_entries']==0),
            'granularity memo entries/hits exceed admitted capacity')
        require(type(row.get('source_provenance')) is int and row['source_provenance']==3 and
            row['host_peak_bytes']<=128*1024*1024 and row['cursor_cache_allocated_blocks']<=fallback_blocks and
            memo_bytes+row['cursor_cache_peak_bytes']+row['granular_cache_peak_bytes']<=row['source_content_peak_bytes'] and
            row['source_content_peak_bytes']<=row['configured_source_content_bytes']<=16*1024*1024 and
            row['granular_diagnostic_bytes']<=row['granular_diagnostic_peak_bytes']<=row['host_peak_bytes'],
            'granularity source/Host/content budgets differ')
        require(type(row.get('material')) is int and row['material']==(5 if name=='new_stroke' else 4) and
            isinstance(row.get('seed'),list) and len(row['seed'])==4 and
            all(native.integer(word) for word in row['seed']),'granularity seed/material invalid')
        if name!='new_stroke':
            require(row['seed']==[1141818,0,0,0],'granularity fixed seed differs')
        if row['complete']:
            require(row['member_count']>0 and not row.get('error'),
                'complete granularity query has no members or retained an error')
            if name!='new_stroke':
                require(all(isinstance(row.get(key),str) and row[key] for key in ('members_path','boundary_path')),
                    'complete granularity query missing original-oracle exports')
                require(row['canonical_available'] and row['granular_canonical_requests']>0 and
                    row['granular_generated_pages']>0 and
                    row['granular_unique_requested_pages']<=row['granular_unique_generated_pages']<=row['granular_generated_pages'] and
                    row['granular_unique_blocks']<=row['granular_unique_spans']<=row['granular_successful_fills'] and
                    row['granular_span_refills']==row['granular_successful_fills']-row['granular_unique_spans'],
                    'complete granularity original lacks canonical activity/consistent uniqueness evidence')
                require(row['children_memo_entries']>0 and row['children_memo_hits']>0,
                    'complete granularity original lacks memo reuse evidence')
            else:
                require(isinstance(row.get('limited_new_stroke_evidence'),str) and row['limited_new_stroke_evidence'],
                    'granularity new stroke limited traversal proof missing')
        else:
            require(isinstance(row.get('error'),str) and row['error'],'incomplete granularity query missing error')
            require(not row.get('members_path') and not row.get('boundary_path'),
                'partial granularity query exported records')
        if profile:
            require(isinstance(row.get('costs'),dict) and all(native.integer(row['costs'].get(key)) for key in COST_FIELDS),
                'granularity optional costs missing/invalid')
            require(row['costs']['page_calls']==row['page_reads'] and (not row['complete'] or
                row['costs']['check_calls']>0 and row['costs']['memory_calls']>0),
                'granularity profile counters inconsistent')
        else:
            require(row.get('costs') is None,'unprofiled granularity query retained optional costs')
    status='recorded_complete' if complete else 'recorded_incomplete'
    require(data.get('status')==status,'granularity status promotes incomplete selection')
    return dict(status=status,selection_complete=complete,correctness_qualified=False,
        performance_qualified=False,acceptance_complete=False,gui_tested=False,gpu_outline_tested=False)


def validate_granularity_metrics(data):
    return _validate_granularity_metrics(data, 'gpu_fill_current_page_granularity_v1', GRANULARITY_VARIANTS)


def validate_first_request_metrics(data):
    result = _validate_granularity_metrics(data, 'gpu_fill_current_page_first_request_v1', (('page1',1,False),))
    require(type(data.get('prior_selection_queries')) is int and data['prior_selection_queries']==0 and
            data.get('query_execution_order')==['page1'] and
            type(data['queries'][0].get('selection_query_ordinal')) is int and
            data['queries'][0]['selection_query_ordinal']==0,
            'single-page request was not the sole first selection')
    return result


def first_request_observation(data, freeze, output):
    from run_native_component import compare_records
    result = validate_first_request_metrics(data)
    comparisons = {}
    if result['selection_complete']:
        reference = dict(complete=True, members_path=freeze['large_reference']['members.jsonl'],
                         boundary_path=freeze['large_reference']['boundary.jsonl'])
        comparison = compare_records(data['queries'][0], reference, output)
        require(comparison['member_count']==137147 and comparison['normalized_boundary_count']==47870,
                'first-request original oracle count differs')
        comparisons['page1'] = comparison
    result.update(record_comparisons=comparisons,
        correctness_qualified=result['selection_complete'] and len(comparisons)==1,
        correctness_scope='sole first material4 selection complete members and normalized boundaries',
        first_request_scope='fresh native process after model/Page/WORK preparation; no earlier selection; OS/CPU cache warmth uncontrolled')
    return result


def granularity_observation(data, freeze, output):
    from run_native_component import compare_records
    result=validate_granularity_metrics(data)
    reference=dict(complete=True,members_path=freeze['large_reference']['members.jsonl'],
                   boundary_path=freeze['large_reference']['boundary.jsonl'])
    comparisons={}
    for row in data['queries'][:4]:
        if row['complete']:
            comparison=compare_records(row,reference,output)
            require(comparison['member_count']==137147 and comparison['normalized_boundary_count']==47870,
                'granularity original oracle count differs')
            comparisons[row['name']]=comparison
    result['record_comparisons']=comparisons
    result['correctness_qualified']=result['selection_complete'] and len(comparisons)==4
    result['correctness_scope']='all four original material4 complete members and normalized boundaries; new material5 traversal proof is limited'
    result['encoding_granularity_scope']='4096 delegates production block encoder; 64/1 use public no-index formula including lookup costs; fresh source per query'
    result['profile_probe_overhead_scope']='profiled versus unprofiled page1 fresh source; includes wall-clock variability; requires all queries complete and all four equal original-oracle outputs'
    baseline,span64,page1,profiled=data['queries'][:4]
    for key,numerator,denominator in (('span64_vs_baseline_ratio',span64,baseline),
        ('page1_vs_baseline_ratio',page1,baseline),('profile_probe_overhead_ratio',profiled,page1)):
        result[key]=(numerator['cpu_selection_ms']/denominator['cpu_selection_ms']
            if result['correctness_qualified'] else None)
    return result

QUERY_CASES = frozenset(('brush', 'queued_capsule_drag', 'undo', 'redo', 'branch_replacement',
    'height_range', 'height_then_drag', 'height_then_drag_undo', 'height_then_drag_redo'))
INVARIANT_CASES = frozenset(('default_roots', 'undo_redo_aba', 'stale_during_traversal',
    'malformed_generation_kind', 'cancellation', 'host_admission', 'production_host_policy',
    'source_retained_on_failure'))
REQUIRED_ARTIFACTS = ('metrics.json', 'native.stdout.log', 'native.stderr.log', 'process-memory.jsonl')
require = native.require


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--coexist-with-pid', type=int)
    parser.add_argument('--large-cost', action='store_true', help='original post-stroke Page cost diagnostic')
    experiments = parser.add_mutually_exclusive_group()
    experiments.add_argument('--cache-check-experiments', action='store_true', help='explicit bounded cache/check variants; requires --large-cost')
    experiments.add_argument('--memoized-page-experiments', action='store_true', help='explicit bounded children-memo variants; requires --large-cost')
    experiments.add_argument('--encoding-granularity-experiments', action='store_true', help='explicit bounded encoding-span variants; requires --large-cost')
    experiments.add_argument('--single-page-first-request', action='store_true', help='sole first single-page selection in a fresh native process; requires --large-cost')
    args = parser.parse_args(argv)
    if args.cache_check_experiments and not args.large_cost:
        parser.error('--cache-check-experiments requires --large-cost')
    if args.memoized_page_experiments and not args.large_cost:
        parser.error('--memoized-page-experiments requires --large-cost')
    if args.encoding_granularity_experiments and not args.large_cost:
        parser.error('--encoding-granularity-experiments requires --large-cost')
    if args.single_page_first_request and not args.large_cost:
        parser.error('--single-page-first-request requires --large-cost')
    if args.coexist_with_pid is not None and not 0 < args.coexist_with_pid <= 0xffffffff:
        parser.error('--coexist-with-pid must be a positive explicit Windows PID')
    return args


def validate_metrics(data):
    require(isinstance(data, dict), 'native metrics must be an object')
    for key, expected in dict(schema='gpu_fill_current_page_v1', schema_version=1,
                              status='passed', source=SOURCE, endpoint=ENDPOINT).items():
        require(type(data.get(key)) is type(expected) and data[key] == expected, 'native '+key+' differs')
    for key in ('all_passed', 'branch_replacement_verified', 'cancellation_verified', 'cpu_sparse_traversal',
                'default_roots_verified', 'host_admission_verified', 'malformed_generation_kind_rejected',
                'source_retained_on_failure', 'stale_during_traversal_rejected', 'undo_redo_aba_rejected'):
        require(data.get(key) is True, 'native evidence missing/failed: '+key)
    for key in ('acceptance_complete', 'gui_tested', 'gpu_outline_ready', 'gpu_outline_tested',
                'cpu_full_leaf_graph_prepared', 'cpu_selector_prepared_in_candidate'):
        require(data.get(key) is False, 'native scope differs: '+key)
    cases = data.get('cases')
    require(isinstance(cases, list) and len(cases) == 17 and all(isinstance(row, dict) for row in cases),
            'native output must contain all17 cases')
    names = [row.get('name') for row in cases]
    require(all(isinstance(name, str) for name in names) and len(set(names)) == 17 and
            set(names) == QUERY_CASES | INVARIANT_CASES, 'native case names missing/duplicated/unknown')
    for row in cases:
        name = row['name']
        require(row.get('passed') is True and row.get('endpoint') == ENDPOINT, 'native case failed/different endpoint: '+name)
        if name not in QUERY_CASES:
            continue
        require(type(row.get('source_provenance')) is int and row['source_provenance'] == 3 and
                row.get('source') == SOURCE, 'query must use the current committed Page: '+name)
        require(row.get('oracle_complete_members_equal') is True and
                row.get('oracle_normalized_boundaries_equal') is True, 'complete independent oracles missing: '+name)
        timing = row.get('cpu_selection_ms')
        require(type(timing) in (int, float) and math.isfinite(timing) and timing > 0,
                'CPU exact-selection timing must be finite and positive: '+name)
        for key in ('archive_revision', 'commit_revision', 'member_count', 'boundary_count', 'page_reads',
                    'registered_groups', 'cursor_cache_blocks', 'cursor_cache_evictions', 'cursor_cache_hits',
                    'cursor_cache_misses', 'cursor_cache_peak_bytes', 'cursor_cold_blocks', 'cursor_cold_read_bytes',
                    'cursor_encoded_blocks', 'cursor_materialized_pages', 'host_peak_bytes'):
            require(native.integer(row.get(key)), 'query counter missing/invalid: '+key+' '+name)
        require(row['archive_revision'] > 0 and row['archive_revision'] == row['commit_revision'],
                'archive/commit identity differs: '+name)
        require(0 < row['cursor_cache_blocks'] <= 8 and row['cursor_cache_peak_bytes'] <= 16*1024*1024 and
                row['host_peak_bytes'] <= 128*1024*1024, 'source/Host policy budget exceeded: '+name)
    return dict(correctness_qualified=True, performance_qualified=False, acceptance_complete=False,
                gui_tested=False, gpu_outline_tested=False, query_cases=9, invariant_cases=8, endpoint=ENDPOINT,
                source=SOURCE)


def validate_safety(safety):
    require(isinstance(safety, dict) and native.integer(safety.get('samples'), 1) and
            safety.get('query_errors') == [] and safety.get('sampler_errors') == [] and
            'memory_guard_failure' in safety and safety['memory_guard_failure'] is None,
            'owned-process memory safety evidence incomplete/failed')


def closed_artifacts(output):
    paths = [output/name for name in REQUIRED_ARTIFACTS]
    profile = output/'paint.profile.log'
    if profile.exists(): paths.append(profile)
    paths.extend(sorted(output.glob('large-*.bin')))
    require(all(path.is_file() and not path.is_symlink() and path.resolve().parent == output.resolve()
                for path in paths), 'required native evidence missing/escaped')
    return {str(path): native.sha256(path) for path in paths}


def validate_closed_evidence(output, freeze):
    worker = native.read_json(output/'worker-report.json')
    require(isinstance(worker, dict) and worker.get('schema') == SCHEMA and
            worker.get('status') in (('recorded_complete','recorded_incomplete') if freeze.get('large_cost') else ('recorded_current_page_diagnostic',)) and
            (freeze.get('large_cost') or worker.get('correctness_qualified') is True) and worker.get('natural_native_exit') is True and
            type(worker.get('native_exit_code')) is int and worker['native_exit_code'] == 0 and
            native.integer(worker.get('native_pid'), 1) and worker.get('inputs_unchanged') is True and
            not any(worker.get(key) for key in ('error', 'input_error', 'sampling_error', 'coexistence_error')),
            'worker lacks complete natural exit/unchanged inputs')
    for key in ('performance_qualified', 'acceptance_complete', 'gui_tested', 'gpu_outline_tested'):
        require(worker.get(key) is False, 'worker scope differs: '+key)
    validate_safety(worker.get('process_safety'))
    hashes = worker.get('artifact_hashes')
    require(isinstance(hashes, dict) and hashes == closed_artifacts(output), 'closed native evidence changed/incomplete')
    metrics = native.read_json(output/'metrics.json')
    require(worker.get('native_metrics') == metrics, 'closed metrics differ from worker observation')
    if freeze.get('large_cost'):
        observe=(first_request_observation if freeze.get('single_page_first_request') else
                 granularity_observation if freeze.get('encoding_granularity_experiments') else
                 memo_observation if freeze.get('memoized_page_experiments') else
                 experiment_observation if freeze.get('cache_check_experiments') else large_observation)
        observation=observe(metrics,freeze,output)
        require(all(worker.get(key)==value for key,value in observation.items()),'closed large observation changed')
    else: validate_metrics(metrics)
    native.bookend(freeze)
    return worker


def owned_worker_command(freeze_path):
    return [sys.executable, str(Path(__file__).resolve()), '--worker', str(freeze_path)]


def run_worker(freeze_path):
    native.in_owned_job()
    freeze = native.read_json(freeze_path); output = Path(freeze['output'])
    coexistence = freeze.get('coexisting_gui')
    report = dict(schema=SCHEMA, status='failed_current_page_diagnostic', correctness_qualified=False,
                  started_utc=native.utc_now(), coexisting_gui_frozen=coexistence)
    report.update(diagnostic_qualification(coexistence is not None))
    process = sampler = None
    try:
        with native.gpu_exclusive():
            report['external_instance_before_native'] = verify_gui_policy(coexistence)
            native.bookend(freeze); native.remaining(freeze['deadline_monotonic_s'])
            from large_height_gate import ProcessSampler
            with (output/'native.stdout.log').open('xb') as stdout, (output/'native.stderr.log').open('xb') as stderr:
                process = subprocess.Popen(freeze['native_command'], cwd=native.ROOT,
                    env=native.runtime_environment(Path(freeze['build']), output/'paint.profile.log'),
                    stdout=stdout, stderr=stderr, creationflags=subprocess.CREATE_NO_WINDOW)
                report['native_pid'] = process.pid
                sampler = ProcessSampler(process, output/'process-memory.jsonl'); sampler.start()
                report['native_exit_code'] = process.wait(timeout=native.remaining(freeze['deadline_monotonic_s']))
                report['natural_native_exit'] = True
                report['process_safety'] = sampler.close(); sampler = None
            report['external_instance_after_native'] = verify_gui_policy(coexistence)
            require(report['native_exit_code'] == 0, 'native diagnostic failed')
            validate_safety(report['process_safety'])
            report['native_metrics'] = native.read_json(output/'metrics.json')
            if freeze.get('large_cost'):
                observe=(first_request_observation if freeze.get('single_page_first_request') else
                         granularity_observation if freeze.get('encoding_granularity_experiments') else
                         memo_observation if freeze.get('memoized_page_experiments') else
                         experiment_observation if freeze.get('cache_check_experiments') else large_observation)
                report.update(observe(report['native_metrics'],freeze,output))
            else:
                report.update(validate_metrics(report['native_metrics']))
                report['status'] = 'recorded_current_page_diagnostic'
            native.remaining(freeze['deadline_monotonic_s'])
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.TimeoutExpired) as error:
        report.update(status='failed_current_page_diagnostic', correctness_qualified=False, error=str(error))
        if isinstance(error, GuiPolicyError): report['gui_policy_failure'] = error.observation
    finally:
        if process is not None and process.poll() is None:
            process.terminate()
            try: process.wait(timeout=5)
            except subprocess.TimeoutExpired: process.kill(); process.wait(timeout=5)
            report['natural_native_exit'] = False
        if sampler is not None:
            try: report['process_safety'] = sampler.close()
            except (OSError, RuntimeError) as error:
                report.update(status='failed_current_page_diagnostic', correctness_qualified=False, sampling_error=str(error))
        try:
            report['external_instance_final'] = verify_gui_policy(coexistence)
            native.bookend(freeze); report['inputs_unchanged'] = True
            report['artifact_hashes'] = closed_artifacts(output)
        except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.TimeoutExpired) as error:
            report.update(status='failed_current_page_diagnostic', correctness_qualified=False, final_evidence_error=str(error))
        report.update(diagnostic_qualification(coexistence is not None))
        report['finished_utc'] = native.utc_now()
        native.write_json(output/'worker-report.json', report)
    return 0 if report['correctness_qualified'] or report['status']=='recorded_incomplete' else 1


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) == 2 and argv[0] == '--worker': return run_worker(Path(argv[1]).resolve())
    args = parse_args(argv)
    build, output = args.build_dir.resolve(), args.output.resolve()
    require(output.is_relative_to(native.ROOT/'out') and output != native.ROOT/'out' and not output.exists(),
            'output must be a fresh directory within workspace out')
    executable = build/'tests/gpu_surface_paint/Release/gpu_paint_working_page_cache_gl_tests.exe'
    require(executable.is_file(), 'build gpu_paint_working_page_cache_gl_tests first')
    output.mkdir(parents=True)
    report = dict(schema=SCHEMA, status='failed_current_page_diagnostic', correctness_qualified=False,
                  started_utc=native.utc_now(), coexisting_gui_requested_pid=args.coexist_with_pid)
    report.update(diagnostic_qualification(args.coexist_with_pid is not None))
    freeze = None
    timeout_ms=LARGE_TIMEOUT_MS if args.large_cost else TIMEOUT_MS
    try:
        coexistence = read_process_metadata(args.coexist_with_pid) if args.coexist_with_pid is not None else None
        report['coexisting_gui_frozen'] = coexistence
        report['external_instance_before_staging'] = verify_gui_policy(coexistence)
        resources = output/'shader-resources'
        resource_bindings = native.stage_resources(native.ROOT/'resources', resources)
        command = [str(executable), str(resources/'shaders/140'), '--cpu-sparse-page-only',
                   '--metrics', str(output/'metrics.json')]
        large_reference={}
        large_bindings={}
        if args.large_cost:
            import shutil
            require(LARGE_PROJECT.is_file() and LARGE_PROJECT.stat().st_size==163589588 and
                native.sha256(LARGE_PROJECT)==LARGE_PROJECT_SHA,'original large project missing/changed')
            large_bindings[str(LARGE_PROJECT.resolve())]=LARGE_PROJECT_SHA
            reference_directory=output/'reference';reference_directory.mkdir()
            for name,digest in REFERENCE_HASHES.items():
                original=native.ROOT/'out/cpu-sparse-original-final-02/reference'/name
                require(original.is_file() and native.sha256(original)==digest,'frozen expected data changed: '+name)
                copied=reference_directory/name;shutil.copyfile(original,copied)
                require(native.sha256(copied)==digest,'expected data copy changed')
                large_reference[name]=str(copied.resolve())
                large_bindings[str(original.resolve())]=digest
                large_bindings[str(copied.resolve())]=digest
            config_path=output/'large-config.json'
            native.write_json(config_path,dict(project=str(LARGE_PROJECT),output=str(output),
                reference_members=large_reference['members.jsonl'],cache_check_experiments=args.cache_check_experiments,
                memoized_page_experiments=args.memoized_page_experiments,
                encoding_granularity_experiments=args.encoding_granularity_experiments,
                single_page_first_request=args.single_page_first_request))
            large_bindings[str(config_path)]=native.sha256(config_path)
            command=[str(executable),str(resources/'shaders/140'),'--current-page-large-cost',str(config_path)]
        sources = native.source_manifest(native.ROOT)
        paths = [executable]
        for directory in [build/'src/Release', executable.parent]+[Path(p)/'bin' for p in native._prefixes(build)]:
            if directory.is_dir(): paths.extend(directory.glob('*.dll'))
        bindings = {str(native.ROOT/name): digest for name, digest in sources.items()}
        bindings.update({str(path.resolve()): native.sha256(path) for path in paths})
        bindings.update(resource_bindings)
        bindings.update(large_bindings)
        if coexistence is not None: bindings[coexistence['executable']] = coexistence['executable_sha256']
        freeze_path, job_path = output/'execution-freeze.json', output/'owned-job.json'
        worker_command = owned_worker_command(freeze_path)
        job = dict(schema='obs27_owned_gui_job_v1', command=worker_command, cwd=str(native.ROOT),
            timeout_ms=timeout_ms, sample_ms=50, stdout=str(output/'owned.stdout.log'),
            stderr=str(output/'owned.stderr.log'), result=str(output/'owned-job-result.json'))
        native.write_json(job_path, job); bindings[str(job_path)] = native.sha256(job_path)
        freeze = dict(schema=SCHEMA, build=str(build), output=str(output), source_files=sources, bindings=bindings,
            source_manifest_sha256=native.manifest_digest(sources), native_command=command,
            deadline_monotonic_s=time.monotonic()+timeout_ms/1000, coexisting_gui=coexistence,
            large_cost=args.large_cost,cache_check_experiments=args.cache_check_experiments,
            memoized_page_experiments=args.memoized_page_experiments,
            encoding_granularity_experiments=args.encoding_granularity_experiments,
            single_page_first_request=args.single_page_first_request,large_reference=large_reference)
        native.write_json(freeze_path, freeze)
        frozen_sha = native.sha256(freeze_path)
        report.update(native_command=command, source_manifest_sha256=freeze['source_manifest_sha256'],
                      executable_sha256=native.sha256(executable), execution_freeze_sha256=frozen_sha)
        env = native.runtime_environment(build, output/'launcher.profile.log'); env['PYTHONUTF8'] = '1'
        report['execution'] = native.run_logged(native.powershell_script(native.VERIFY/'run_owned_gui.ps1',
            ['-ManifestPath', job_path]), native.ROOT, env, output, 'owned-launcher',
            timeout=native.remaining(freeze['deadline_monotonic_s'])+10)
        actual = native.read_json(job['result']); report['owned_job'] = actual
        require(report['execution']['exit_code'] == 0 and report['execution']['timed_out'] is False and
            actual.get('schema') == 'obs27_owned_gui_job_result_v1' and type(actual.get('exit_code')) is int and
            actual['exit_code'] == 0 and actual.get('cwd') == str(native.ROOT) and actual.get('command') == worker_command and
            actual.get('timed_out') is False and type(actual.get('timeout_ms')) is int and actual['timeout_ms'] == timeout_ms and
            native.integer(actual.get('memory_samples'), 1) and actual.get('ownership') ==
            'existing NativeRunner suspended child assigned to KILL_ON_JOB_CLOSE Job before resume', 'owned Job evidence differs/failed')
        worker = validate_closed_evidence(output, freeze)
        require(native.sha256(freeze_path) == frozen_sha, 'execution identity changed during diagnostic')
        report.update(worker)
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.TimeoutExpired) as error:
        report.update(status='failed_current_page_diagnostic', correctness_qualified=False, error=str(error))
        if isinstance(error, GuiPolicyError): report['gui_policy_failure'] = error.observation
    finally:
        worker_path = output/'worker-report.json'
        if worker_path.is_file():
            try: report['worker_evidence'] = native.read_json(worker_path)
            except (OSError, ValueError) as error:
                report.update(status='failed_current_page_diagnostic', correctness_qualified=False,
                              evidence_error=str(error))
        if freeze is not None:
            try: native.bookend(freeze); report['inputs_unchanged'] = True
            except (OSError, RuntimeError) as error:
                report.update(status='failed_current_page_diagnostic', correctness_qualified=False,
                              inputs_unchanged=False, input_error=str(error))
        report.update(diagnostic_qualification(args.coexist_with_pid is not None))
        report['finished_utc'] = native.utc_now()
        report['artifact_hashes'] = {str(path): native.sha256(path) for path in output.iterdir() if path.is_file()}
        native.write_json(output/'report.json', report)
    print(report['status']+' '+str(output/'report.json'))
    return 0 if report['correctness_qualified'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
