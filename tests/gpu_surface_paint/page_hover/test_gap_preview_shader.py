"""Offline production-source contracts, not GPU raster or GUI acceptance.

The compute adapter extracts the real shader lookup for the hardware runner;
there is deliberately no Python reimplementation of its decision algorithm.
"""
from pathlib import Path
import re
import unittest

import production_shader

ROOT = Path(__file__).resolve().parents[3]
RENDERER = ROOT/'src/slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.cpp'
RESOURCE = RENDERER.with_suffix('.hpp')


def gap_lookup_source():
    source = production_shader.SOURCE.read_text(encoding='utf-8')
    constants = '\n'.join(re.findall(r'^const (?:uint|int) HIERARCHY_.*?;', source, re.M))
    declarations = '\n'.join(re.findall(r'^uniform (?:int|usamplerBuffer) gpu_gap_preview_[^;]*;', source, re.M))
    if 'gpu_gap_preview_count' not in declarations or 'gpu_gap_preview_buffer' not in declarations:
        raise ValueError('production Gap texture ABI absent')
    return constants+'\n'+declarations+'\n'+''.join(production_shader.function(source, name) for name in (
        'quantize_persistent_hierarchy_barycentric', 'persistent_hierarchy_child', 'subdivision_child', 'trail_subdivision', 'gap_preview_state'))


class GapPreviewShaderContract(unittest.TestCase):
    def test_adapter_executes_current_production_functions_without_copies(self):
        generated = gap_lookup_source()
        source = production_shader.SOURCE.read_text(encoding='utf-8')
        for name in ('quantize_persistent_hierarchy_barycentric', 'persistent_hierarchy_child', 'subdivision_child', 'trail_subdivision', 'gap_preview_state'):
            self.assertIn(production_shader.function(source, name), generated)

    def test_gap_uses_the_same_integer_child_step_as_both_page_lookups(self):
        source = production_shader.SOURCE.read_text(encoding='utf-8')
        for name in ('lookup_compact_display_leaf', 'lookup_persistent_hierarchy_leaf', 'gap_preview_state'):
            self.assertIn('subdivision_child(split,', production_shader.function(source, name))
        gap = production_shader.function(source, 'gap_preview_state')
        self.assertIn('quantize_persistent_hierarchy_barycentric(bary, local)', gap)
        self.assertIn('trail.w > 16u', gap)
        self.assertIn('depth < trail.w', gap)
        self.assertIn('row.x < uint(facet_idx)', gap)
        self.assertIn('if (child != expected)', gap)
        self.assertNotIn('uint64', gap)  # GLSL 1.40 stays supported.

    def test_color_override_precedes_lighting_and_does_not_override_faults(self):
        source = production_shader.SOURCE.read_text(encoding='utf-8')
        main = production_shader.function(source, 'main')
        call = main.index('gap_preview_state(source_facet_index, hierarchy_center_bary)')
        self.assertLess(call, main.index('vec3 derivative_normal'))
        self.assertIn('!persistent_hierarchy_fault_probe_only', main[:call].split('int gap_state')[-1])
        self.assertIn('!persistent_hierarchy_inherited_overlay_enabled', main[:call].split('int gap_state')[-1])
        self.assertIn('alpha = 0.85;', main[call:main.index('vec3 derivative_normal')])

    def test_resource_borrows_the_exact_rgba32ui_table_and_never_deletes_it(self):
        header, source = RESOURCE.read_text(encoding='utf-8'), RENDERER.read_text(encoding='utf-8')
        for name in ('gap_preview_texture', 'gap_preview_buffer', 'gap_preview_count', 'gap_preview_active', 'gap_preview_generation'):
            self.assertTrue(name in header, name)
        self.assertTrue('class GapPaintPreviewBinding' in source)
        self.assertTrue('kGapPreviewTextureUnit = 22' in source)
        self.assertNotRegex(source, r'glDelete(?:Buffers|Textures)\([^;]*gap_preview_')

    def test_final_image_and_compact_shortcuts_are_not_gap_authority(self):
        source = RENDERER.read_text(encoding='utf-8')
        self.assertTrue('if (src.gap_preview_active) return false;' in source)
        for gate in ('canonical_baseline_cache', 'stable_frame_cache_context',
                     'transient_body_cache_context', 'height_composite_cache_context'):
            expression = re.search(r'const bool '+gate+r'\s*=([^;]+);', source).group(1)
            self.assertIn('!src.gap_preview_active', expression, gate)
        expression = re.search(r'GLShaderProgram\* indexed_body_shader\s*=([^;]+);', source).group(1)
        self.assertIn('!src.gap_preview_active', expression)

    def test_preview_is_a_single_color_pass_and_never_a_committed_observation(self):
        source = RENDERER.read_text(encoding='utf-8')
        depth = re.search(r'const bool rebuild_source_surface_depth\s*=([^;]+);', source).group(1)
        body = re.search(r'const bool draw_sparse_default_model_body\s*=([^;]+);', source).group(1)
        self.assertIn('gap_preview_single_pass', depth)
        self.assertIn('!gap_preview_single_pass', body)
        # Page fallback certificates describe committed pixels, not Gap colors.
        observation = source[source.index('if (observation && observation->operation==GpuPaintRenderOperation::Unavailable'):]
        observation = observation[:observation.index('{')]
        self.assertIn('!src.gap_preview_active', observation)

    def test_draw_acknowledgement_requires_full_real_passes(self):
        source = RENDERER.read_text(encoding='utf-8')
        condition = re.search(r'const bool complete_gap_draw\s*=([^;]+);', source).group(1)
        for proof in ('archive_draw_okay', 'captured_archive_complete',
                      '!src.last_render_provisional', '!src.hierarchy_lookup_fault_latched',
                      'archive_base_visible_calls == 1u', 'gap_error == GL_NO_ERROR'):
            self.assertIn(proof, condition)
        complete = source[source.index('if (complete_gap_draw) {'):]
        complete = complete[:complete.index('} else {')]
        self.assertIn('++src.gap_preview_draws', complete)
        self.assertIn('src.gap_preview_last_drawn_generation = src.gap_preview_generation', complete)
        self.assertIn('src.gap_preview_rejected = false', complete)

    def test_initial_store_projection_uses_receipt_proof_and_establishes_depth(self):
        source = RENDERER.read_text(encoding='utf-8')
        # StoreProjection's GL view is in the Store identity domain; the Page
        # semantic hash is not a substitute for its physical allocation proof.
        self.assertGreaterEqual(source.count('exact_store_archive_base_matches('), 3)
        proof = re.search(r'const bool gap_store_archive\s*=([^;]+);', source).group(1)
        for required in ('gap_draw_owner == drawn_page_owner', 'exact_store_archive_base_matches',
                         'gap_store_page.valid()', 'gap_current_page.valid()',
                         'gap_store_page.receipt == gap_current_page.receipt',
                         'gap_store_page.archive == gap_current_page.archive',
                         'gap_store_page.revision == gap_current_page.revision',
                         'gap_store_page.semantic_identity == gap_current_page.semantic_identity'):
            self.assertIn(required, proof)
        self.assertNotIn('semantic_identity.visible_hash ==', proof)
        admission = re.search(r'const bool gap_preview_canonical\s*=([^;]+);', source).group(1)
        self.assertIn('complete_committed_archive || gap_store_archive', admission)
        depth = re.search(r'bool source_surface_depth\s*=([^;]+);', source).group(1)
        self.assertIn('gap_preview_single_pass', depth)


if __name__ == '__main__':
    unittest.main()
