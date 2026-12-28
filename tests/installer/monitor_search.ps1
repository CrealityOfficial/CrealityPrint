# Run with Windows PowerShell 5.1. No network requests or installer launches.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\..\package\install-creality-monitor.ps1')

function New-TestRelease {
    param([string]$Number, [int]$Created = 1)

    $name = "Creality-Monitor-$Number-Windows-x64-Setup.exe"
    return @{
        type = 33
        platform = 1
        versionNumber = "V$Number"
        name = $name
        fileUrl = "https://file-cdn.creality.com/file/$Created/$name"
        createTime = $Created
    }
}

function Get-TestSelection {
    param([array]$Items)
    Select-MonitorRelease -Response @{code = 0; result = @{list = $Items}}
}

$cn = 'https://api.crealitycloud.cn/api/cxy/search/softwareSearch'
$globalUrl = 'https://api.crealitycloud.com/api/cxy/search/softwareSearch'
if ((Get-MonitorSearchUrls 45) -join ',' -ne "$cn,$globalUrl") { throw 'China server order' }
if ((Get-MonitorSearchUrls 244) -join ',' -ne "$globalUrl,$cn") { throw 'Overseas server order' }
$arguments = Get-MonitorSearchArguments $cn 'zh-CN'
if (!$arguments.Contains('\"type\":33') -or !$arguments.EndsWith($cn)) { throw 'Wrong search request' }

$original = New-TestRelease '1.6.0'
$selected = Get-TestSelection $original
if (!$selected -or $selected.ExpectedHash) { throw 'Unexpected hard-coded digest for 1.6.0' }
$signed = $original.Clone()
$signed.fileUrl = $original.fileUrl.Replace('Setup.exe', 'Setup-Cleanup-Test-Signed.exe')
$selected = Get-TestSelection $signed
if ($selected.Url -ne $signed.fileUrl -or $selected.ExpectedHash) {
    throw 'The re-uploaded signed setup must be selected even when its CDN suffix differs'
}
$signed.name = $signed.fileUrl.Split('/')[-1]
$signed.sha256 = 'b' * 64
if ((Get-TestSelection $signed).ExpectedHash -ne $signed.sha256) {
    throw 'The optional API digest must apply to reissued versions too'
}
$new = New-TestRelease '1.10.0' 10
$new.sha256 = 'a' * 64
$items = @((New-TestRelease '1.9.0' 20), $new, (New-TestRelease '1.10.0' 5), $original)
$selected = Get-TestSelection $items
if ($selected.Url -ne $new.fileUrl -or $selected.ExpectedHash -ne $new.sha256) {
    throw 'Expected numeric version order, then publication time'
}

foreach ($change in @(
    @{type = 7}, @{platform = 3}, @{versionNumber = 'V2.0.0-beta'},
    @{name = 'CrealityPrint.exe'}, @{sha256 = 'bad'},
    @{fileUrl = $new.fileUrl.Replace('1.10.0', '1.9.0')},
    @{fileUrl = $new.fileUrl.Replace('x64', 'arm64')},
    @{fileUrl = $new.fileUrl.Replace('Setup.exe', 'Setup-Signed.exe.cmd')},
    @{fileUrl = $new.fileUrl.Replace('Setup.exe', 'Setup-Other/Signed.exe')},
    @{fileUrl = $new.fileUrl.Replace('https:', 'http:')},
    @{fileUrl = $new.fileUrl.Replace('creality.com', 'creality.com.example.org')},
    @{fileUrl = $new.fileUrl + '" --other-argument'}
)) {
    $bad = $new.Clone()
    foreach ($key in $change.Keys) { $bad[$key] = $change[$key] }
    if ($null -ne (Get-TestSelection $bad)) { throw "Unexpected candidate for $($change.Keys)" }
}
if ($null -ne (Get-TestSelection @())) { throw 'Empty catalog' }
if ($null -ne (Select-MonitorRelease @{code = 1; result = @{list = @($new)}})) { throw 'API error' }
$stream = [IO.File]::OpenRead($PSCommandPath)
try {
    $selected.ExpectedHash = (Get-FileHash -LiteralPath $PSCommandPath -Algorithm SHA256).Hash
    if (Test-MonitorInstaller -Stream $stream -Release $selected) {
        throw 'A matching digest cannot replace the required publisher signature'
    }
    # Exercise both checks independently of locally installed certificates.
    & {
        function Test-MonitorSignature { return $true }
        if (!(Test-MonitorInstaller -Stream $stream -Release $selected)) { throw 'Matching digest rejected' }
        $selected.ExpectedHash = '0' * 64
        if (Test-MonitorInstaller -Stream $stream -Release $selected) { throw 'Digest mismatch accepted' }
        $selected.ExpectedHash = ''
        if (!(Test-MonitorInstaller -Stream $stream -Release $selected)) { throw 'Optional digest required' }
    }
} finally {
    $stream.Dispose()
}
Write-Output 'Monitor softwareSearch tests passed.'
