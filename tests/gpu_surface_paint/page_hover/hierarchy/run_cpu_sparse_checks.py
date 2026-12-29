"""Serial native core/real-GL checks without opening the application main frame."""
import argparse
import json
from pathlib import Path
import subprocess
import run_native_component as driver


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--coexist-with-pid', type=int)
    args = parser.parse_args()
    native = driver.native
    build, output = args.build_dir.resolve(), args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    executable = build/'tests/gpu_surface_paint/Release/gpu_paint_imported_scene_display_probe.exe'
    shader = driver.HERE.parent/'resident_contour.vs'
    report = dict(status='failed', acceptance_complete=False, gui_tested=False)
    try:
        frozen = driver.read_process_metadata(args.coexist_with_pid) if args.coexist_with_pid else None
        report['source_files'] = native.source_manifest(native.ROOT)
        report['bindings'] = {str(p): native.sha256(p) for p in (executable, shader)}
        report['authorized_external_instance'] = frozen
        for name, arguments in (
                ('core', ['--cpu-sparse-core-self-test']),
                ('gpu', ['--cpu-sparse-gpu-self-test', str(shader.parent)])):
            with native.gpu_exclusive():
                driver.verify_gui_policy(frozen)
                result = subprocess.run([str(executable), *arguments],
                    env=native.runtime_environment(build, output/(name+'-profile.log')),
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120,
                    creationflags=subprocess.CREATE_NO_WINDOW)
                (output/(name+'-stdout.log')).write_bytes(result.stdout)
                (output/(name+'-stderr.log')).write_bytes(result.stderr)
                native.require(result.returncode == 0, name+' native process failed: '+str(result.returncode))
                rows = [json.loads(line) for line in result.stdout.splitlines() if line.startswith(b'{')]
                native.require(len(rows) == 1, name+' native JSON result count differs')
                row = rows[0]
                report[name] = row
                native.require(row['status'] == 'passed' and all(t['passed'] for t in row['tests']), name+' assertions failed')
                driver.verify_gui_policy(frozen)
        native.require(native.source_manifest(native.ROOT) == report['source_files'], 'source changed during checks')
        native.require(all(native.sha256(Path(p)) == value for p, value in report['bindings'].items()), 'native inputs changed')
        report['status'] = 'passed_cpu_sparse_native_checks'
    except Exception as error:
        report['error'] = str(error)
        raise
    finally:
        native.write_json(output/'report.json', report)
    print(json.dumps(dict(status=report['status'], core_tests=len(report['core']['tests']),
                         gpu_tests=len(report['gpu']['tests']), acceptance_complete=False)))


if __name__ == '__main__':
    main()
