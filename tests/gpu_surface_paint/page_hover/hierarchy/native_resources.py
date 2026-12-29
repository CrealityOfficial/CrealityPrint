"""Stage readable native shaders without copying the remaining resource tree."""
import hashlib
import json
import os
from pathlib import Path
import stat
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'verification'))
from gate_support import paint_environment, sha256


def stage_resources(source_resources, destination):
    source, destination = Path(source_resources).resolve(), Path(destination).resolve()
    if not (source/'shaders').is_dir() or destination.is_relative_to(source):
        raise ValueError('resource source must contain shaders; destination must be outside the source')
    destination.mkdir(parents=True, exist_ok=False)
    bindings, links = {}, []

    def copy_readable(path, target, bind_source=False):
        contents = path.read_bytes()
        digest = hashlib.sha256(contents).hexdigest()
        target.parent.mkdir(parents=True, exist_ok=True)
        temporary = target.with_name(target.name+'.plaintext-fixture')
        temporary.write_bytes(contents)
        temporary.replace(target)
        if sha256(target) != digest:
            raise RuntimeError('staged readable resource bytes differ: '+str(path))
        bindings[str(target)] = digest
        if bind_source:
            bindings[str(path)] = digest

    pending = [source/'shaders']
    while pending:
        directory = pending.pop()
        for path in sorted(directory.iterdir()):
            if path.is_symlink() or getattr(path.lstat(), 'st_file_attributes', 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
                raise RuntimeError('shader staging refuses to traverse a resource link: '+str(path))
            if path.is_dir():
                pending.append(path)
            elif path.is_file():
                copy_readable(path, destination/path.relative_to(source))
    for path in sorted(source.iterdir()):
        if path.name == 'shaders':
            continue
        if path.is_dir():
            links.append(dict(link=str(destination/path.name), target=str(path)))
        elif path.is_file():
            copy_readable(path, destination/path.name, bind_source=True)
    if links:
        if os.name != 'nt':
            raise RuntimeError('native resource directory junctions require Windows')
        env, _ = paint_environment()
        # Paths cross the process boundary as JSON data, never as shell source.
        env['GPU_FILL_RESOURCE_LINKS_JSON'] = json.dumps(links)
        script = ("$ErrorActionPreference='Stop'; "
                  "$pairs=ConvertFrom-Json -InputObject $env:GPU_FILL_RESOURCE_LINKS_JSON; "
                  "foreach($pair in @($pairs)) { "
                  "New-Item -ItemType Junction -Path $pair.link "
                  "-Target ([System.Management.Automation.WildcardPattern]::Escape($pair.target)) | Out-Null }")
        result = subprocess.run(['powershell.exe', '-NoLogo', '-NoProfile', '-Command', script],
            cwd=destination, env=env, capture_output=True, text=True, timeout=30,
            creationflags=subprocess.CREATE_NO_WINDOW)
        if result.returncode:
            raise RuntimeError('resource directory junction staging failed: '+result.stderr.strip())
    return bindings
