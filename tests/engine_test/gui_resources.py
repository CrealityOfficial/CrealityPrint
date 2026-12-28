#!/usr/bin/env python3
"""Independent GUI resource test: reload project, slice, measure, repeat."""
from __future__ import annotations

import json
import math
import os
from pathlib import Path
import re
import select
import socket
import subprocess
import sys
import time
import uuid

sys.dont_write_bytecode = True
import common
import resources
from resource_windows import Sampler
from xlsx_report import write_summary
import resource_baseline as baseline


class RemoteError(RuntimeError):
    pass


def decode_reply(buffer):
    """TCP can split a response anywhere, including inside a UTF-8 character."""
    try:
        text = buffer.decode("utf-8")
    except UnicodeDecodeError as error:
        if error.reason == "unexpected end of data":
            return None
        raise ValueError("Invalid UTF-8 response") from error
    if ";" not in text:
        return None
    name, body = text.split(";", 1)
    try:
        value, end = json.JSONDecoder().raw_decode(body)
    except json.JSONDecodeError:
        return None
    if body[end:].strip():
        raise ValueError("Unexpected extra reply; another automation client may be active")
    if not isinstance(value, dict) or "code" not in value:
        raise ValueError("Invalid GUI response envelope")
    return name, value


class Recorder:
    def __init__(self, sampler, interval):
        self.sampler, self.interval = sampler, interval
        self.samples = []
        self.next_sample = time.perf_counter()

    def tick(self):
        if time.perf_counter() >= self.next_sample:
            self.samples.append(self.sampler.sample())
            self.next_sample = time.perf_counter() + self.interval

    def delay(self, deadline):
        return max(0., min(deadline - time.perf_counter(),
                           self.next_sample - time.perf_counter(), 0.1))

    def observe(self, seconds):
        start = time.perf_counter()
        end = start + seconds
        while time.perf_counter() < end:
            self.tick()
            time.sleep(self.delay(end))
        return start, time.perf_counter()


class Client:
    def __init__(self, port):
        self.socket = socket.create_connection(("127.0.0.1", port), timeout=2)
        self.socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def close(self):
        self.socket.close()

    def call(self, command, args, timeout, recorder=None):
        packet = command + ";" + json.dumps(args, ensure_ascii=True)
        if len(packet.encode("utf-8")) > 2048:
            raise ValueError("原测试接口单次请求上限为2048字节，请缩短项目路径")
        self.socket.sendall(packet.encode("utf-8"))
        deadline = time.perf_counter() + timeout
        buffer = b""
        while time.perf_counter() < deadline:
            if recorder:
                recorder.tick()
            wait = recorder.delay(deadline) if recorder else min(0.1, max(0., deadline - time.perf_counter()))
            ready, _, _ = select.select([self.socket], [], [], wait)
            if not ready:
                continue
            chunk = self.socket.recv(65536)
            if not chunk:
                raise ConnectionError("GUI connection closed")
            buffer += chunk
            if len(buffer) > 4 * 1024 * 1024:
                raise ValueError("GUI response exceeds limit")
            decoded = decode_reply(buffer)
            if decoded is None:
                continue
            name, reply = decoded
            if name not in (command, "cmd_respone"):
                raise ValueError(f"Unexpected reply {name!r} for {command}")
            if reply["code"] != 0:
                raise RemoteError(str(reply.get("error", reply)))
            return reply.get("payload")
        raise TimeoutError(f"GUI command timed out: {command}; no automatic retry")


def validate_window(window, run_id, pid, start, end):
    if (not isinstance(window, dict) or window.get("run_id") != run_id or
            window.get("pid") != pid or window.get("clock") != resources.CLOCK):
        raise ValueError("GUI measurement identity/clock mismatch; rebuild with resource API")
    a, b = float(window["start"]), float(window["end"])
    if not math.isfinite(a) or not math.isfinite(b) or not start <= a < b <= end:
        raise ValueError("GUI measurement window is outside local sampling period")
    return a, b


def phase_row(case, round_number, label, bounds, samples):
    a, b = bounds
    phase = dict(stage=label, start=a, end=b, elapsed_ms=(b - a) * 1000)
    row = resources.summarize(case["name"], phase, samples, a, b)
    row["round"] = round_number
    row["plate"] = case.get("plate", 1)
    row["mode"] = "all_plates" if row["plate"] == 0 else "single_plate"
    return row


def write_reports(root, rows, runs, comparisons=None):
    rows = [r for r in rows if r['stage'] == '按钮执行至预览帧完成']
    common.write_json(root / "report.json", {"schema": 1, "runs": runs, "summary": rows, "baseline": comparisons or {}})
    grouped = {}
    for run in runs:
        grouped.setdefault(run['case'], []).append(run)
    summaries = []
    for case, case_runs in grouped.items():
        completed = {r['round'] for r in case_runs if r['status'] == 'completed'}
        measured = [r for r in rows if r['case'] == case and r['round'] in completed]
        expected = case_runs[0]['settings']['count']
        record = {'项目名称': case,
                  '盘': '多盘' if case_runs[0]['plate'] == 0 else f"盘{case_runs[0]['plate']}",
                  '次序': f"{len(completed)}/{expected}"}
        for label, key, divisor in [('CPU（%）', 'cpu_pct', 1), ('内存（GiB）', 'working_set_mib', 1024), ('GPU（%）', 'gpu_pct', 1)]:
            valid = [r for r in measured if r[key + '_n'] > 0]
            values = (max(r[key + '_max'] for r in valid) if valid else None,
                      min(r[key + '_min'] for r in valid) if valid else None,
                      baseline.weighted_mean(measured, key))
            for stat, value in zip(('最大值', '最小值', '平均值'), values):
                record[label + stat] = round(value / divisor, 4) if value is not None else None
            if comparisons is not None:
                outcome = comparisons.get(case, {})
                items = outcome.get('comparisons', []) + outcome.get('observations', [])
                item = next((c for c in items if c['metric'] == key + '_mean'), {})
                before, after = item.get('baseline'), item.get('current')
                record[label + '基线均值'] = before / divisor if before is not None else None
                record[label + '结论'] = ('未比较' if before is None or after is None else
                    '超限' if item.get('passed') is False else '通过' if item.get('passed') is True else
                    '上升' if after > before else '下降' if after < before else '无变化')
        summaries.append(record)
    report_path = write_available_summary(root, summaries)
    common.write_json(root / 'report-location.json', {'excel': report_path.name})


def write_available_summary(root, summaries):
    """A workbook open in Excel must not terminate the remaining test cases."""
    for number in range(100):
        name = ('summary.xlsx' if number == 0 else 'summary-latest.xlsx' if number == 1
                else f'summary-latest-{number-1:03d}.xlsx')
        path = root / name
        try:
            write_summary(path, summaries)
            if number:
                print(f'结果表被占用，最新结果写入：{path}', flush=True)
            return path
        except PermissionError:
            continue
    raise OSError(f'无法写入结果表，请检查目录权限或关闭占用的 Excel：{root}')



def notification_errors(value):
    return [item['text'].strip() for item in value.get('data', [])
            if isinstance(item, dict) and item.get('level') == 'error' and isinstance(item.get('text'), str)]


def slice_with_legacy_api(client, plate, timeout, recorder):
    deadline = time.perf_counter() + timeout
    def call(command, args):
        remaining = deadline - time.perf_counter()
        if remaining <= 0:
            raise TimeoutError("等待切片及预览完成超时")
        return client.call(command, args, remaining, recorder)
    if plate == 0:
        result = call('trigger_slice', {})
        if not isinstance(result, dict) or result.get('status') != 'sliced':
            raise ValueError("所有盘接口未确认预览完成，不能将开始回复作为完成")
        return
    started = call('trigger_slice_plate', {'plate_number': 1})
    if not isinstance(started, dict) or started.get('plate_number') != 1:
        raise ValueError("单盘接口未确认第一盘开始切片")
    while True:
        progress = call('get_slicing_progress', {'plate_number': 1})
        if not isinstance(progress, dict) or 'all_plate_finished' not in progress:
            raise ValueError("原接口缺少单盘切片结果就绪状态，不能只根据百分比判断完成")
        if progress['all_plate_finished'] is True:
            break
        details = notification_errors(call('get_error', {}))
        if details:
            raise RemoteError('；'.join(details))
        recorder.observe(min(.2, max(0., deadline - time.perf_counter())))
    # Existing command waits for canvas_render_finished. Keep ordinary rendering enabled.
    rendered = call('set_capture_mode', {'enable': 0})
    if not isinstance(rendered, dict):
        raise ValueError("原渲染接口未确认预览帧完成")


def run_round(client, sampler, case, model, number, root, settings, pid):
    folder = root / case["name"] / f"run-{number:02d}"
    folder.mkdir(parents=True)
    run_id = str(uuid.uuid4())
    meta = dict(case=case["name"], round=number, run_id=run_id, pid=pid,
                model=str(model), plate=case.get("plate", 1), settings=settings,
                status="preparing", clock=resources.CLOCK)
    recorder = Recorder(sampler, settings["interval_ms"] / 1000)
    rows = []
    common.write_json(folder / "run.json", meta)
    try:
        client.call("reset_project", {"skip_confirm": True, "silent": False}, settings["timeout"])
        loaded = client.call("trigger_load_project2", {"file": str(model), "discard_preset_changes": True}, settings["timeout"])
        if not isinstance(loaded, dict) or loaded.get("status") != "loaded":
            raise ValueError("原加载接口未确认项目加载完成")
        # The legacy API exposes no effective preset snapshot. Record the project file instead.
        meta["project_configuration_sha256"] = common.sha256_file(model)
        errors = client.call("get_error", {}, settings["timeout"])
        details = notification_errors(errors)
        if details:
            raise RemoteError("；".join(details))
        recorder.tick()
        meta["status"] = "running"
        start = time.perf_counter()
        slice_with_legacy_api(client, case.get("plate", 1), settings["timeout"], recorder)
        end = time.perf_counter()
        operation = (start, end)
        meta["resource_window"] = dict(run_id=run_id, pid=pid, clock=resources.CLOCK,
                                       start=start, end=end, source="legacy_python_roundtrip_v1")
        rows.append(phase_row(case, number, "按钮执行至预览帧完成", operation, recorder.samples))
        meta["status"] = "completed"
    except (OSError, RuntimeError, ValueError, KeyError, TypeError, KeyboardInterrupt) as error:
        meta["status"] = "interrupted" if isinstance(error, KeyboardInterrupt) else "failed"
        meta["error"] = str(error)
        # Only query after a complete error reply; a timeout may leave a late reply pending.
        if isinstance(error, RemoteError):
            try:
                notifications = client.call("get_error", {}, min(settings["timeout"], 10))
                meta["gui_notifications"] = notifications
                details = [item["text"].strip() for item in notifications.get("data", [])
                           if isinstance(item, dict) and item.get("level") == "error"
                           and isinstance(item.get("text"), str)]
                if details:
                    meta["error"] += "；界面错误：" + "；".join(details)
            except (OSError, RuntimeError, ValueError, KeyError, TypeError) as diagnostic_error:
                meta["notification_read_error"] = str(diagnostic_error)
        # Preserve partial samples; no invented completion window or successful retry.
    finally:
        meta["sampling_errors"] = sorted(sampler.errors)
        meta["gpu_unavailable_reason"] = sampler.gpu_error
        meta["logical_cpu_count"] = sampler.cpus
        common.write_json(folder / "run.json", meta)
        common.write_json(folder / "samples.json", dict(run_id=run_id, clock=resources.CLOCK,
                                                        samples=recorder.samples))
        resources.csv_file(folder / "samples.csv", recorder.samples)
    return rows, meta


def connect_application(process, timeout):
    deadline = time.perf_counter() + timeout
    client = None
    try:
        while time.perf_counter() < deadline:
            if process.poll() is not None:
                raise RuntimeError(f"GUI exited during startup: {process.returncode}")
            if client is None:
                try:
                    client = Client(12345)
                except OSError:
                    time.sleep(0.2)
                    continue
            try:
                ready = client.call("query_status", {"type": 0}, min(5, max(.1, deadline - time.perf_counter())))
            except RemoteError as error:
                if "app not ready" in str(error):
                    time.sleep(0.2)
                    continue
                raise RuntimeError("目标程序未提供原自动化 query_status 接口") from error
            if not ready:
                raise ValueError("原测试接口未确认程序就绪")
            return client
        raise TimeoutError("GUI startup timeout")
    except BaseException:
        if client:
            client.close()
        raise



def create_result_directory(requested):
    requested = Path(requested)
    candidate = requested
    suffix = 0
    while True:
        try:
            candidate.mkdir(parents=True, exist_ok=False)
            break
        except FileExistsError:
            suffix += 1
            candidate = requested.with_name(f"{requested.name}-{suffix:03d}")
    if candidate != requested:
        print(f"结果目录已存在，已自动新建：{candidate}", flush=True)
    else:
        print(f"本次结果目录：{candidate}", flush=True)
    return candidate


def run(args, parser):
    """Internal runner dispatched by main.py resource-test using common options."""
    if os.name != "nt":
        parser.error("GUI resource sampling requires Windows")
    args.manifest, args.slicer, args.work_dir = (p.resolve() for p in (args.manifest, args.slicer, args.work_dir))
    input_path = getattr(args, 'input', None)
    if input_path is not None:
        if args.selected_cases:
            parser.error("--input 不能同时使用 --case")
        input_path = input_path.resolve()
        if input_path.is_dir():
            models = sorted((p for p in input_path.iterdir() if p.is_file() and p.suffix.lower() == '.3mf'),
                            key=lambda p: p.name.casefold())
        elif input_path.is_file() and input_path.suffix.lower() == '.3mf':
            models = [input_path]
        else:
            parser.error("--input 必须是 3MF 文件或目录")
        if not models:
            parser.error("目录中没有 3MF 文件")
        manifest = {'cases': [{'name': p.stem, 'input': str(p), 'plate': 1} for p in models]}
    else:
        manifest = common.load_manifest(args.manifest)
    settings = dict(count=3, interval_ms=100, timeout=900, startup_timeout=120)
    if args.count is not None:
        settings["count"] = args.count
    if args.timeout is not None:
        settings["timeout"] = args.timeout
    if type(settings["count"]) is not int or settings["count"] < 1:
        parser.error("count must be a positive integer")
    for key, value in settings.items():
        if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or value <= 0:
            parser.error(f"Invalid positive setting: {key}")
    if settings["interval_ms"] < 100:
        parser.error("interval_ms must be at least 100")
    names = [c["name"] for c in manifest["cases"]]
    if len({n.casefold() for n in names}) != len(names) or set(args.selected_cases or []) - set(names):
        parser.error("Duplicate or unknown case names")
    cases = common.select_cases(manifest, args.selected_cases)
    inputs = {}
    preflight_errors = {}
    for case in cases:
        if (not isinstance(case['name'], str) or not case['name'] or
                case['name'] in ('.', '..') or case['name'].endswith((' ', '.')) or
                re.search(r'[<>:"/\\|?*\x00-\x1f]', case['name']) or
                re.fullmatch(r"(?i)(CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9])(?:\..*)?", case["name"])):
            parser.error("Unsafe case name")
        plate = case.get("plate", 1)
        if type(plate) is not int or plate not in (0, 1) or case.get("args"):
            preflight_errors[case["name"]] = "资源测试仅支持默认第一盘或全部；当前不支持案例中的 CLI args"
        model = common.resolve_from(args.manifest.parent, case["input"]).resolve()
        if not model.is_file():
            preflight_errors[case["name"]] = f"模型文件不存在：{model}"
        inputs[case["name"]] = dict(path=model, sha256=common.sha256_file(model) if model.is_file() else None)
    if not args.slicer.is_file():
        parser.error(f"找不到测试程序：{args.slicer}；请检查 --slicer 路径")
    baseline_dir = (args.baseline_dir or args.manifest.parent).resolve()
    comparisons = {} if args.mode != 'collect' else None
    reference, contexts, rules, pending_baselines = {}, {}, {}, {}
    build = {'executable_directory': str(args.slicer.parent),
             'executable_sha256': common.sha256_file(args.slicer)}
    library = args.slicer.with_name('CrealityPrint_Slicer.dll')
    if library.is_file():
        build['slicer_library_sha256'] = common.sha256_file(library)
    if args.mode != 'collect':
        # Missing baselines/configuration mismatches fail before launching or resetting a GUI.
        for case in cases:
            if case['name'] in preflight_errors:
                continue
            try:
                rules[case['name']] = baseline.rules_for(case)
                if args.mode == 'check':
                    reference[case['name']] = baseline.load(baseline.baseline_path(baseline_dir, case['name']))
            except (OSError, ValueError, KeyError, TypeError) as error:
                preflight_errors[case['name']] = f"资源基线配置不可用：{error}"
        environment = baseline.environment_info()
        batch_inputs = [{'case': c['name'], 'sha256': inputs[c['name']]['sha256'],
                         'plate': c.get('plate', 1), 'args': c.get('args', [])} for c in cases]
        for case in cases:
            name = case['name']
            contexts[name] = baseline.context(case, inputs[name]['sha256'], settings, environment, build, batch_inputs)
            if args.mode == 'check' and name not in preflight_errors:
                try:
                    baseline.check_context(reference[name], contexts[name], rules[name])
                except ValueError as error:
                    preflight_errors[name] = str(error)
    # Never take over another GUI or another test client on the fixed application port.
    with socket.socket() as check:
        check.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        try:
            check.bind(("127.0.0.1", 12345))
        except OSError:
            parser.error("Port 12345 is in use; close the existing test-mode GUI first")
    args.work_dir = create_result_directory(args.work_dir)
    common.write_json(args.work_dir / "request.json", dict(settings=settings, cases=cases,
                      slicer=str(args.slicer), slicer_sha256=common.sha256_file(args.slicer),
                      mode=args.mode, baseline_dir=str(baseline_dir) if comparisons is not None else None,
                      build=build, preparation="reload_same_project_each_round", completion="legacy_python_roundtrip_v1"))
    process, client, sampler = None, None, None
    rows, runs = [], []
    batch_failed = False
    restart_needed = False
    try:
        environment_variables = os.environ.copy()
        environment_variables.pop('C3D_RESOURCE_TEST_PROTOCOL', None)
        process = subprocess.Popen([str(args.slicer), "test#157369"], cwd=args.slicer.parent, env=environment_variables)
        client = connect_application(process, settings["startup_timeout"])
        sampler = Sampler(process.pid)
        for case in cases:
            if case['name'] in preflight_errors:
                batch_failed = True
                runs.append(dict(case=case['name'], round=1, status='skipped',
                                 error=preflight_errors[case['name']], settings=settings, plate=case.get('plate', 1)))
                write_reports(args.work_dir, rows, runs, comparisons)
                common.write_json(args.work_dir / 'skipped.json', [r for r in runs if r['status'] != 'completed'])
                print(f"跳过 {case['name']}：{preflight_errors[case['name']]}", flush=True)
                continue
            if restart_needed:
                # Only stop the process created by this runner. Never attach to another GUI.
                if sampler:
                    sampler.close()
                    sampler = None
                if client:
                    client.close()
                    client = None
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=15)
                print("正在重新启动专用测试程序，继续下一个模型……", flush=True)
                process = subprocess.Popen([str(args.slicer), "test#157369"], cwd=args.slicer.parent, env=environment_variables)
                client = connect_application(process, settings["startup_timeout"])
                sampler = Sampler(process.pid)
                restart_needed = False
            case_failed = False
            model = inputs[case["name"]]["path"]
            for number in range(1, settings["count"] + 1):
                current, run = run_round(client, sampler, case, model, number, args.work_dir, settings, process.pid)
                run["input_sha256"] = inputs[case["name"]]["sha256"]
                common.write_json(args.work_dir / case["name"] / f"run-{number:02d}" / "run.json", run)
                rows.extend(current)
                runs.append(run)
                write_reports(args.work_dir, rows, runs, comparisons)
                print(f"{case['name']} {number}/{settings['count']}: {run['status']}", flush=True)
                if run["status"] != "completed":
                    print(f"失败原因：{run.get('error', '未返回具体错误')}", flush=True)
                    if run["status"] == "interrupted":
                        return 1  # Explicit user cancellation must stop the batch.
                    batch_failed = case_failed = restart_needed = True
                    common.write_json(args.work_dir / 'skipped.json', [r for r in runs if r['status'] != 'completed'])
                    print(f"已跳过 {case['name']} 的剩余轮次，继续后续模型。", flush=True)
                    break
            if case_failed:
                continue
            if args.mode != 'collect':
                name = case['name']
                case_rows = [r for r in rows if r['case'] == name]
                case_runs = [r for r in runs if r['case'] == name]
                try:
                    report = baseline.make_report(contexts[name], rules[name], case_rows, case_runs, build)
                    common.write_json(args.work_dir / name / 'resource-measurement.json', report)
                    if args.mode == 'record':
                        pending_baselines[name] = report
                    else:
                        comparisons[name] = baseline.compare(reference[name], report)
                        write_reports(args.work_dir, rows, runs, comparisons)
                except ValueError as error:
                    batch_failed = True
                    comparisons[name] = {'status': 'failed', 'error': str(error)}
                    print(f"{name} 无法进行基线处理：{error}；继续采集后续模型。", flush=True)
        # Only complete cases enter pending_baselines. Failure of another case
        # must not discard a successful case's independently validated baseline.
        if args.mode == 'record':
            for name, report in pending_baselines.items():
                try:
                    baseline.save(baseline.baseline_path(baseline_dir, name), report)
                    comparisons[name] = {'status': 'recorded'}
                except OSError as error:
                    batch_failed = True
                    comparisons[name] = {'status': 'failed', 'error': str(error)}
                    print(f'{name} 基线保存失败：{error}；继续保存其他已完成模型。', flush=True)
        write_reports(args.work_dir, rows, runs, comparisons)
        skipped = [{'case': r['case'], 'round': r['round'], 'error': r.get('error', '')}
                   for r in runs if r['status'] != 'completed']
        common.write_json(args.work_dir / 'skipped.json', skipped)
        if batch_failed:
            print("本批已执行完可测试的模型；失败模型不更新基线，其他完整模型正常记录或比较。跳过原因见 skipped.json 和各轮 run.json。", flush=True)
        return 1 if batch_failed or (comparisons and any(c['status'] == 'regressed' for c in comparisons.values())) else 0
    except (OSError, RuntimeError, ValueError, KeyError, TypeError, subprocess.SubprocessError, KeyboardInterrupt) as error:
        common.write_json(args.work_dir / "error.json", {"error": str(error), "pid": process.pid if process else None})
        print(f"GUI resource test failed: {error}", file=sys.stderr)
        return 1
    finally:
        if sampler:
            sampler.close()
        if client:
            client.close()
        print(f"Report directory: {args.work_dir}")
        location = args.work_dir / 'report-location.json'
        if location.is_file():
            print(f"Excel：{args.work_dir / common.read_json(location)['excel']}")
        if process and process.poll() is None:
            print(f"GUI PID {process.pid} left open for inspection. Close it before starting another test.")
