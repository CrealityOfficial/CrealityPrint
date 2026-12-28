"""Build test shader adapters from the current production GLSL, never a copy.

Extraction is deliberately strict: a production signature/layout change must
fail generation rather than silently test a stale alternate implementation.
"""
from pathlib import Path
import re

SOURCE = Path(__file__).resolve().parents[3] / 'resources/shaders/140/surface_paint/gpu_paint_gouraud.fs'


def function(source, name):
    match = re.search(r'^(?:bool|uint|int|void|[ui]?vec[234])\s+' + re.escape(name) + r'\s*\(', source, re.M)
    if not match:
        raise ValueError('production GLSL function absent: ' + name)
    start = source.index('{', match.start())
    depth = 1
    end = start + 1
    while depth and end < len(source):
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    if depth:
        raise ValueError('unbalanced production function: ' + name)
    return source[match.start():end] + '\n'


def lookup_source():
    source = SOURCE.read_text(encoding='utf-8')
    constants = '\n'.join(re.findall(r'^const (?:uint|int) HIERARCHY_.*?;', source, re.M))
    declarations = '\n'.join(re.findall(
        r'^uniform (?:bool|int|usamplerBuffer) (?:persistent_hierarchy_|gpu_paint_compact_)[^;]*;', source, re.M))
    # Production sparse draw varyings are not meaningful for a random-access query.
    # Its root lookup explicitly takes the directory path with these flags false.
    prelude = '''
const bool gpu_paint_cow_sparse_draw = false;
const bool gpu_paint_cow_parent_sparse_draw = false;
const int cow_override_index = -1;
uniform uint gpu_paint_compact_root_token;
uvec2 query_path = uvec2(0u);
uint query_fault = 0u;
void record_persistent_lookup_fault(uint reason, int facet, vec3 bary,
    uvec4 root_record, uint depth, uvec2 path, uint slot, uint generation, uvec2 slot_record)
{ query_fault = reason; }
'''
    names = ['quantize_persistent_hierarchy_barycentric', 'persistent_hierarchy_child', 'subdivision_child', 'compact_group_word', 'persistent_hierarchy_root_record',
             'persistent_hierarchy_cow_page_offset', 'persistent_hierarchy_cow_parent_page_offset',
             'persistent_hierarchy_parent_payload_word', 'persistent_hierarchy_slot_generation_state',
             'persistent_hierarchy_child_record', 'lookup_compact_display_leaf',
             'lookup_persistent_hierarchy_leaf']
    result = constants + '\n' + declarations + '\n' + prelude
    for name in names:
        result += function(source, name)
    # Add only path observation to the exact production body. The unmodified
    # function remains present for direct equivalence checks.
    traced = function(source, 'lookup_persistent_hierarchy_leaf').replace(
        'lookup_persistent_hierarchy_leaf(', 'query_lookup_leaf(', 1)
    anchor = 'else path.y |= child << ((depth - 16u) * 2u);'
    if traced.count(anchor) != 1:
        raise ValueError('production path encoding changed')
    traced = traced.replace(anchor, anchor + '\n        query_path = path;')
    return result + traced


if __name__ == '__main__':
    import argparse
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.write_text(lookup_source(), encoding='utf-8')
