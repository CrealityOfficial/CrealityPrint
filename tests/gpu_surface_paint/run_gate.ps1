[CmdletBinding()]
param(
    [string]$BuildDirectory = (Join-Path $PSScriptRoot '../../out/vscode-win-release/build'),
    [ValidateSet('fast','functional','full','nightly')][string]$Profile = 'full',
    [string]$OutputDirectory = '',
    [string]$AssetMap = '',
    [string]$Baseline = (Join-Path $PSScriptRoot 'verification/performance_baselines.json'),
    [switch]$CapturePerformanceBaseline
)
$ErrorActionPreference='Stop'
$arguments=@((Join-Path $PSScriptRoot 'verification/run_gate.py'), '--build-dir', $BuildDirectory, '--profile', $Profile, '--baseline', $Baseline)
if ($OutputDirectory) { $arguments+=@('--output', $OutputDirectory) }
if ($AssetMap) { $arguments+=@('--asset-map', $AssetMap) }
if ($CapturePerformanceBaseline) { $arguments+='--capture-performance-baseline' }
python @arguments
exit $LASTEXITCODE
