# Keep this trusted shader exporter alive until its own isolated native child exits.
[CmdletBinding()]
param([Parameter(Mandatory = $true)][string]$RequestPath)
$ErrorActionPreference = 'Stop'
$request = Get-Content -LiteralPath $RequestPath -Raw | ConvertFrom-Json
if ($request.schema_version -ne 1) { throw 'Unsupported camera capture request.' }
if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT) { throw 'Windows native Job counters required.' }
$sourceDirectory = [IO.Path]::GetFullPath($request.source_root)
$runDirectory = [IO.Path]::GetFullPath($request.output_dir)
$executable = [IO.Path]::GetFullPath($request.executable)
$workingDirectory = [IO.Path]::GetFullPath($request.working_directory)
$measurementPath = Join-Path $runDirectory 'measurement.json'
$result = [ordered]@{ schema_version = 1; status = 'incomplete'; wrapper_pid = $PID;
    request = [IO.Path]::GetFullPath($RequestPath); native_command = $null;
    started_utc = $null; finished_utc = $null; measurement = $null; error = $null }
try {
    if (Test-Path -LiteralPath $measurementPath) { throw 'Refusing to overwrite a native measurement.' }
    if (@(Get-Process CrealityPrint -ErrorAction SilentlyContinue).Count -ne 0) {
        throw 'A production GUI is running; the probe will not share GPU resources.'
    }
    $helper = Join-Path $sourceDirectory 'tests/gpu_surface_paint/RegressionProcessRunner.ps1'
    $helperTokens = $null
    $helperErrors = $null
    $helperAst = [System.Management.Automation.Language.Parser]::ParseFile($helper, [ref]$helperTokens, [ref]$helperErrors)
    if ($helperErrors.Count -ne 0) { throw ('Native runner helper parse failed: ' + ($helperErrors | Out-String)) }
    . $helperAst.GetScriptBlock()
    $shaderSource = Join-Path $sourceDirectory 'resources/shaders'
    $resourceSource = Join-Path $sourceDirectory 'resources'
    $resourceStage = Join-Path $runDirectory 'shader-resources'
    if (Test-Path -LiteralPath $resourceStage) { throw 'Refusing to reuse a staged shader tree.' }
    $shaderStage = [IO.Path]::GetFullPath((Join-Path $resourceStage 'shaders'))
    $shaderFiles = @(Get-ChildItem -LiteralPath $shaderSource -File -Recurse)
    if ($shaderFiles.Count -ne 108) { throw "Expected 108 source shader files, got $($shaderFiles.Count)." }
    $expected = @{}
    foreach ($property in $request.shader_manifest.PSObject.Properties) {
        $expected[$property.Name.Replace('\', '/')] = [string]$property.Value
    }
    if ($expected.Count -ne 108) { throw 'Provenance must pin all 108 shader files.' }
    $files = [Collections.Generic.List[object]]::new()
    $hashAlgorithm = [Security.Cryptography.SHA256]::Create()
    try {
        foreach ($file in $shaderFiles) {
            $relative = $file.FullName.Substring($shaderSource.Length).TrimStart([char[]]'\/')
            $key = $relative.Replace('\', '/')
            $destination = [IO.Path]::GetFullPath((Join-Path $shaderStage $relative))
            if (-not $destination.StartsWith($shaderStage + [IO.Path]::DirectorySeparatorChar,
                    [StringComparison]::OrdinalIgnoreCase)) { throw 'Shader target escaped its staging directory.' }
            $contents = [IO.File]::ReadAllBytes($file.FullName)
            $digest = [BitConverter]::ToString($hashAlgorithm.ComputeHash($contents)).Replace('-', '').ToLowerInvariant()
            if (-not $expected.ContainsKey($key) -or $expected[$key] -ne $digest) {
                throw "Source shader differs from the accepted build provenance: $relative"
            }
            New-Item -ItemType Directory -Path ([IO.Path]::GetDirectoryName($destination)) -Force | Out-Null
            $temporary = $destination + '.plaintext-fixture'
            [IO.File]::WriteAllBytes($temporary, $contents)
            Move-Item -LiteralPath $temporary -Destination $destination
            $stagedDigest = [BitConverter]::ToString($hashAlgorithm.ComputeHash(
                [IO.File]::ReadAllBytes($destination))).Replace('-', '').ToLowerInvariant()
            if ($stagedDigest -ne $digest) { throw "Staged shader changed readable bytes: $relative" }
            $files.Add([pscustomobject]@{ relative_path = $key; bytes = $contents.Length;
                source_readable_sha256 = $digest; staged_readable_sha256 = $stagedDigest })
        }
    } finally { $hashAlgorithm.Dispose() }
    # Runtime resources are read through source directory references. No large
    # resource tree is copied and neither the native probe nor wrapper writes it.
    $references = [Collections.Generic.List[object]]::new()
    foreach ($item in Get-ChildItem -LiteralPath $resourceSource -Force) {
        if ($item.Name -eq 'shaders') { continue }
        $reference = [IO.Path]::GetFullPath((Join-Path $resourceStage $item.Name))
        if (-not $reference.StartsWith([IO.Path]::GetFullPath($resourceStage) + [IO.Path]::DirectorySeparatorChar,
                [StringComparison]::OrdinalIgnoreCase)) { throw 'Resource reference escaped its staging directory.' }
        if ($item.PSIsContainer) {
            New-Item -ItemType Junction -Path $reference -Target $item.FullName | Out-Null
            $references.Add([pscustomobject]@{ name = $item.Name; mode = 'read_only_consumer_source_directory_junction';
                source = $item.FullName; target = $reference })
        } else {
            $temporary = $reference + '.plaintext-fixture'
            [IO.File]::WriteAllBytes($temporary, [IO.File]::ReadAllBytes($item.FullName))
            Move-Item -LiteralPath $temporary -Destination $reference
            $references.Add([pscustomobject]@{ name = $item.Name; mode = 'readable_file_copy'; source = $item.FullName })
        }
    }
    [ordered]@{ schema_version = 1; source = $shaderSource; destination = $shaderStage;
        files = @($files); non_shader_resource_references = @($references) } |
        ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $runDirectory 'shader-resource-manifest.json') -Encoding UTF8
    foreach ($setting in $request.environment_settings.PSObject.Properties) {
        [Environment]::SetEnvironmentVariable($setting.Name, [string]$setting.Value, 'Process')
    }
    if ($env:_NO_DEBUG_HEAP -ne '1') { throw 'The probe requires _NO_DEBUG_HEAP=1.' }
    $arguments = [string[]]@((Join-Path $resourceStage 'shaders/140'), '--actual-source-camera-only',
        '--metrics', (Join-Path $runDirectory 'result.metrics.json'))
    $result.native_command = @($executable) + @($arguments)
    $result.started_utc = [DateTimeOffset]::UtcNow.ToString('o')
    $result.measurement = [GpuPaintRegression.NativeRunner]::Run($executable, $arguments, $workingDirectory,
        (Join-Path $runDirectory 'console.log'), (Join-Path $runDirectory 'native.stderr.log'),
        ([int]$request.timeout_seconds * 1000), [int]$request.sample_interval_ms)
    $result.finished_utc = [DateTimeOffset]::UtcNow.ToString('o')
    $result.status = if ($result.measurement.TimedOut -or $result.measurement.ExitCode -ne 0) { 'failed' } else { 'completed' }
} catch {
    $result.error = $_.Exception.Message
    if (-not $result.finished_utc) { $result.finished_utc = [DateTimeOffset]::UtcNow.ToString('o') }
    Write-Error -Message $result.error -ErrorAction Continue
} finally {
    $result | ConvertTo-Json -Depth 12 | Set-Content -LiteralPath $measurementPath -Encoding UTF8
}
if ($result.status -eq 'completed') { exit 0 }
exit 1
