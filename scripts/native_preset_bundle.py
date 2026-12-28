"""Read self-contained native preset bundles without legacy parameter conversion."""
from dataclasses import dataclass
import hashlib
import json
import math
from pathlib import Path, PurePosixPath

GROUPS = {
    "machine_list": "machine", "machine_model_list": "machine_model",
    "process_list": "process", "filament_list": "filament",
}
CAPABILITIES = {"native-preset-bundle-v2", "transactional-model-profile-install"}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def safe_relative_path(value):
    require(isinstance(value, str) and value, "Empty or non-string package path")
    require(not any(ord(c) < 32 or c in '\\:<>"|?*' for c in value), f"Unsafe path: {value}")
    parts = value.split('/')
    for part in parts:
        require(part and part not in ('.', '..') and not part.endswith((' ', '.')), f"Unsafe path: {value}")
        base = part.split('.')[0].upper()
        require(base not in {'CON', 'PRN', 'AUX', 'NUL'} and
                not (len(base) == 4 and base[:3] in {'COM', 'LPT'} and base[3] in '123456789'),
                f"Reserved Windows path: {value}")
    return PurePosixPath(value)


def profile_path(value, kind):
    path = safe_relative_path(value)
    category = 'machine' if kind == 'machine_model' else kind
    require(len(path.parts) == 2 and path.parts[0] == category and path.suffix == '.json',
            f"Invalid {kind} profile path: {value}")
    return path


def unique_keys(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, f"Duplicate JSON key: {key}")
        result[key] = value
    return result


def read_json(raw):
    return json.loads(raw, object_pairs_hook=unique_keys)


def printer_model(printer):
    name = printer['name'].strip()
    return name if 'Creality' in name or 'SPARKX' in name else 'Creality ' + name


@dataclass
class NativeBundle:
    manifest: dict
    files: dict

    def index_entries(self, group):
        # Put templates first for consumers which load the index sequentially.
        return [{key: entry[key] for key in ('name', 'sub_path')}
                for entry in sorted(self.manifest[group], key=lambda e: e['role'] == 'preset')]

    def install(self, vendor_dir, source_url):
        root = Path(vendor_dir)
        for relative, raw in self.files.items():
            target = root / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(raw)
        receipt = dict(self.manifest, source_zip_url=source_url)
        target = root / '.packages' / (self.manifest['printer_int_name'] + '.json')
        target.parent.mkdir(exist_ok=True)
        target.write_text(json.dumps(receipt, ensure_ascii=False, indent=4) + '\n', encoding='utf-8')

    def version_entries(self, show_version):
        return [{'name': self.manifest['printer_model'], 'nozzleDiameter': [diameter],
                 'showVersion': show_version, 'package_version': self.manifest['package_version']}
                for diameter in self.manifest['supported_nozzle_diameters']]


def load_bundle(package_dir, printer):
    """Return None for legacy packages. A malformed native manifest must fail."""
    root = Path(package_dir)
    path = root / 'manifest.json'
    if not path.exists():
        return None
    manifest = read_json(path.read_bytes())
    require(manifest['format'] == 'creality-native-preset-bundle' and manifest['format_version'] == 2,
            'Unsupported native preset bundle format')
    model, printer_id = printer_model(printer), printer['printerIntName']
    require(len(safe_relative_path(printer_id).parts) == 1, 'Invalid printerIntName')
    require(manifest['vendor'] == 'Creality' and manifest['printer_int_name'] == printer_id and
            manifest['printer_model'] == model and manifest['package_id'] == 'Creality/' + printer_id,
            'Native package identity does not match its catalogue entry')
    require(isinstance(manifest['package_version'], str) and manifest['package_version'].isascii() and
            manifest['package_version'].isdigit(), 'Invalid native package version')
    for section in ('client_requirements', 'compatibility'):
        required = manifest[section]['required_capabilities']
        require(isinstance(required, list) and all(isinstance(c, str) for c in required) and
                set(required) <= CAPABILITIES, 'Unsupported native client capability')
    for key in ('external_preset_templates', 'client_graphical_assets'):
        require(manifest['dependencies'][key] == [], 'Only self-contained native bundles are supported')
    require(manifest['client_requirements']['builtin_resources'] == [], 'Pinned builtin resources are unsupported')
    require(manifest['installation']['ownership_scope'] == manifest['package_id'] and
            manifest['installation']['target_vendor_directory'] == 'system/Creality', 'Unexpected installation target')

    files, profiles = {}, {}
    archive_paths, target_paths = set(), set()
    for group, kind in GROUPS.items():
        require(isinstance(manifest[group], list), f'Invalid list: {group}')
        for entry in manifest[group]:
            target = profile_path(entry['sub_path'], kind).as_posix()
            source = safe_relative_path(entry['archive_path']).as_posix()
            require(target.casefold() not in target_paths and source.casefold() not in archive_paths,
                    f'Duplicate native package path: {target}')
            target_paths.add(target.casefold())
            archive_paths.add(source.casefold())
            source_path = root / source
            require(source_path.resolve().is_relative_to(root.resolve()), f'Package path escapes root: {source}')
            raw = source_path.read_bytes()
            require(hashlib.sha256(raw).hexdigest() == entry['sha256'], f'Checksum mismatch: {source}')
            data = read_json(raw)
            require(data['name'] == entry['name'] and data['type'] == kind, f'Profile identity mismatch: {source}')
            identity = kind, data['name']
            require(identity not in profiles, f'Duplicate profile: {identity}')
            if kind == 'machine_model':
                require(entry['role'] == 'machine_model' and data['name'] == model, 'Unexpected machine model')
                require(all(isinstance(v, str) for v in data.values()), 'Invalid model metadata')
            else:
                require(entry['role'] in ('template', 'preset') and data['from'] == 'system' and
                        data['instantiation'] == ('false' if entry['role'] == 'template' else 'true'),
                        f'Invalid preset metadata: {source}')
                # The generator preserves native values byte-for-byte. The engine
                # remains the authority for per-key types/enums; do not invent a
                # second schema or reshape vectors using legacy conversion rules.
                require(all(isinstance(v, str) or (isinstance(v, list) and
                            all(isinstance(item, str) for item in v)) for v in data.values()),
                        f'Native parameters must be strings or string arrays: {source}')
            profiles[identity] = data
            files[target] = raw
    require(len(manifest['machine_model_list']) == 1, 'Expected exactly one machine model')
    resolved, visiting = {}, set()

    def resolve(identity):
        require(identity in profiles, f'Missing inherited/default preset: {identity}')
        require(identity not in visiting, f'Inheritance cycle: {identity}')
        if identity in resolved:
            return resolved[identity]
        visiting.add(identity)
        data = profiles[identity]
        parent = data.get('inherits')
        result = dict(resolve((identity[0], parent))) if parent else {}
        result.update(data)
        visiting.remove(identity)
        resolved[identity] = result
        return result

    for identity in profiles:
        resolve(identity)
    supported = manifest['supported_nozzle_diameters']
    require(isinstance(supported, list) and supported and all(isinstance(d, str) for d in supported) and
            len(set(supported)) == len(supported), 'Invalid supported nozzle diameters')
    diameters, setting_ids = set(), set()
    for (kind, name), data in resolved.items():
        if data.get('instantiation') != 'true':
            continue
        require(data['setting_id'] and data['setting_id'] not in setting_ids, 'Duplicate or empty setting_id')
        setting_ids.add(data['setting_id'])
        if kind == 'machine':
            diameter = data['printer_variant']
            require(data['printer_model'] == model and diameter in supported and diameter not in diameters,
                    'Unexpected machine/nozzle preset')
            require(isinstance(data['nozzle_diameter'], list) and data['nozzle_diameter'] and
                    all(d == diameter for d in data['nozzle_diameter']), 'Invalid physical nozzle layout')
            diameters.add(diameter)
            require(isinstance(data['default_filament_profile'], list) and data['default_filament_profile'],
                    'Missing default filament')
            defaults = [('process', data['default_print_profile'])] + [
                ('filament', n) for n in data['default_filament_profile']]
            for ref in defaults:
                preset = resolve(ref)
                require(preset['instantiation'] == 'true' and name in preset['compatible_printers'],
                        f'Incompatible default: {ref}')
        else:
            require(isinstance(data['compatible_printers'], list) and data['compatible_printers'],
                    f'Missing compatible printers: {name}')
            for machine_name in data['compatible_printers']:
                machine = resolve(('machine', machine_name))
                require(machine['printer_model'] == model and machine['instantiation'] == 'true',
                        f'Foreign compatible printer: {machine_name}')
            if kind == 'process':
                height = float(data['layer_height'])
                require(math.isfinite(height) and height > 0, f'Invalid layer height: {name}')
    require(diameters == set(supported), 'Incomplete nozzle preset set')
    require(resolve(('machine', manifest['multi_diameter_base_printer']))['instantiation'] == 'true',
            'Invalid multi-diameter base printer')
    return NativeBundle(manifest, files)


def select_native_bundles(printers, package_path):
    """Choose one complete archive per model, including single-nozzle catalogues."""
    chosen = {}
    for printer in printers:
        bundle = load_bundle(package_path(printer), printer)
        if bundle is None:
            continue
        model = bundle.manifest['printer_model']
        current = chosen.get(model)
        if current is None or int(bundle.manifest['package_version']) > int(current[1].manifest['package_version']):
            chosen[model] = printer, bundle
        elif bundle.manifest['package_version'] == current[1].manifest['package_version']:
            require(bundle.files == current[1].files, f'Conflicting archives for native package version: {model}')
    return chosen
