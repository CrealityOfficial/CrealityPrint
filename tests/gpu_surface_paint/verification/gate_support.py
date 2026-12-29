"""Shared, standard-library helpers for the GPU paint acceptance runner."""
from __future__ import annotations

import contextlib
import ctypes
import datetime as dt
import hashlib
import json
import os
from pathlib import Path
import subprocess
import time


def utc_now():
    return dt.datetime.now(dt.timezone.utc).isoformat()


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for chunk in iter(lambda: stream.read(4 * 1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def write_json(path, value):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + '.temporary')
    temporary.write_text(json.dumps(value, indent=2, ensure_ascii=False, allow_nan=False) + '\n', encoding='utf-8')
    temporary.replace(path)


def read_json(path):
    def unique_pairs(pairs):
        result = {}
        for key, value in pairs:
            if key in result:
                raise ValueError(f'Duplicate JSON key: {key}')
            result[key] = value
        return result
    return json.loads(Path(path).read_text(encoding='utf-8-sig'), object_pairs_hook=unique_pairs,
                      parse_constant=lambda value: (_ for _ in ()).throw(ValueError(value)))


def source_manifest(root):
    root = Path(root)
    result = subprocess.run(['git', 'ls-files', '--cached', '--others', '--exclude-standard', '-z', '--',
                             'src', 'tests', 'cmake', 'resources/shaders', 'resources/profiles', 'CMakeLists.txt',
                             'CMakePresets.json', 'AGENTS.md', 'Jenkinsfile.gpu-paint',
                             'tools/gpu_surface_paint', 'Jenkinsfile.gpu-paint-cross-platform',
                             '.github/workflows/gpu-paint-regression.yml'],
                            cwd=root, capture_output=True, check=True)
    paths = {name.decode('utf-8') for name in result.stdout.split(b'\0') if name}
    return {name: sha256(root / name) for name in sorted(paths)
            if '__pycache__' not in Path(name).parts and (root / name).is_file()}


def manifest_digest(manifest):
    return hashlib.sha256(json.dumps(manifest, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def changed_inputs(before, after):
    return sorted(name for name in before.keys() | after.keys() if before.get(name) != after.get(name))


def paint_environment():
    """Isolate child diagnostics without changing the user's process or settings."""
    env = os.environ.copy()
    removed = sorted(key for key in env if key.upper().startswith('CREALITY_') and 'PAINT' in key.upper())
    for key in removed:
        del env[key]
    env.update(_NO_DEBUG_HEAP='1', PYTHONDONTWRITEBYTECODE='1')
    return env, removed


def powershell_script(path, arguments=()):
    def quote(value):
        return "'" + str(value).replace("'", "''") + "'"
    # ParseFile preserves automatic $PSScriptRoot/$PSCommandPath for nested
    # helpers. No machine or process execution-policy setting is changed.
    command = ('$parseErrors=$null; $tokens=$null; $ast=[System.Management.Automation.Language.Parser]::ParseFile('
               + quote(Path(path).resolve()) + ',[ref]$tokens,[ref]$parseErrors); '
               + 'if ($parseErrors.Count) { throw ($parseErrors | Out-String) }; & $ast.GetScriptBlock()')
    command += ''.join(' ' + (str(value) if str(value).startswith('-') else quote(value)) for value in arguments)
    return ['powershell.exe', '-NoLogo', '-NoProfile', '-Command', command]


def run_logged(command, cwd, env, directory, name, timeout=None):
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=True)
    stdout, stderr = directory / (name + '.stdout.log'), directory / (name + '.stderr.log')
    started = utc_now()
    timer = time.monotonic()
    with stdout.open('xb') as output, stderr.open('xb') as error:
        process = subprocess.Popen([str(arg) for arg in command], cwd=cwd, env=env,
                                   stdout=output, stderr=error,
                                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)
        timed_out = False
        try:
            code = process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            # This process was created by this runner. No existing GUI is targeted.
            timed_out = True
            process.terminate()
            code = process.wait(timeout=30)
    return {'command': [str(arg) for arg in command], 'cwd': str(cwd), 'pid': process.pid,
            'started_utc': started, 'finished_utc': utc_now(), 'elapsed_ms': (time.monotonic() - timer) * 1000,
            'exit_code': code, 'timed_out': timed_out, 'stdout': str(stdout), 'stderr': str(stderr),
            'stdout_sha256': sha256(stdout), 'stderr_sha256': sha256(stderr)}


def active_gui_processes():
    if os.name != 'nt':
        raise RuntimeError('The current production acceptance runner requires Windows.')
    command = ['powershell.exe', '-NoProfile', '-Command',
               '@(Get-Process CrealityPrint -ErrorAction SilentlyContinue | Select-Object Id,Path) | ConvertTo-Json -Compress']
    output = subprocess.run(command, capture_output=True, text=True, check=True).stdout.strip()
    if not output:
        return []
    value = json.loads(output)
    return value if isinstance(value, list) else [value]


@contextlib.contextmanager
def gpu_exclusive():
    """Coordinate independent workspaces and CI jobs on this Windows machine."""
    if os.name != 'nt':
        raise RuntimeError('Windows GPU acceptance is not available on this platform.')
    api = ctypes.WinDLL('kernel32', use_last_error=True)
    api.CreateMutexW.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_wchar_p]
    api.CreateMutexW.restype = ctypes.c_void_p
    api.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    api.WaitForSingleObject.restype = ctypes.c_uint32
    api.ReleaseMutex.argtypes = [ctypes.c_void_p]
    api.CloseHandle.argtypes = [ctypes.c_void_p]
    handle = api.CreateMutexW(None, False, r'Global\CrealityPrintGpuPaintVerification')
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    acquired = False
    try:
        waited = api.WaitForSingleObject(handle, 0)
        if waited not in (0, 0x80):
            raise RuntimeError('Another GPU paint acceptance job owns the GPU resource.')
        acquired = True
        yield
    finally:
        if acquired:
            api.ReleaseMutex(handle)
        api.CloseHandle(handle)
