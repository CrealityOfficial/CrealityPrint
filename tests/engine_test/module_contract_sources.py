"""Source closure used to audit wall/infill effective configuration reads.

This is a conservative static guard, not a C++ parser or proof of completeness.
The boundary contract also fingerprints actual geometry and resolved runtime
dependencies; every new indirect config reader needs a reviewed closure update.
"""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]


def clean_cpp(text):
    return re.sub(r'//[^\n]*|/\*.*?\*/', '', text, flags=re.S)


def object_method(text, name):
    match = re.search(r'\bPrintObject::'+re.escape(name)+r'\s*\(', text)
    if match is None:
        raise ValueError('Missing audited PrintObject method: '+name)
    begin = text.index('{', match.end())
    depth = 1
    cursor = begin + 1
    while depth:
        # Braces in literals are masked but line/character positions preserved.
        token = text[cursor]
        depth += (token == '{') - (token == '}')
        cursor += 1
    return text[begin:cursor]


def source_closure(module):
    src = ROOT/'src/libslic3r'
    read = lambda p: p.read_bytes().decode('utf-8', errors='replace')
    obj = clean_cpp(read(src/'PrintObject.cpp'))
    # String braces (progress messages etc.) must not alter method boundaries.
    masked = re.sub(r'"(?:\\.|[^"\\])*"', lambda m: '"'+' '*(len(m[0])-2)+'"', obj)
    methods = ['make_perimeters'] if module == 'wall' else [
        'prepare_infill', 'infill', 'ironing', 'rebuild_lockedzag_infill_after_skin_replan',
        'detect_surfaces_type', 'process_external_surfaces', 'discover_vertical_shells',
        'discover_horizontal_shells', 'clip_fill_surfaces', 'bridge_over_infill',
        'combine_infill', 'prepare_adaptive_infill_data',
        'prepare_lightning_infill_data']
    chunks = []
    for name in methods:
        method = object_method(masked, name)
        start = masked.index(method)
        chunks.append(('PrintObject.cpp::'+name, obj[start:start+len(method)]))
    shared = ['PrintRegion.cpp', 'Flow.cpp', 'Layer.cpp', 'TextureMapping.cpp']
    paths = [src/p for p in shared]
    region = clean_cpp(read(src/'LayerRegion.cpp'))
    chunks.append(('LayerRegion.cpp::wall' if module == 'wall' else 'LayerRegion.cpp',
                   region.split('void LayerRegion::process_external_surfaces', 1)[0] if module == 'wall' else region))
    config = clean_cpp(read(src/'PrintConfig.cpp'))
    chunks.append(('PrintConfig.cpp::nozzle_mapping', config.split('unsigned int get_physical_nozzle_index',1)[1].split('std::vector<int> resolve_effective_filament_map',1)[0]))
    if module == 'wall':
        paths += [src/'PerimeterGenerator.cpp', src/'PerimeterGenerator.hpp']
        paths += sorted((src/'Arachne').rglob('*.cpp'))
        paths += sorted((src/'Arachne').rglob('*.hpp'))
        paths += sorted((src/'Feature/FuzzySkin').glob('*.cpp'))
        paths += sorted((src/'Feature/FuzzySkin').glob('*.hpp'))
    elif module == 'infill':
        paths += sorted((src/'Fill').rglob('*.cpp'))
        paths += sorted((src/'Fill').rglob('*.hpp'))
        paths += [src/'VariableSection.cpp']
        no_tower = clean_cpp(read(src/'FDM/NoWipeTowerMaterialChange.cpp'))
        chunks.append(('NoWipeTowerMaterialChange.cpp::geometry_modes',
            no_tower.split('bool no_tower_flush_capability',1)[1].split('bool FlushReceiver::global_eligibility',1)[0] +
            no_tower.split('bool no_wipe_tower_no_purge_mode_enabled',1)[1].split('bool flush_into_skeleton_force_external_fill_flush',1)[0]))
        chunks.append(('PrintConfig.cpp::skeleton_density', config.split('float configured_skeleton_infill_density_percent',1)[1].split('double min_object_distance',1)[0]))
    else:
        raise ValueError(module)
    chunks += [(p.relative_to(src).as_posix(), clean_cpp(read(p))) for p in paths]
    return chunks


def config_keys(module):
    keys = set()
    for _, text in source_closure(module):
        # Config aliases include cfg, layerm_config, print_config, config(), etc.
        keys.update(re.findall(r'\b\w*(?:config|cfg)\w*(?:\s*\(\s*\))?\s*(?:\.|->)\s*(\w+)', text))
        keys.update(re.findall(r'\b(?:opt_\w+|option)(?:<[^>]+>)?\s*\(\s*"([a-z][a-z0-9_]*)"', text))
    return sorted(keys)


if __name__ == '__main__':
    import json
    print(json.dumps({module: config_keys(module) for module in ('wall','infill')}))
