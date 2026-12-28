import contextlib
import copy
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest.mock import MagicMock, patch
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
import generate_creality_presets as generate
import native_preset_bundle as native
import ParamPackUtil as download
from PIL import Image


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2), encoding='utf-8')


def native_fixture(directory):
    """Use the committed K3 profiles, with an archive-only templates directory."""
    manifest = {
        'format': 'creality-native-preset-bundle', 'format_version': 2,
        'vendor': 'Creality', 'printer_int_name': 'F039', 'printer_model': 'Creality K3',
        'package_id': 'Creality/F039', 'package_version': '1796131936809',
        'supported_nozzle_diameters': ['0.2', '0.4', '0.6', '0.8'],
        'multi_diameter_base_printer': 'Creality K3 0.4 nozzle',
        'client_requirements': {'required_capabilities': sorted(native.CAPABILITIES), 'builtin_resources': []},
        'compatibility': {'required_capabilities': sorted(native.CAPABILITIES)},
        'dependencies': {'external_preset_templates': [], 'client_graphical_assets': []},
        'installation': {'ownership_scope': 'Creality/F039', 'target_vendor_directory': 'system/Creality'},
    }
    vendor = ROOT / 'resources/profiles/Creality'
    index = json.loads(vendor.with_suffix('.json').read_bytes())
    for group, kind in native.GROUPS.items():
        manifest[group] = []
        for entry in index[group]:
            if 'Creality K3' not in entry['name'] and not entry['name'].endswith('_k3'):
                continue
            raw = (vendor / entry['sub_path']).read_bytes()
            data = json.loads(raw)
            role = 'machine_model' if kind == 'machine_model' else (
                'template' if data['instantiation'] == 'false' else 'preset')
            archive_path = ('templates/' if role == 'template' else '') + entry['sub_path']
            path = directory / archive_path
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(raw)
            manifest[group].append(dict(entry, archive_path=archive_path, role=role,
                                         sha256=hashlib.sha256(raw).hexdigest()))
    write_json(directory / 'manifest.json', manifest)
    return manifest


class BundledFilamentTests(unittest.TestCase):
    def test_creality_system_filaments_leave_colour_to_the_slot(self):
        # Check the source presets too: a manual sync can bypass legacy conversion.
        vendor = ROOT / 'resources/profiles/Creality'
        index = json.loads(vendor.with_suffix('.json').read_bytes())
        overrides = {}
        for entry in index['filament_list']:
            profile = json.loads((vendor / entry['sub_path']).read_bytes())
            colour = profile.get('default_filament_colour')
            if colour not in (None, '', '""', ['']):
                overrides[entry['name']] = colour
        self.assertEqual(overrides, {})

    def test_local_fallback_drops_colours_from_new_filaments_and_their_templates(self):
        index = {group: [] for group in native.GROUPS}
        generated = {group: [] for group in native.GROUPS}
        with tempfile.TemporaryDirectory() as folder:
            source, target = Path(folder) / 'source', Path(folder) / 'output'
            (target / 'filament').mkdir(parents=True)
            base = {'name': 'PLA base', 'nozzle_temperature': ['215']}
            new = {'name': 'New PLA @Creality K3', 'inherits': base['name'], 'filament_id': '90101'}
            for profile, colour in ((base, '#45AB67'), (new, ['#FFFFFF'])):
                path = 'filament/' + profile['name'] + '.json'
                index['filament_list'].append({'name': profile['name'], 'sub_path': path})
                write_json(source / path, dict(profile, default_filament_colour=colour))
            generate._copy_local_presets(source, target, index, generated, {'Creality K3'})
            self.assertEqual(generated, index)
            for entry, expected in zip(generated['filament_list'], (base, new)):
                self.assertEqual(json.loads((target / entry['sub_path']).read_bytes()), expected)


class GenerationTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='preset-generation-test-')
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.working = self.root / 'cache'
        self.catalog_root = self.working / 'server_0/orca/default'
        self.package = self.catalog_root / 'parampack/F039-0.8'
        self.printer = {'name': 'K3', 'printerIntName': 'F039', 'nozzleDiameter': ['0.8'],
                        'isMultiConfigInOne': True, 'showVersion': 'V2.0.2', 'zipUrl': 'https://example.test/native/F039-0.8.zip'}
        self.manifest = native_fixture(self.package)
        write_json(self.catalog_root / 'machineList.json', {'printerList': [self.printer]})
        self.output = self.root / 'profiles'
        self.vendor = self.output / 'Creality'
        # Minimal legacy seed, including the common presets required by the index.
        for category in ('machine', 'process', 'filament'):
            target = self.vendor / category
            target.mkdir(parents=True)
            for source in (ROOT / 'resources/profiles/Creality' / category).glob('fdm_*.json'):
                shutil.copyfile(source, target / source.name)
        (self.output / 'Creality.json').write_text('{"before":"generation"}', encoding='utf-8')
        self.path_patch = patch.object(generate, 'working_path_from_ci', return_value=str(self.working))
        self.path_patch.start()
        self.addCleanup(self.path_patch.stop)

    def run_generation(self):
        with contextlib.redirect_stdout(io.StringIO()):
            return generate.make_parameter_package(0, '3.0.0', profiles_dir=self.output)

    def snapshot(self):
        return {p.relative_to(self.output).as_posix(): p.read_bytes() for p in self.output.rglob('*') if p.is_file()}

    def test_native_and_legacy_generate_together(self):
        legacy = {'name': 'Test Legacy', 'printerIntName': 'TEST', 'nozzleDiameter': ['0.4'], 'showVersion': 'V1.0.0'}
        old = self.catalog_root / 'parampack/TEST-0.4'
        write_json(old / 'TEST-0.4.def.json', {'printer': {'curr_bed_type': 'High Temp Plate'},
            'extruders': [{'engine_data': {}}], 'metadata': {'top_material': ['01001'], 'preferred_process': '0.20mm Standard'}})
        write_json(old / 'Processes/0.20mm Standard.json', {'engine_data': {'layer_height': '0.2'}})
        write_json(old / 'Materials/Hyper PLA-01001.json', {
            'metadata': {'id': '01001'}, 'engine_data': {'filament_type': 'PLA', 'default_filament_colour': '#FFFFFF'}})
        cover = self.catalog_root / 'machineImages/TEST.png'
        cover.parent.mkdir(parents=True)
        Image.new('RGB', (2, 2)).save(cover)
        obsolete = dict(self.printer, isMultiConfigInOne=False, showVersion='V9.0.0', zipUrl='obsolete.zip')
        write_json(self.catalog_root / 'machineList.json', {'printerList': [obsolete, legacy, self.printer]})
        self.run_generation()
        index = json.loads((self.output / 'Creality.json').read_bytes())
        for group in native.GROUPS:
            for entry in self.manifest[group]:
                self.assertEqual((self.vendor / entry['sub_path']).read_bytes(), (self.package / entry['archive_path']).read_bytes())
                self.assertIn({k: entry[k] for k in ('name', 'sub_path')}, index[group])
        self.assertFalse((self.vendor / 'templates').exists())
        versions = json.loads((self.vendor / 'profile_version.json').read_bytes())['Creality']
        k3 = [item for item in versions if item['name'] == 'Creality K3']
        self.assertEqual({tuple(item['nozzleDiameter']) for item in k3}, {('0.2',), ('0.4',), ('0.6',), ('0.8',)})
        catalog = json.loads((self.vendor / 'machineList.json').read_bytes())
        self.assertEqual(catalog['printerList'], [legacy, self.printer])
        receipt = json.loads((self.vendor / '.packages/F039.json').read_bytes())
        self.assertEqual(receipt['source_zip_url'], self.printer['zipUrl'])
        machine = json.loads((self.vendor / 'machine/Creality Test Legacy 0.4 nozzle.json').read_bytes())
        self.assertEqual(machine['inherits'], 'fdm_creality_common')
        filament = json.loads((self.vendor / 'filament/Hyper PLA @Creality Test Legacy 0.4 nozzle.json').read_bytes())
        self.assertEqual(filament['default_filament_colour'], '""')
        process = json.loads((self.vendor / 'process/0.20mm Standard @Creality Test Legacy 0.4 nozzle.json').read_bytes())
        self.assertEqual(process['inherits'], 'fdm_process_creality_common')
        # A second generation uses the previous native receipt and remains stable.
        before = self.snapshot()
        self.run_generation()
        after = self.snapshot()
        before.pop('Creality.json'); after.pop('Creality.json')  # Time-based vendor version.
        self.assertEqual(before, after)

    def test_missing_combined_package_restores_local_model_and_templates(self):
        self.run_generation()
        source = ROOT / 'resources/profiles/Creality'
        expected_versions = json.loads((source / 'profile_version.json').read_bytes())['Creality']
        expected_versions = [item for item in expected_versions if item['name'] == 'Creality K3']
        obsolete = dict(self.printer, showVersion='V9.0.0')
        del obsolete['isMultiConfigInOne']
        for printers in ([obsolete], [], [dict(obsolete, isMultiConfigInOne=False)]):
            with self.subTest(printers=printers):
                write_json(self.catalog_root / 'machineList.json', {'printerList': printers})
                self.run_generation()
                catalog = json.loads((self.vendor / 'machineList.json').read_bytes())
                printer, = catalog['printerList']
                self.assertEqual(printer['printerIntName'], 'F039')
                self.assertEqual(printer['zipUrl'], '')
                self.assertEqual(printer['version'], expected_versions[0]['package_version'])
                self.assertEqual(printer['showVersion'], expected_versions[0]['showVersion'])
                self.assertCountEqual(printer['includedNozzleDiameters'], ['0.2', '0.4', '0.6', '0.8'])
                self.assertEqual({tuple(r['nozzleDiameter']) for r in expected_versions},
                                 {('0.2',), ('0.4',), ('0.6',), ('0.8',)})
                self.assertIn(printer['seriesId'], {item['id'] for item in catalog['series']})
                self.assertEqual(json.loads((self.vendor / 'profile_version.json').read_bytes())['Creality'],
                                 expected_versions)
                self.assertFalse((self.vendor / '.packages/F039.json').exists())
                self.assertEqual((self.vendor / 'Creality K3_cover.png').read_bytes(),
                                 (source / 'Creality K3_cover.png').read_bytes())
                index = json.loads((self.output / 'Creality.json').read_bytes())
                for group in native.GROUPS:
                    paths = {item['sub_path'] for item in index[group]}
                    for entry in self.manifest[group]:
                        path = entry['sub_path']
                        self.assertIn(path, paths)
                        self.assertEqual((self.vendor / path).read_bytes(), (source / path).read_bytes())
        write_json(self.catalog_root / 'machineList.json', {'printerList': [self.printer]})
        self.run_generation()
        self.assertTrue((self.vendor / '.packages/F039.json').exists())

    def test_corrupt_native_package_preserves_existing_output(self):
        before = self.snapshot()
        entry = self.manifest['machine_list'][0]
        with (self.package / entry['archive_path']).open('ab') as file:
            file.write(b' ')
        with self.assertRaisesRegex(ValueError, 'Checksum mismatch'):
            self.run_generation()
        self.assertEqual(before, self.snapshot())

    def test_index_write_failure_restores_vendor_directory(self):
        before = self.snapshot()
        replace = os.replace
        def fail_index(source, target):
            if Path(target) == self.output / 'Creality.json':
                raise OSError('Injected index replacement failure')
            return replace(source, target)
        with patch.object(generate.os, 'replace', side_effect=fail_index):
            with self.assertRaisesRegex(OSError, 'Injected'):
                self.run_generation()
        self.assertEqual(before, self.snapshot())

    def test_catalogue_aliases_generate_native_model_once(self):
        alias = dict(self.printer, nozzleDiameter=['0.4'])
        shutil.copytree(self.package, self.catalog_root / 'parampack/F039-0.4')
        write_json(self.catalog_root / 'machineList.json', {'printerList': [alias, self.printer]})
        self.run_generation()
        index = json.loads((self.output / 'Creality.json').read_bytes())
        for group in native.GROUPS:
            self.assertEqual(len(index[group]), len({e['name'] for e in index[group]}))
        versions = json.loads((self.vendor / 'profile_version.json').read_bytes())['Creality']
        self.assertEqual(len(versions), 4)

    def test_bad_manifest_does_not_fall_back_to_legacy(self):
        for field, value in [('format_version', 3), ('printer_int_name', 'Other')]:
            bad = dict(self.manifest, **{field: value})
            write_json(self.package / 'manifest.json', bad)
            with self.assertRaises(ValueError):
                native.load_bundle(self.package, self.printer)

    def test_reject_path_collision_and_missing_parent(self):
        bad = copy.deepcopy(self.manifest)
        bad['machine_list'][0]['sub_path'] = '../outside.json'
        write_json(self.package / 'manifest.json', bad)
        with self.assertRaises(ValueError):
            native.load_bundle(self.package, self.printer)
        bad = copy.deepcopy(self.manifest)
        bad['machine_list'][1]['sub_path'] = bad['machine_list'][0]['sub_path']
        write_json(self.package / 'manifest.json', bad)
        with self.assertRaisesRegex(ValueError, 'Duplicate'):
            native.load_bundle(self.package, self.printer)
        bad = copy.deepcopy(self.manifest)
        entry = bad['machine_list'][0]
        data = json.loads((self.package / entry['archive_path']).read_bytes())
        data['inherits'] = 'Missing parent'
        write_json(self.package / entry['archive_path'], data)
        entry['sha256'] = hashlib.sha256((self.package / entry['archive_path']).read_bytes()).hexdigest()
        write_json(self.package / 'manifest.json', bad)
        with self.assertRaisesRegex(ValueError, 'Missing inherited'):
            native.load_bundle(self.package, self.printer)


class DownloadTests(unittest.TestCase):
    def test_only_compatible_packages_are_downloaded(self):
        restricted = {'printerIntName': 'F039', 'nozzleDiameter': ['0.4'], 'thumbnail': ''}
        legacy = dict(restricted, printerIntName='OTHER', zipUrl='legacy.zip')
        combined = dict(restricted, isMultiConfigInOne=True, zipUrl='combined.zip')
        rejected = [dict(restricted, zipUrl='missing.zip'), dict(combined, zipUrl='')] + [
            dict(restricted, isMultiConfigInOne=flag, zipUrl='rejected.zip')
            for flag in (False, None, 'true', 1)]
        for printers in ([*rejected, combined, legacy], [combined, *rejected, legacy], rejected):
            with self.subTest(printers=printers), tempfile.TemporaryDirectory() as temp:
                urls = []
                def download_zip(session, url, path):
                    urls.append(url)
                    with zipfile.ZipFile(path, 'w') as archive:
                        archive.writestr('source.txt', url)
                with patch.dict(os.environ, {'include_unreleased_models': 'false'}), \
                     patch.object(download, '_request_printer_catalog', return_value={'printerList': printers}), \
                     patch.object(download.appdirs, 'user_cache_dir', return_value=temp), \
                     patch.object(download, '_download_cached', side_effect=download_zip), \
                     patch.object(download.requests, 'post') as materials, contextlib.redirect_stdout(io.StringIO()):
                    materials.return_value.text = '{"code":0,"result":{"list":[]}}'
                    download.downloadParamPack(temp, 'Dev', 'orca', '3.0.0', '7.2')
                expected = [p for p in printers if p in (combined, legacy)]
                catalog = Path(temp) / 'server_0/orca/default/machineList.json'
                self.assertEqual(json.loads(catalog.read_bytes())['printerList'], expected)
                self.assertEqual(urls, [p['zipUrl'] for p in expected])

    def test_windows_sharing_violation_is_retried(self):
        busy = PermissionError('scanner holds a newly generated file')
        busy.winerror = 32
        with patch.object(generate.os, 'replace', side_effect=[busy, None]) as replace, \
             patch.object(generate.time, 'sleep') as sleep:
            generate._replace_generated_path('staged', 'destination')
        self.assertEqual(replace.call_count, 2)
        sleep.assert_called_once()

    def test_environments(self):
        for build in ('Beta', 'Release'):
            self.assertEqual(download.resolve_base_url(build), 'https://api.crealitycloud.cn/')
        self.assertEqual(download.resolve_base_url('Alpha'), 'https://admin-pre.crealitycloud.cn/')
        self.assertEqual(download.resolve_base_url('Dev'), 'https://api-dev.crealitycloud.cn/')
        self.assertEqual(download.resolve_base_url('Release', 'dev'), 'https://api-dev.crealitycloud.cn/')
        with self.assertRaises(ValueError):
            download.resolve_base_url('Beta', 'invalid')

    def test_archive_validation_before_extraction(self):
        for bad in ('../outside.json', 'machine/../../outside.json', 'machine/file.json:stream'):
            with tempfile.TemporaryDirectory() as temp:
                memory = io.BytesIO()
                with zipfile.ZipFile(memory, 'w') as archive:
                    archive.writestr('good.json', '{}')
                    archive.writestr(bad, '{}')
                with zipfile.ZipFile(memory) as archive:
                    with self.assertRaises(ValueError):
                        download.extract_parameter_archive(archive, temp)
                self.assertFalse((Path(temp) / 'good.json').exists())

    def test_legacy_zip_root_and_backslash_paths(self):
        with tempfile.TemporaryDirectory() as temp:
            memory = io.BytesIO()
            with zipfile.ZipFile(memory, 'w') as archive:
                archive.writestr('./', '')
                archive.writestr('./Materials\\PLA.json', '{}')
            with zipfile.ZipFile(memory) as archive:
                download.extract_parameter_archive(archive, temp)
            self.assertEqual((Path(temp) / 'Materials/PLA.json').read_text(), '{}')

    def test_failed_http_response_is_not_cached(self):
        session = MagicMock()
        session.get.return_value.__enter__.return_value.raise_for_status.side_effect = OSError('HTTP failure')
        with tempfile.TemporaryDirectory() as temp:
            cache = Path(temp) / 'package.zip'
            with self.assertRaisesRegex(OSError, 'HTTP failure'):
                download._download_cached(session, 'https://example.test/package.zip', cache)
            self.assertEqual(list(Path(temp).iterdir()), [])

    def test_cli_passes_environment_and_output_directory(self):
        with patch.object(sys, 'argv', ['generate_creality_presets.py', '--env', 'dev', '-n', '3.0.0', '--output-dir', 'preview']), \
             patch.object(download, 'downloadParamPack') as fetch, \
             patch.object(generate, 'make_parameter_package') as build, \
             contextlib.redirect_stdout(io.StringIO()):
            generate.main()
        self.assertEqual(fetch.call_args.kwargs['environment'], 'dev')
        self.assertEqual(fetch.call_args.args[3], '3.0.0')
        build.assert_called_once_with(0, '3.0.0', profiles_dir='preview')


if __name__ == '__main__':
    unittest.main()
