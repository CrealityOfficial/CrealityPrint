"""Real multipart painter history across GPU, CPU and GPU editing sessions.

Uses only the owned wx test process and menu actions. See the adjacent .md
for the expected history and for running one annotation channel at a time.
"""
import argparse
from pathlib import Path
import re
import traceback
import xml.etree.ElementTree as ET
from zipfile import ZIP_DEFLATED, ZipFile

from production_multivolume_fill_gui import fixture
from production_acceleration_preference_gui import cpu_state, preferences, session, wait_for_mode
from production_project_save_gui import export_generic, load, save
from production_scene_undo_gui import ATTRIBUTES, annotation_content, close_painter
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from gui_gate import identity, render_to_client, require, require_gpu_stroke


def project(directory):
    """One assembly. Give both parts a distinct bottom-face mark per channel."""
    source, result = directory / 'cubes.3mf', directory / 'source.3mf'
    fixture(source)
    with ZipFile(source) as original, ZipFile(result, 'x', ZIP_DEFLATED) as output:
        for name in original.namelist():
            data = original.read(name)
            if name == '3D/3dmodel.model':
                root = ET.fromstring(data)
                parts = root.findall('.//{*}mesh')
                require(len(parts) == 2, 'Expected two fixture meshes')
                for index, mesh in enumerate(parts):
                    bottom = mesh.findall('.//{*}triangle')[index]
                    for channel, attribute in ATTRIBUTES.items():
                        bottom.set(attribute, '8' if channel == 'paint' else '4')
                data = ET.tostring(root, encoding='utf-8', xml_declaration=True)
            output.writestr(name, data)
    return result


def archive_channels(path, *, generic=False):
    with ZipFile(path) as archive:
        require(archive.testzip() is None, 'Bad ZIP CRC in ' + path.name)
        models = [name for name in archive.namelist() if name.endswith('.model')]
        if generic:
            require(models == ['3D/3dmodel.model'], 'Expected the single-model generic 3MF format')
        meshes = [mesh.findall('.//{*}triangle') for name in models
                  for mesh in ET.fromstring(archive.read(name)).findall('.//{*}mesh')]
    require(len(meshes) == 2 and all(len(faces) == 12 for faces in meshes), 'Lost a part or its triangles')
    result = {key: [tuple(face.get(attr, '') for face in faces) for faces in meshes]
              for key, attr in ATTRIBUTES.items()}
    require(all(any(part) for values in result.values() for part in values), 'Lost a persisted paint channel')
    return result


def require_change(before, after, target, part):
    require(set(before) == set(after) == set(ATTRIBUTES), 'Incomplete channel observations')
    require(all(len(value) == 2 for row in (before, after) for value in row.values()), 'Missing part')
    changed = [(channel, index) for channel in before for index in (0, 1)
               if before[channel][index] != after[channel][index]]
    require(changed == [(target, part)], f'Expected only {(target, part)} to change, got {changed}')


def check_archives(previous, saved, saved_as, generic, target, part):
    final = archive_channels(saved)
    require_change(previous, final, target, part)
    require(archive_channels(saved_as) == final, 'Save As and Save paint codes differ')
    require(archive_channels(generic, generic=True) == final, 'Generic and project paint codes differ')


def visible(state):
    """PageSemantic and the structural Store use different hash algorithms."""
    values = identity(state)
    require(len(values) == 2, 'Expected two visible paint meshes')
    result = []
    for mesh, value in zip(state['painter']['meshes'], values):
        if mesh.get('residency_semantic_valid'):
            domain = ('page', mesh['residency_semantic']['version'])
        elif mesh.get('structural_store'):
            domain = ('store', 'fnv')
        else:
            domain = ('page', mesh['initial_default_semantic']['version'])
        result.append((domain, value))
    return result


def compare_view(expected, state, *, published=None, changed_part=None):
    """Require comparable live values. A published checkpoint also has raw annotations."""
    actual = visible(state)
    if published is not None:
        require(annotation_content(state) == published, 'Published model annotations differ')
    sources = []
    for index, ((domain, value), (current_domain, current)) in enumerate(zip(expected, actual)):
        if domain != current_domain:
            require(published is not None and changed_part is None, 'Incomparable live painting witnesses')
            sources.append('published_annotation')
        else:
            require((value != current) == (index == changed_part), f'Wrong visible paint on part {index}')
            sources.append(domain)
    return sources


def check_crossing(profile, source, destination):
    """Bind the third Undo to the actual application transition, excluding CPU Undo."""
    with profile.open(encoding='utf-8-sig', errors='replace') as stream:
        for line in stream:
            if 'phase=gpu_paint_application_history_navigation result=requested direction=undo ' not in line:
                continue
            fields = dict(re.findall(r'\b(\w+)=(\d+)', line))
            if (fields.get('source_snapshot_time'), fields.get('target_snapshot_time')) == (
                    str(source), str(destination)):
                require(destination < source and int(fields['entering_boundaries']) > 0 and
                        int(fields['leaving_boundaries']) > 0, 'Third Undo stayed within one session')
                return fields
    raise RuntimeError('Missing application trace for cross-session Undo')


def switch(app, enabled):
    # The low-level acceleration test setter is only legal on an empty project.
    # Use the actual Preferences checkbox for all transitions, including startup.
    before = app.settled(painter=False, logical_closed=True)
    setting = preferences(app)
    require(setting['enabled'], 'GPU painting is unavailable')
    if setting['checked'] != enabled:
        preferences(app, 'toggle')
    preferences(app, 'close')
    after = wait_for_mode(app, enabled)
    require(after['acceleration_enabled'] == enabled, 'Preference did not take effect')
    if before['volumes']:
        require(before['application_history'] == after['application_history'], 'Switch changed history')
        require(annotation_content(before) == annotation_content(after), 'Switch changed painting')


def enter(app, target):
    state = app.enter(target)
    if target == 'support' and not state['ui']['rects']['support.enabled']['selected']:
        app.click('support.enabled', painter=target)
    app.click('tool.circle', painter=target)
    if target == 'paint':
        app.click('palette.2')
    return app.settled(painter=target)


def stroke(app, state, target, part, lane, gpu):
    """Front view of two 26 mm cubes spaced 40 mm apart. Stay on one face."""
    xs, ys = zip(*state['selection_projected_corners'])
    ppm = (max(xs) - min(xs)) / 66
    # The floating paint palette covers the upper half of the left
    # cube. Keep two disjoint strokes on the lower front, below the panel.
    # Stay clear of the success notification left by the setup Save As.
    cx = (min(xs) + max(xs)) / 2 + ((-20, 20)[part] + (-5 if lane < 0 else 8)) * ppm
    y = (min(ys) + max(ys)) / 2 + 10 * ppm

    def send(event, offset, **buttons):
        u, v = render_to_client(state['canvas'], cx + ppm * offset, y)
        app.op('mouse', event=event, x=round(u), y=round(v), owned=True, **buttons)
        app.op('render')

    send('move', -3)
    app.op('render')
    require(not app.state()['ui']['input']['want_capture_mouse'], 'Paint panel obscured brush location')
    send('left_down', -3)
    try:
        for x in (-1, 1, 3):
            send('drag', x, left=True)
    finally:
        send('left_up', 3)
    result = app.settled(painter=target)
    if gpu:
        require_gpu_stroke(result)
        require(result['painter']['last_stroke']['commit_route'] == 'page_native', 'Expected native GPU history')
        compare_view(visible(state), result, changed_part=part)
    else:
        require_change(annotation_content(cpu_state(state)), annotation_content(cpu_state(result)), target, part)
    return result


def navigate(app, target, action, expected, report, *, published=None, destination=None):
    before = app.state()
    step = dict(source=before['snapshot_time'], expected=visible(expected),
                target=expected['snapshot_time'] if destination is None else destination)
    report.setdefault(action, []).append(step)
    require(before['can_' + action], f'{action} unavailable at {step["source"]}')
    app.op(action)
    state = app.settled(painter=target, timeout=90)
    step.update(destination=state['snapshot_time'], actual=visible(state), history=state['application_history'])
    require(state['acceleration_enabled'] and step['destination'] == step['target'] and
            (step['destination'] < step['source'] if action == 'undo' else step['destination'] > step['source']),
            f'{action} stalled, changed backend or reached the wrong snapshot')
    step['comparison'] = compare_view(step['expected'], state, published=published)
    return state


def exercise(app, model, target, cpu_strokes, report, *, saved=None):
    switch(app, True)
    load(app, model)
    first = enter(app, target)
    initial = annotation_content(first)
    require(all(len(parts) == 2 and all(not empty for _, empty in parts) for parts in initial.values()),
            'Fixture lacks independent paint on both parts')
    first_edit = stroke(app, first, target, 0, -1, True)
    published = annotation_content(close_painter(app))
    require_change(initial, published, target, 0)

    switch(app, False)
    current = cpu_state(enter(app, target))
    cpu_entry_time = current['snapshot_time']
    require(annotation_content(current) == published, 'CPU session lost the GPU stroke')
    cpu_history = [published]
    for part, lane in [(1, -1), (0, 1), (1, 1)][:cpu_strokes]:
        current = stroke(app, current, target, part, lane, False)
        cpu_history.append(annotation_content(current))
    for _ in range(2):
        app.op('undo')
        current = cpu_state(app.settled(painter=target))
        cpu_history.pop()
        require(current['can_redo'] and annotation_content(current) == cpu_history[-1], 'Wrong CPU Undo')
    require(annotation_content(close_painter(app)) == cpu_history[-1], 'CPU exit resurrected an undone stroke')

    switch(app, True)
    base = enter(app, target)
    require(annotation_content(base) == cpu_history[-1], 'GPU reentry lost CPU history')
    if saved:
        # Only an earlier Save As made by this process is eligible for normal
        # Save. Establish it before the two GPU strokes, with different content
        # from the result after three undos. The Redo probe skips this entirely.
        report['setup_save_as'] = save(app, saved)
        previous = archive_channels(saved)
        base = app.settled(painter=target)
        require(annotation_content(base) == cpu_history[-1], 'Setup save changed the CPU result')
    one = stroke(app, base, target, 0, 1, True)
    two = stroke(app, one, target, 1, 1, True)
    # No saving, closing, manual reentry or test-side synchronization between
    # the two live undos and the third undo into a previous painter session.
    old = first_edit if cpu_strokes == 3 else first
    old_model = published if cpu_strokes == 3 else initial
    navigate(app, target, 'undo', one, report)
    navigate(app, target, 'undo', base, report)
    # Reduced CPU GizmoAction snapshots store the state BEFORE the first
    # retained action. Its time differs from the earlier GPU publication.
    old_time = cpu_entry_time if cpu_strokes == 3 else first['snapshot_time']
    restored = navigate(app, target, 'undo', old, report, published=old_model, destination=old_time)
    if saved is None:
        navigate(app, target, 'redo', base, report, published=cpu_history[-1])
        navigate(app, target, 'redo', one, report)
        navigate(app, target, 'redo', two, report)
        return

    expected = visible(restored)
    saved_as, generic = saved.with_name('save-as.3mf'), saved.with_name('generic.3mf')
    require(app.op('project_save')['project_save']['project_dirty'], 'Save requires a changed project')
    report['save'] = save(app, saved, save_as=False)
    compare_view(expected, app.settled(painter=target), published=old_model)
    report['save_as'] = save(app, saved_as)
    compare_view(expected, app.settled(painter=target), published=old_model)
    report['generic'] = export_generic(app, generic)
    compare_view(expected, app.settled(painter=target), published=old_model)
    check_archives(previous, saved, saved_as, generic, target, int(cpu_strokes == 3))
    return (saved, saved_as, generic), old_model, expected


def probe(exe, directory, model, target, cpu_strokes, *, redo):
    directory.mkdir()
    case = dict(status='failed', live={}, reopened={})
    try:
        with session(exe, directory / 'live', case['live'], gpu=True) as app:
            result = exercise(app, model, target, cpu_strokes, case,
                              saved=None if redo else directory / 'save.3mf')
        cross = case['undo'][-1]
        case['crossing'] = check_crossing(app.directory / 'paint.profile.log', cross['source'], cross['destination'])
        if redo:
            require(len(case['redo']) == 3, 'Incomplete Redo coverage')
            outputs = ()
        else:
            outputs, annotations, expected = result
        for path in outputs:
            evidence = case['reopened'][path.name] = dict(archive_sha256=sha256(path))
            with session(exe, directory / ('reload-' + path.stem), evidence, gpu=True) as reopened:
                switch(reopened, True)
                load(reopened, path)
                require(annotation_content(reopened.state()) == annotations, 'Cold reload changed ' + path.name)
                evidence['comparison'] = compare_view(expected, reopened.enter(target), published=annotations)
            require(sha256(path) == evidence['archive_sha256'], 'Opening a saved file changed the archive')
        require(all(item['status'] == 'passed' for item in [case['live'], *case['reopened'].values()]),
                'Owned GUI cleanup failed or painting warning observed')
        case['status'] = 'passed'
    except Exception:
        case['error'] = traceback.format_exc()
        print(case['error'], flush=True)
    write_json(directory / 'report.json', case)
    return case


def run(exe, directory, model, target, cpu_strokes):
    directory.mkdir()
    cases = {name: probe(exe, directory / name, model, target, cpu_strokes, redo=name == 'redo')
             for name in ('save', 'redo')}
    passed = all(item['status'] == 'passed' for item in cases.values())
    result = dict(status='passed' if passed else 'failed', target=target, cpu_strokes=cpu_strokes, **cases)
    write_json(directory / 'report.json', result)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--targets', nargs='+', choices=tuple(ATTRIBUTES), default=list(ATTRIBUTES))
    parser.add_argument('--cpu-strokes', type=int, choices=(2, 3), default=3)
    args = parser.parse_args()
    exe, output = args.exe.resolve(), args.output.resolve()
    with gpu_exclusive():
        require(not active_gui_processes(), 'Close any user GUI before running this test')
        output.mkdir(parents=True, exist_ok=False)
        model = project(output)
        inputs = (exe, exe.with_name('CrealityPrint_Slicer.dll'), model, Path(__file__).resolve())
        hashes = {str(path): sha256(path) for path in inputs}
        cases = []
        for target in dict.fromkeys(args.targets):
            result = run(exe, output / target, model, target, args.cpu_strokes)
            print(target, result['status'], flush=True)
            cases.append(result)
        unchanged = all(sha256(path) == digest for path, digest in hashes.items())
        passed = unchanged and all(case['status'] == 'passed' for case in cases)
        write_json(output / 'report.json', dict(status='passed' if passed else 'failed', cases=cases,
                   inputs=hashes, inputs_unchanged=unchanged, full_gate_run=False, acceptance_complete=False))
    return 0 if passed else 1


if __name__ == '__main__':
    raise SystemExit(main())
