"""Resource-only baselines. Never read or update G-code/module/performance baselines."""
import json
import math
import os
import platform
import subprocess
import tempfile
from pathlib import Path

import common

SCHEMA = 4
METRICS = tuple(f'{m}_mean' for m in ('cpu_pct', 'working_set_mib', 'gpu_pct'))
DEFAULT_RULES = {
    key: {'relative': .05, 'absolute': 64. if key == 'working_set_mib_mean' else 0.,
          'direction': 'increase'} for key in METRICS
}


def mean_components(rows, prefix):
    pairs = [(r.get(prefix + '_mean'), r.get(prefix + '_weight_seconds', r.get(prefix + '_n', 0)))
             for r in rows]
    pairs = [(v, w) for v, w in pairs if all(isinstance(x, (float, int)) and
             not isinstance(x, bool) and math.isfinite(x) for x in (v, w)) and v >= 0 and w > 0]
    return [v for v, _ in pairs], [w for _, w in pairs]


def weighted_mean(rows, prefix):
    values, weights = mean_components(rows, prefix)
    return sum(v*w for v,w in zip(values,weights))/sum(weights) if weights else None



def rules_for(case):
    config = case.get('resource', {})
    if not isinstance(config, dict) or set(config) - {'metrics'}:
        raise ValueError('resource 只支持 metrics 配置')
    rules = config.get('metrics', DEFAULT_RULES)
    if not isinstance(rules, dict) or not rules:
        raise ValueError('resource.metrics 必须包含至少一个比较指标')
    result = {}
    for key, rule in rules.items():
        if key not in METRICS or not isinstance(rule, dict) or set(rule) - {'relative', 'absolute', 'direction'}:
            raise ValueError(f'无效资源比较指标或阈值：{key}')
        item = {'relative': rule.get('relative', .05), 'absolute': rule.get('absolute', 0.),
                'direction': rule.get('direction', 'increase')}
        for field in ('relative', 'absolute'):
            value = item[field]
            if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or value < 0:
                raise ValueError(f'{key}.{field} 必须是非负有限数值')
        if item['direction'] not in ('increase', 'decrease', 'both'):
            raise ValueError(f'{key}.direction 无效')
        result[key] = item
    return result


def environment_info():
    # Once per batch, outside measured slicing windows. Fail rather than invent GPU identity.
    command = ('[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new(); Get-CimInstance Win32_VideoController | '
               'Select-Object PNPDeviceID,Name,DriverVersion | ConvertTo-Json -Compress')
    try:
        data = subprocess.run(['powershell.exe', '-NoProfile', '-NonInteractive', '-Command', command],
                              capture_output=True, timeout=30, check=True)
    except subprocess.SubprocessError as error:
        raise ValueError('无法读取机器和显卡驱动信息，不能建立或比较资源基线') from error
    decoded = data.stdout.decode('utf-8-sig').strip()
    adapters = json.loads(decoded) if decoded else []
    if isinstance(adapters, dict):
        adapters = [adapters]
    return {'host': platform.node(), 'os': platform.platform(), 'processor': platform.processor(),
            'logical_cpu_count': os.cpu_count(),
            'gpu': sorted(adapters, key=lambda x: str(x.get('PNPDeviceID')))}


def context(case, input_sha256, settings, environment, build, batch_inputs):
    return {'case': case['name'], 'input_sha256': input_sha256, 'plate': case.get('plate', 1),
            'args': case.get('args', []), 'count': settings['count'],
            'interval_ms': settings['interval_ms'], 'measurement': 'legacy_python_roundtrip_v1',
            'configuration_source': 'project_file_only_external_presets_not_verified',
            'preparation': 'reload_same_project_same_process', 'environment': environment,
            'statistics': 'duration_weighted_window_samples_v1', 'batch_inputs': batch_inputs}


def baseline_path(directory, name):
    return Path(directory) / f'{name}.resource-baseline.json'


def make_report(ctx, rules, rows, runs, build):
    expected = set(range(1, ctx['count'] + 1))
    if (len(runs) != ctx['count'] or {r['round'] for r in runs} != expected or
            any(r['status'] != 'completed' for r in runs) or
            len(rows) != ctx['count'] or {r['round'] for r in rows} != expected):
        raise ValueError('资源基线需要全部轮次成功，且每轮只有一份完整统计')
    configs = {r.get("project_configuration_sha256") for r in runs}
    if len(configs) != 1 or not all(isinstance(v, str) and len(v) == 64 for v in configs):
        raise ValueError("轮次之间的项目文件不同或缺少项目指纹")
    metrics = {}
    for key in METRICS:
        values, weights = mean_components(rows, key[:-5])
        metrics[key] = ({'samples': values, 'weights': weights,
                         'mean': weighted_mean(rows, key[:-5])}
                        if len(values) == ctx['count'] else None)
    unavailable = [key for key in rules if metrics[key] is None]
    if unavailable:
        raise ValueError('比较指标缺少有效数据：' + ', '.join(unavailable))
    return {'schema': SCHEMA, 'kind': 'gui_resource', 'context': ctx, 'rules': rules,
            'build': build, 'metrics': metrics, 'project_configuration_sha256': next(iter(configs))}


def load(path):
    value = common.read_json(path)
    if (not isinstance(value, dict) or value.get('schema') != SCHEMA or
            value.get('kind') != 'gui_resource' or not isinstance(value.get('context'), dict) or
            not isinstance(value.get('metrics'), dict)):
        raise ValueError(f'资源基线格式或统计口径不同，请用同一套脚本重新记录参考版本：{path}')
    digest = value.get('project_configuration_sha256')
    if not isinstance(digest, str) or len(digest) != 64:
        raise ValueError('资源基线缺少项目配置指纹')
    checked_rules = rules_for({'resource': {'metrics': value.get('rules')}})
    for key in METRICS:
        metric = value['metrics'].get(key)
        if metric is None and key not in checked_rules:
            continue
        if not isinstance(metric, dict):
            raise ValueError(f'基线缺少指标：{key}')
        samples = metric.get('samples')
        mean = metric.get('mean')
        weights = metric.get('weights')
        if (not isinstance(samples, list) or not samples or
                len(samples) != value['context'].get('count') or
                any(isinstance(v, bool) or not isinstance(v, (float, int)) or not math.isfinite(v) or v < 0 for v in samples) or
                not isinstance(weights, list) or len(weights) != len(samples) or
                any(isinstance(w, bool) or not isinstance(w, (int, float)) or not math.isfinite(w) or w <= 0 for w in weights) or
                isinstance(mean, bool) or not isinstance(mean, (float, int)) or
                not math.isfinite(mean) or mean != sum(v*w for v,w in zip(samples,weights))/sum(weights)):
            raise ValueError(f'基线指标损坏：{key}')
    return value


def check_context(baseline, ctx, rules):
    differences = [f'测试条件不同：{key}' for key in sorted(set(ctx) | set(baseline['context']))
                   if baseline['context'].get(key) != ctx.get(key)]
    if baseline['rules'] != rules:
        differences.append('资源比较指标或阈值不同；不能在比较时静默放宽基线')
    if differences:
        raise ValueError('；'.join(differences))


def compare(baseline, actual):
    check_context(baseline, actual['context'], actual['rules'])
    if baseline['project_configuration_sha256'] != actual['project_configuration_sha256']:
        raise ValueError('测试条件不同：项目配置文件已变化，不能判定资源退化')
    comparisons = []
    for key, rule in actual['rules'].items():
        reference = baseline['metrics'][key]['mean']
        current = actual['metrics'][key]['mean']
        delta = current - reference
        allowed = max(rule['absolute'], abs(reference) * rule['relative'])
        change = delta if rule['direction'] == 'increase' else -delta if rule['direction'] == 'decrease' else abs(delta)
        comparisons.append({'metric': key, 'baseline': reference, 'current': current,
                            'delta': delta, 'allowed': allowed, 'passed': change <= allowed})
    observations = []
    for key in METRICS:
        if key in actual['rules']:
            continue
        def value(report):
            metric = report['metrics'].get(key)
            if metric is None:
                return None
            return metric['mean']
        observations.append({'metric': key, 'baseline': value(baseline),
                             'current': value(actual), 'passed': None})
    return {'status': 'passed' if all(c['passed'] for c in comparisons) else 'regressed',
            'comparisons': comparisons, 'observations': observations}



def save(path, report):
    path = Path(path)
    if not path.name.endswith('.resource-baseline.json'):
        raise ValueError('只能写入独立的资源基线文件')
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, temp = tempfile.mkstemp(dir=path.parent, suffix='.tmp')
    try:
        with os.fdopen(fd, 'w', encoding='utf-8') as output:
            json.dump(report, output, ensure_ascii=False, indent=2, allow_nan=False)
            output.write('\n')
        os.replace(temp, path)
    finally:
        Path(temp).unlink(missing_ok=True)
