# Run the registered GPU paint suite in isolation and retain timing, process
# memory and diagnostic output. Windows job counters include even very short
# tests; memory is process commit/working set, never an estimate of GPU VRAM.
[CmdletBinding()]
param(
    [string]$BuildDirectory = (Join-Path $PSScriptRoot '../../out/vscode-win-release/build'),
    [string]$Configuration = 'Release',
    [string]$OutputDirectory = '',
    [string]$TestRegex = '^gpu_paint_',
    [switch]$SkipBuild,
    [string]$ExternalBuildLog = '',
    [switch]$StageShaderResources,
    [switch]$IsolateHeightCompactRecipeData,
    [ValidateRange(1, 86400)][int]$TimeoutSeconds = 300,
    [ValidateRange(1, 1000)][int]$SampleIntervalMs = 10
)

function Get-GpuPaintHeightCompactRecipeDataCommand {
    param([bool]$Enabled, [string]$TestRegex, [object[]]$Tests, [string[]]$ExpectedNames,
        [string]$SourceDirectory, [string]$BuildDirectory, [string]$Configuration, [string]$OutputDirectory)
    if (-not $Enabled) { return $null }
    $testName = 'gpu_paint_height_compact_recipe_gl'
    $heightTests = @($Tests | Where-Object { $_.name -ceq $testName })
    $expectedHeight = @($ExpectedNames | Where-Object { $_ -ceq $testName })
    if ($heightTests.Count -ne 1 -or $expectedHeight.Count -ne 1 -or $testName -notmatch $TestRegex) {
        throw 'Fresh height data requires exactly one registered and source-selected height compact recipe test.'
    }
    [string[]]$command = @($heightTests[0].command)
    if ($Configuration -cne 'Release' -or $command.Count -ne 3) {
        throw 'Fresh height data requires the Release command with exactly three arguments.'
    }
    foreach ($path in @($SourceDirectory, $BuildDirectory, $OutputDirectory) + $command) {
        if (-not [IO.Path]::IsPathRooted($path)) { throw 'Fresh height data requires absolute paths.' }
    }
    $source = [IO.Path]::GetFullPath($SourceDirectory).TrimEnd([char[]]'\/')
    $build = [IO.Path]::GetFullPath($BuildDirectory).TrimEnd([char[]]'\/')
    $output = [IO.Path]::GetFullPath($OutputDirectory).TrimEnd([char[]]'\/')
    $workspaceOut = (Join-Path $source 'out') + [IO.Path]::DirectorySeparatorChar
    if (-not $build.StartsWith($workspaceOut, [StringComparison]::OrdinalIgnoreCase) -or
        -not $output.StartsWith($workspaceOut, [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Fresh height data must stay within this workspace out directory.'
    }
    $expectedExe = Join-Path $build 'tests/gpu_surface_paint/Release/gpu_paint_height_compact_recipe_gl_tests.exe'
    $registeredData = Join-Path $build 'tests/gpu_surface_paint/height_compact_recipe_app_data/Release'
    if ($output.Equals($registeredData, [StringComparison]::OrdinalIgnoreCase) -or
        $output.StartsWith($registeredData + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Fresh height data output must not modify the registered data tree.'
    }
    $expectedArguments = @($expectedExe, (Join-Path $source 'resources'), $registeredData)
    for ($index = 0; $index -lt 3; ++$index) {
        if (-not [IO.Path]::GetFullPath($command[$index]).TrimEnd([char[]]'\/').Equals(
                $expectedArguments[$index], [StringComparison]::OrdinalIgnoreCase)) {
            throw 'Fresh height data refuses an unrecognized registered command path.'
        }
    }
    for ($parent = $output; $parent.Length -ge $source.Length; $parent = [IO.Path]::GetDirectoryName($parent)) {
        if ((Test-Path -LiteralPath $parent) -and
            ((Get-Item -Force -LiteralPath $parent).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw 'Fresh height data refuses a reparse-point output ancestor.'
        }
        if ($parent.Equals($source, [StringComparison]::OrdinalIgnoreCase)) { break }
    }
    $isolatedData = Join-Path $output 'height-compact-recipe-app-data'
    if (Test-Path -LiteralPath $isolatedData) { throw 'Fresh height data target must not exist.' }
    [string[]]$effectiveCommand = $command.Clone()
    $effectiveCommand[2] = $isolatedData
    return [pscustomobject]@{ original_command = $command; effective_command = $effectiveCommand;
        registered_data_directory = $registeredData; isolated_data_directory = $isolatedData }
}

$ErrorActionPreference = 'Stop'
$profileLedgerPath = Join-Path $PSScriptRoot 'ProfileBufferLedger.ps1'
$profileLedgerTokens = $null
$profileLedgerErrors = $null
$profileLedgerAst = [System.Management.Automation.Language.Parser]::ParseFile($profileLedgerPath, [ref]$profileLedgerTokens, [ref]$profileLedgerErrors)
if ($profileLedgerErrors.Count -ne 0) { throw ('ProfileBufferLedger helper parse failed: ' + ($profileLedgerErrors | Out-String)) }
. $profileLedgerAst.GetScriptBlock()
if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT) {
    throw 'This runner uses Windows job memory counters. Use CTest directly on other platforms.'
}
$BuildDirectory = (Resolve-Path -LiteralPath $BuildDirectory).Path
$sourceDirectory = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
if (-not $OutputDirectory) {
    $OutputDirectory = Join-Path $sourceDirectory ('out/gpu-paint-regression/' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
}
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if ($IsolateHeightCompactRecipeData) {
    if ($Configuration -cne 'Release') {
        throw 'Fresh height data requires Release configuration.'
    }
    $workspaceOut = (Join-Path $sourceDirectory 'out') + [IO.Path]::DirectorySeparatorChar
    if (-not $OutputDirectory.StartsWith($workspaceOut, [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Fresh height data output must stay within this workspace out directory.'
    }
    $registeredData = Join-Path $BuildDirectory 'tests/gpu_surface_paint/height_compact_recipe_app_data/Release'
    $normalizedOutput = $OutputDirectory.TrimEnd([char[]]'\/')
    if ($normalizedOutput.Equals($registeredData, [StringComparison]::OrdinalIgnoreCase) -or
        $normalizedOutput.StartsWith($registeredData + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Fresh height data output must not modify the registered data tree.'
    }
    for ($parent = $OutputDirectory; $parent.Length -ge $sourceDirectory.Length; $parent = [IO.Path]::GetDirectoryName($parent)) {
        if ((Test-Path -LiteralPath $parent) -and
            ((Get-Item -Force -LiteralPath $parent).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw 'Fresh height data refuses a reparse-point output ancestor.'
        }
        if ($parent.Equals($sourceDirectory, [StringComparison]::OrdinalIgnoreCase)) { break }
    }
    if (Test-Path -LiteralPath $OutputDirectory) { throw 'Fresh height data requires a new output directory.' }
}
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null

$nativeRunnerPath = Join-Path $PSScriptRoot 'RegressionProcessRunner.ps1'
$nativeRunnerTokens = $null
$nativeRunnerErrors = $null
$nativeRunnerAst = [System.Management.Automation.Language.Parser]::ParseFile($nativeRunnerPath, [ref]$nativeRunnerTokens, [ref]$nativeRunnerErrors)
if ($nativeRunnerErrors.Count -ne 0) { throw ('RegressionProcessRunner helper parse failed: ' + ($nativeRunnerErrors | Out-String)) }
. $nativeRunnerAst.GetScriptBlock()

$buildReport = [ordered]@{ skipped = [bool]$SkipBuild; status = 'skipped'; exit_code = $null }
$buildSucceeded = [bool]$SkipBuild
if ($ExternalBuildLog) {
    $buildReport.external_log = (Resolve-Path -LiteralPath $ExternalBuildLog).Path
}
if (-not $SkipBuild) {
    $buildReport.stdout = Join-Path $OutputDirectory 'build.stdout.log'
    $buildReport.stderr = Join-Path $OutputDirectory 'build.stderr.log'
    $buildReport.command = @('cmake', '--build', $BuildDirectory, '--config', $Configuration,
        '--target', 'gpu_paint_regression_tests', '--parallel', '2', '--', '/p:CL_MPCount=3', '/nodeReuse:false')
    try {
        $cmakePath = (Get-Command cmake -CommandType Application).Source
        Write-Host 'Building the GPU paint regression suite before executing tests...'
        $buildMeasurement = [GpuPaintRegression.NativeRunner]::Run($cmakePath,
            [string[]]@($buildReport.command | Select-Object -Skip 1), $BuildDirectory,
            $buildReport.stdout, $buildReport.stderr, 86400000, 50)
        $buildReport.exit_code = $buildMeasurement.ExitCode
        $buildReport.elapsed_ms = [Math]::Round($buildMeasurement.DurationMs, 3)
        $buildSucceeded = -not $buildMeasurement.TimedOut -and $buildMeasurement.ExitCode -eq 0
        $buildReport.status = if ($buildSucceeded) { 'passed' } else { 'failed' }
    } catch {
        $buildReport.status = 'failed'
        $buildReport.reason = $_.Exception.Message
    }
}

$shaderStageReport = [ordered]@{ enabled = [bool]$StageShaderResources }
if ($StageShaderResources -and $buildSucceeded) {
    # Some Windows workspaces transparently decrypt source files for trusted
    # tools but expose a 4096-byte encrypted envelope to newly built test exes.
    # Export exact readable bytes locally. A neutral temporary suffix prevents
    # extension-based write filtering from altering the test fixture payload.
    $shaderSourceRoot = [IO.Path]::GetFullPath((Join-Path $sourceDirectory 'resources/shaders'))
    $stagedResourceRoot = Join-Path $OutputDirectory 'shader-resources'
    $shaderStageRoot = [IO.Path]::GetFullPath((Join-Path $stagedResourceRoot 'shaders'))
    $shaderFiles = [Collections.Generic.List[object]]::new()
    $hashAlgorithm = [Security.Cryptography.SHA256]::Create()
    $stageTimer = [Diagnostics.Stopwatch]::StartNew()
    try {
        foreach ($shaderFile in Get-ChildItem -LiteralPath $shaderSourceRoot -File -Recurse) {
            $relative = $shaderFile.FullName.Substring($shaderSourceRoot.Length).TrimStart([char[]]'\/')
            $destination = [IO.Path]::GetFullPath((Join-Path $shaderStageRoot $relative))
            if (-not $destination.StartsWith($shaderStageRoot + [IO.Path]::DirectorySeparatorChar,
                    [StringComparison]::OrdinalIgnoreCase)) { throw 'Shader staging target escaped its fixture directory.' }
            New-Item -ItemType Directory -Path ([IO.Path]::GetDirectoryName($destination)) -Force | Out-Null
            $contents = [IO.File]::ReadAllBytes($shaderFile.FullName)
            $digest = [BitConverter]::ToString($hashAlgorithm.ComputeHash($contents)).Replace('-', '').ToLowerInvariant()
            $temporary = $destination + '.plaintext-fixture'
            [IO.File]::WriteAllBytes($temporary, $contents)
            Move-Item -LiteralPath $temporary -Destination $destination -Force
            $stagedDigest = [BitConverter]::ToString($hashAlgorithm.ComputeHash(
                [IO.File]::ReadAllBytes($destination))).Replace('-', '').ToLowerInvariant()
            if ($stagedDigest -ne $digest) { throw "Shader fixture copy changed readable bytes: $relative" }
            $shaderFiles.Add([pscustomobject]@{ relative_path = $relative; bytes = $contents.Length;
                source_readable_sha256 = $digest; staged_readable_sha256 = $stagedDigest })
        }
    } finally {
        $hashAlgorithm.Dispose()
        $stageTimer.Stop()
    }
    # The renderer integration starts wx without its GUI loop and still reads
    # ordinary application resources (notably profiles). The tests only read
    # these directories, so reference them without duplicating the asset tree.
    $resourceSourceRoot = Join-Path $sourceDirectory 'resources'
    $resourceReferences = [Collections.Generic.List[object]]::new()
    foreach ($resourceItem in Get-ChildItem -LiteralPath $resourceSourceRoot -Force) {
        if ($resourceItem.Name -eq 'shaders') { continue }
        $reference = [IO.Path]::GetFullPath((Join-Path $stagedResourceRoot $resourceItem.Name))
        if (-not $reference.StartsWith([IO.Path]::GetFullPath($stagedResourceRoot) + [IO.Path]::DirectorySeparatorChar,
                [StringComparison]::OrdinalIgnoreCase)) { throw 'Resource reference escaped its fixture directory.' }
        if ($resourceItem.PSIsContainer) {
            if (-not (Test-Path -LiteralPath $reference)) {
                New-Item -ItemType Junction -Path $reference -Target $resourceItem.FullName | Out-Null
            }
            $resourceReferences.Add([pscustomobject]@{ name = $resourceItem.Name;
                mode = 'source_directory_junction'; source = $resourceItem.FullName })
        } else {
            [IO.File]::WriteAllBytes($reference, [IO.File]::ReadAllBytes($resourceItem.FullName))
        }
    }
    $shaderManifestPath = Join-Path $OutputDirectory 'shader-resource-manifest.json'
    [ordered]@{ source = $shaderSourceRoot; destination = $shaderStageRoot;
        files = @($shaderFiles); non_shader_resource_references = @($resourceReferences) } |
        ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $shaderManifestPath -Encoding UTF8
    $shaderStageReport.manifest = $shaderManifestPath
    $shaderStageReport.resource_directory = $stagedResourceRoot
    $shaderStageReport.files = $shaderFiles.Count
    $shaderStageReport.elapsed_ms = [Math]::Round($stageTimer.Elapsed.TotalMilliseconds, 3)
}

$manifestPath = Join-Path $OutputDirectory 'ctest-manifest.json'
$discoveryError = Join-Path $OutputDirectory 'ctest-discovery.stderr.log'
$manifestText = (& ctest --test-dir $BuildDirectory -C $Configuration -R $TestRegex --show-only=json-v1 2> $discoveryError) -join "`n"
if ($LASTEXITCODE -ne 0) { throw "CTest discovery failed. See $discoveryError" }
$manifestText | Set-Content -LiteralPath $manifestPath -Encoding UTF8
$manifest = $manifestText | ConvertFrom-Json
$registeredTests = @($manifest.tests)
$expectedNames = @([regex]::Matches((Get-Content -LiteralPath (Join-Path $PSScriptRoot 'CMakeLists.txt') -Raw),
    'add_test\s*\(\s*NAME\s+(gpu_paint_[A-Za-z0-9_]+)') | ForEach-Object { $_.Groups[1].Value } | Where-Object { $_ -match $TestRegex })
$heightDataProjection = Get-GpuPaintHeightCompactRecipeDataCommand -Enabled ([bool]$IsolateHeightCompactRecipeData) `
    -TestRegex $TestRegex -Tests $registeredTests -ExpectedNames $expectedNames -SourceDirectory $sourceDirectory `
    -BuildDirectory $BuildDirectory -Configuration $Configuration -OutputDirectory $OutputDirectory
$results = [Collections.Generic.List[object]]::new()
$started = [DateTimeOffset]::Now
$suiteTimer = [Diagnostics.Stopwatch]::StartNew()

foreach ($name in $expectedNames) {
    if ($name -notin $registeredTests.name) {
        $results.Add([pscustomobject]@{ name = $name; status = 'not_configured'; reason = 'Source test is absent from CTest. Reconfigure; enable GPU_PAINT_ARCHIVE_GL_TESTS for the GL suite.' })
    }
}
foreach ($test in $registeredTests) {
    $command = [string[]]@($test.command)
    $isHeightDataProjection = $heightDataProjection -and $test.name -ceq 'gpu_paint_height_compact_recipe_gl'
    if ($isHeightDataProjection) { $command = [string[]]$heightDataProjection.effective_command.Clone() }
    $safeName = $test.name -replace '[^A-Za-z0-9_.-]', '_'
    $entry = [ordered]@{ name = $test.name; status = 'not_run'; command = $command }
    if ($isHeightDataProjection) {
        $entry.original_command = @($heightDataProjection.original_command)
        $entry.data_directory_override = [ordered]@{
            registered = $heightDataProjection.registered_data_directory
            isolated = $heightDataProjection.isolated_data_directory
        }
    }
    if ($StageShaderResources -and $buildSucceeded) {
        # Match the exact resource argument so additional modes registered for
        # the same GL executable receive the identical readable shader payload.
        if ($command.Length -gt 1) {
            $argumentPath = [IO.Path]::GetFullPath($command[1]).TrimEnd([char[]]'\\/')
            $sourceResources = [IO.Path]::GetFullPath((Join-Path $sourceDirectory 'resources'))
            $sourceShaders140 = [IO.Path]::GetFullPath((Join-Path $sourceResources 'shaders/140'))
            if ($argumentPath.Equals($sourceShaders140, [StringComparison]::OrdinalIgnoreCase)) {
                $entry.original_command = @($test.command)
                $command[1] = Join-Path $stagedResourceRoot 'shaders/140'
            } elseif ($argumentPath.Equals($sourceResources, [StringComparison]::OrdinalIgnoreCase)) {
                $entry.original_command = @($test.command)
                $command[1] = $stagedResourceRoot
            }
        }
    }
    $metricsOption = [Array]::IndexOf($command, '--metrics')
    if ($metricsOption -ge 0) {
        $entry.original_command = @($test.command)
        if ($metricsOption + 1 -lt $command.Length -and
                [Array]::LastIndexOf($command, '--metrics') -eq $metricsOption -and
                $command[$metricsOption + 1] -notlike '--*') {
            $entry.metrics_artifact = Join-Path $OutputDirectory "$safeName.metrics.json"
            $command[$metricsOption + 1] = $entry.metrics_artifact
        } else {
            $entry.metrics_configuration_error = 'The CTest command must provide exactly one --metrics output path.'
        }
    }
    $savedEnvironment = @{}
    try {
        if (-not $buildSucceeded) { throw 'Suite build failed; no test may run against stale binaries. See the build logs.' }
        if ($entry.metrics_configuration_error) { throw $entry.metrics_configuration_error }
        $properties = @{}
        foreach ($property in $test.properties) { $properties[$property.name] = $property.value }
        if ($properties['DISABLED']) { throw 'CTest marks this test disabled.' }
        # Do not silently bypass CTest assertions, fixtures or environment setup.
        $unsupported = @($properties.Keys | Where-Object {
            $_ -notin @('TIMEOUT', 'RUN_SERIAL', 'WORKING_DIRECTORY', 'LABELS', '_BACKTRACE_TRIPLES', 'DISABLED',
                'ENVIRONMENT', 'ENVIRONMENT_MODIFICATION')
        })
        if ($unsupported.Count) { throw ('Unsupported CTest execution properties: ' + ($unsupported -join ', ')) }
        if (-not $command -or -not (Test-Path -LiteralPath $command[0] -PathType Leaf)) {
            throw 'Test executable is missing. Build the current suite before running regression.'
        }
        $directory = $BuildDirectory
        if ($properties['WORKING_DIRECTORY']) { $directory = $properties['WORKING_DIRECTORY'] }
        $timeout = $TimeoutSeconds
        if ($properties['TIMEOUT']) { $timeout = [int][Math]::Ceiling([double]$properties['TIMEOUT']) }
        $entry.stdout = Join-Path $OutputDirectory "$safeName.stdout.log"
        $entry.stderr = Join-Path $OutputDirectory "$safeName.stderr.log"
        $entry.timeout_seconds = $timeout
        $entry.environment = @($properties['ENVIRONMENT'])
        for ($environmentIndex = 0; $environmentIndex -lt $entry.environment.Count; ++$environmentIndex) {
            if ($entry.environment[$environmentIndex] -like 'CREALITY_PAINT_PROFILE_FILE=*') {
                $entry.original_environment = @($properties['ENVIRONMENT'])
                $entry.profile_artifact = Join-Path $OutputDirectory "$safeName.profile.log"
                $entry.environment[$environmentIndex] = 'CREALITY_PAINT_PROFILE_FILE=' + $entry.profile_artifact
            }
        }
        foreach ($environmentItem in $entry.environment) {
            if (-not $environmentItem) { continue }
            $parts = $environmentItem -split '=', 2
            if ($parts.Count -ne 2) { throw "Invalid CTest ENVIRONMENT entry: $environmentItem" }
            $name = $parts[0]
            if (-not $savedEnvironment.ContainsKey($name)) {
                $savedEnvironment[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
            }
            [Environment]::SetEnvironmentVariable($name, $parts[1], 'Process')
        }
        $entry.environment_modifications = @($properties['ENVIRONMENT_MODIFICATION'])
        foreach ($environmentItem in $entry.environment_modifications) {
            if (-not $environmentItem) { continue }
            $parts = $environmentItem -split '=', 2
            if ($parts.Count -ne 2) { throw "Invalid CTest ENVIRONMENT_MODIFICATION entry: $environmentItem" }
            $name = $parts[0]
            $operation = $parts[1] -split ':', 2
            if ($operation.Count -ne 2) { throw "Invalid CTest environment operation: $environmentItem" }
            if (-not $savedEnvironment.ContainsKey($name)) {
                $savedEnvironment[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
            }
            $previous = [Environment]::GetEnvironmentVariable($name, 'Process')
            $value = $operation[1]
            switch ($operation[0]) {
                'set' { }
                'unset' { $value = $null }
                'string_append' { $value = $previous + $value }
                'string_prepend' { $value += $previous }
                'path_list_append' { if ($previous) { $value = $previous + [IO.Path]::PathSeparator + $value } }
                'path_list_prepend' { if ($previous) { $value += [IO.Path]::PathSeparator + $previous } }
                'cmake_list_append' { if ($previous) { $value = $previous + ';' + $value } }
                'cmake_list_prepend' { if ($previous) { $value += ';' + $previous } }
                default { throw "Unsupported CTest environment operation: $environmentItem" }
            }
            [Environment]::SetEnvironmentVariable($name, $value, 'Process')
        }
        # A reused output directory must not make a missing new metrics file pass.
        if ($entry.metrics_artifact -and (Test-Path -LiteralPath $entry.metrics_artifact)) {
            Remove-Item -LiteralPath $entry.metrics_artifact -Force
        }
        $arguments = [string[]]@($command | Select-Object -Skip 1)
        if ($isHeightDataProjection) { $entry.effective_command = @($command) }
        $measurement = [GpuPaintRegression.NativeRunner]::Run($command[0], $arguments, $directory,
            $entry.stdout, $entry.stderr, ($timeout * 1000), $SampleIntervalMs)
        $entry.status = if ($measurement.TimedOut) { 'timeout' } elseif ($measurement.ExitCode -eq 0) { 'passed' } else { 'failed' }
        $entry.exit_code = $measurement.ExitCode
        $entry.elapsed_ms = [Math]::Round($measurement.DurationMs, 3)
        $entry.cpu_ms = $measurement.CpuMs
        $entry.peak_process_commit_bytes = $measurement.PeakProcessCommitBytes
        $entry.peak_job_commit_bytes = $measurement.PeakJobCommitBytes
        $entry.observed_peak_working_set_bytes = $measurement.PeakWorkingSetBytes
        $entry.first_sample_working_set_bytes = $measurement.FirstWorkingSetBytes
        $entry.last_sample_working_set_bytes = $measurement.LastWorkingSetBytes
        $entry.memory_samples = $measurement.MemorySamples
        if ($entry.profile_artifact -and (Test-Path -LiteralPath $entry.profile_artifact -PathType Leaf)) {
            $entry.profile_buffer_ledger = Get-GpuPaintProfileBufferLedger -ProfilePath $entry.profile_artifact
            $entry.profile_buffer_ledger_artifact = Join-Path $OutputDirectory "$safeName.buffer-ledger.json"
            $entry.profile_buffer_ledger | ConvertTo-Json -Depth 4 |
                Set-Content -LiteralPath $entry.profile_buffer_ledger_artifact -Encoding UTF8
        }
        if ($entry.status -eq 'passed' -and $entry.metrics_artifact -and
                -not (Test-Path -LiteralPath $entry.metrics_artifact -PathType Leaf)) {
            $entry.status = 'failed'
            $entry.reason = 'The declared per-case metrics artifact was not generated.'
        }
        Write-Host ('{0}: {1}, {2:N1} ms, process commit peak {3:N2} MiB' -f
            $test.name, $entry.status, $entry.elapsed_ms, ($entry.peak_process_commit_bytes / 1MB))
    } catch {
        if ($entry.status -eq 'passed') { $entry.status = 'failed' }
        $entry.reason = $_.Exception.Message
        Write-Warning ($test.name + ': ' + $entry.reason)
    } finally {
        foreach ($environmentName in $savedEnvironment.Keys) {
            [Environment]::SetEnvironmentVariable($environmentName, $savedEnvironment[$environmentName], 'Process')
        }
    }
    $results.Add([pscustomobject]$entry)
}
$suiteTimer.Stop()
$failures = @($results | Where-Object { $_.status -ne 'passed' })
$revision = (& git -C $sourceDirectory rev-parse HEAD 2>$null) -join ''
$dirty = @(& git -C $sourceDirectory status --porcelain 2>$null)
# Get-Content's per-line strings carry PowerShell provider metadata on Windows
# PowerShell 5.1. Split a raw string so JSON never traverses provider objects.
$cache = (Get-Content -LiteralPath (Join-Path $BuildDirectory 'CMakeCache.txt') -Raw) -split '\r?\n'
$paintEnvironment = @(Get-ChildItem Env: | Where-Object { $_.Name -match '^CREALITY_.*PAINT' } |
    ForEach-Object { [pscustomobject]@{ name = [string]$_.Name; value = [string]$_.Value } })
$profilingSource = Get-Content -LiteralPath (Join-Path $sourceDirectory 'src/libslic3r/SurfacePaint/PaintProfiling.hpp') -Raw
$profilingMatch = [regex]::Match($profilingSource, '(?m)^\s*#\s*define\s+ENABLE_MODEL_PAINT_PROFILING\s+(\d+)')
$report = [ordered]@{
    schema_version = 1
    started_at = $started.ToString('o')
    ended_at = [DateTimeOffset]::Now.ToString('o')
    source_directory = $sourceDirectory
    build_directory = $BuildDirectory
    build = $buildReport
    shader_resource_stage = $shaderStageReport
    configuration = $Configuration
    test_regex = $TestRegex
    revision = $revision
    dirty_files = $dirty
    computer = $env:COMPUTERNAME
    os = [Environment]::OSVersion.VersionString
    processors = @((Get-CimInstance Win32_Processor).Name)
    graphics = @(Get-CimInstance Win32_VideoController | Select-Object Name, DriverVersion)
    physical_memory_bytes = (Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory
    build_options = @($cache | Where-Object { $_ -match '^(SLIC3R_BUILD_.*|SLIC3R_GUI|GPU_PAINT_.*|CMAKE_BUILD_TYPE|CMAKE_CXX_FLAGS_RELEASE):' })
    paint_environment = $paintEnvironment
    source_profiling_default = if ($profilingMatch.Success) { [int]$profilingMatch.Groups[1].Value } else { $null }
    sample_interval_ms = $SampleIntervalMs
    memory_scope = 'Windows job peak private commit covers each test and its children from process creation. Working-set high-water values are observed by polling and may miss the final interval. GPU/GL VRAM and in-app painting allocations are not measured.'
    timing_scope = 'Fresh process per test, serialized, wall time from process creation through exit; includes startup. OS filesystem and driver caches are not reset. Functional tests alone do not establish interactive performance budgets.'
    expected_tests = $expectedNames.Count
    discovered_tests = $registeredTests.Count
    passed = @($results | Where-Object { $_.status -eq 'passed' }).Count
    unsuccessful = $failures.Count
    elapsed_ms = [Math]::Round($suiteTimer.Elapsed.TotalMilliseconds, 3)
    status = if ($failures.Count -or -not $registeredTests.Count) { 'incomplete_or_failed' } else { 'passed' }
    tests = @($results)
}
$reportPath = Join-Path $OutputDirectory 'regression-report.json'
$report | ConvertTo-Json -Depth 12 | Set-Content -LiteralPath $reportPath -Encoding UTF8
$results | Select-Object name, status, elapsed_ms, cpu_ms, peak_process_commit_bytes, peak_job_commit_bytes,
    observed_peak_working_set_bytes, first_sample_working_set_bytes, last_sample_working_set_bytes,
    memory_samples, exit_code, reason | Export-Csv -LiteralPath (Join-Path $OutputDirectory 'regression-results.csv') -Encoding UTF8 -NoTypeInformation
Write-Host "Report: $reportPath"
if ($report.status -ne 'passed') { exit 1 }
exit 0
