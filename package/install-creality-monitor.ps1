param([int]$Language = 0)

$ErrorActionPreference = 'Stop'

# Official Creality Monitor 48x48 PNG brand icon (used for header logo and DPI-aware taskbar/title icons).
$script:CrealityMonitorLogoBase64 = @'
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
zUx3ilMbuQAAAABJRU5ErkJggg==
'@

# ASCII-escaped JSON ensures identical UTF-16 decoding under PowerShell 5.1 on every Windows codepage.
$script:MonitorUiStringsJson = @'
{
  "zh-CN": {
    "WindowTitle": "\u5b89\u88c5 Creality Monitor",
    "Subtitle": "Creality Monitor \u684c\u9762\u7ec4\u4ef6",
    "ConnectingHeadline": "\u6b63\u5728\u8fde\u63a5\u4e0b\u8f7d\u670d\u52a1\u5668...",
    "ConnectingDetail": "\u6b63\u5728\u83b7\u53d6\u5b89\u88c5\u5305\u4fe1\u606f\uff0c\u8bf7\u7a0d\u5019",
    "DownloadingHeadline": "\u6b63\u5728\u4e0b\u8f7d Creality Monitor \u5b89\u88c5\u5305...",
    "DownloadedWithTotal": "\u5df2\u4e0b\u8f7d {0} / {1} ({2}%)",
    "DownloadedNoTotal": "\u5df2\u4e0b\u8f7d {0}",
    "VerifyingHeadline": "\u6b63\u5728\u6821\u9a8c\u5b89\u88c5\u5305\u5b8c\u6574\u6027...",
    "VerifyingDetail": "\u6b63\u5728\u9a8c\u8bc1\u53d1\u5e03\u8005\u7b7e\u540d\u3001\u8f6f\u4ef6\u540d\u79f0\u548c\u7248\u672c",
    "SearchFailedHeadline": "\u65e0\u6cd5\u83b7\u53d6 Creality Monitor \u5b89\u88c5\u5305",
    "SearchFailedDetail": "\u672a\u627e\u5230\u53ef\u7528\u7684 Windows x64 \u7248\u672c\uff0c\u8bf7\u7a0d\u540e\u91cd\u8bd5",
    "LaunchingHeadline": "\u6b63\u5728\u542f\u52a8 Creality Monitor \u5b89\u88c5\u7a0b\u5e8f...",
    "FooterHintNormal": "\u4e0b\u8f7d\u5b8c\u6210\u540e\u5c06\u81ea\u52a8\u542f\u52a8\u5b89\u88c5\u5411\u5bfc",
    "FooterHintError": "\u53ef\u70b9\u51fb\u201c\u91cd\u8bd5\u201d\u91cd\u65b0\u4e0b\u8f7d\uff0c\u6216\u5173\u95ed\u540e\u7a0d\u540e\u5b89\u88c5",
    "DownloadFailedHeadline": "\u4e0b\u8f7d\u5931\u8d25\uff0c\u8bf7\u68c0\u67e5\u7f51\u7edc\u8fde\u63a5",
    "DownloadFailedDetail": "\u65e0\u6cd5\u5b8c\u6210\u5b89\u88c5\u5305\u4e0b\u8f7d\uff08\u9000\u51fa\u7801 {0}\uff09\uff0c\u4e34\u65f6\u6587\u4ef6\u5df2\u6e05\u7406",
    "VerificationFailedHeadline": "\u5b89\u88c5\u5305\u6821\u9a8c\u672a\u901a\u8fc7",
    "VerificationFailedDetail": "\u5b89\u88c5\u5305\u6821\u9a8c\u5931\u8d25\uff0c\u6587\u4ef6\u5df2\u6e05\u7406\uff0c\u8bf7\u91cd\u8bd5",
    "CurlMissingHeadline": "\u672a\u627e\u5230\u4e0b\u8f7d\u7ec4\u4ef6",
    "CurlMissingDetail": "\u5b89\u88c5\u76ee\u5f55\u4e2d\u7f3a\u5c11 curl.exe\uff0c\u65e0\u6cd5\u4e0b\u8f7d\u5b89\u88c5\u5305",
    "CancelButton": "\u53d6\u6d88",
    "CloseButton": "\u5173\u95ed",
    "RetryButton": "\u91cd\u8bd5"
  },
  "zh-TW": {
    "WindowTitle": "\u5b89\u88dd Creality Monitor",
    "Subtitle": "Creality Monitor \u684c\u9762\u5143\u4ef6",
    "ConnectingHeadline": "\u6b63\u5728\u9023\u7dda\u81f3\u4e0b\u8f09\u4f3a\u670d\u5668...",
    "ConnectingDetail": "\u6b63\u5728\u53d6\u5f97\u5b89\u88dd\u5957\u4ef6\u8cc7\u8a0a\uff0c\u8acb\u7a0d\u5019",
    "DownloadingHeadline": "\u6b63\u5728\u4e0b\u8f09 Creality Monitor \u5b89\u88dd\u5957\u4ef6...",
    "DownloadedWithTotal": "\u5df2\u4e0b\u8f09 {0} / {1} ({2}%)",
    "DownloadedNoTotal": "\u5df2\u4e0b\u8f09 {0}",
    "VerifyingHeadline": "\u6b63\u5728\u9a57\u8b49\u5b89\u88dd\u5957\u4ef6\u5b8c\u6574\u6027...",
    "VerifyingDetail": "\u6b63\u5728\u9a57\u8b49\u767c\u884c\u8005\u7c3d\u7ae0\u3001\u8edf\u9ad4\u540d\u7a31\u548c\u7248\u672c",
    "SearchFailedHeadline": "\u7121\u6cd5\u53d6\u5f97 Creality Monitor \u5b89\u88dd\u5957\u4ef6",
    "SearchFailedDetail": "\u627e\u4e0d\u5230\u53ef\u7528\u7684 Windows x64 \u7248\u672c\uff0c\u8acb\u7a0d\u5f8c\u91cd\u8a66",
    "LaunchingHeadline": "\u6b63\u5728\u555f\u52d5 Creality Monitor \u5b89\u88dd\u7a0b\u5f0f...",
    "FooterHintNormal": "\u4e0b\u8f09\u5b8c\u6210\u5f8c\u5c07\u81ea\u52d5\u555f\u52d5\u5b89\u88dd\u7cbe\u9748",
    "FooterHintError": "\u53ef\u9ede\u64ca\u300c\u91cd\u8a66\u300d\u91cd\u65b0\u4e0b\u8f09\uff0c\u6216\u95dc\u9589\u5f8c\u7a0d\u5f8c\u5b89\u88dd",
    "DownloadFailedHeadline": "\u4e0b\u8f09\u5931\u6557\uff0c\u8acb\u6aa2\u67e5\u7db2\u8def\u9023\u7dda",
    "DownloadFailedDetail": "\u7121\u6cd5\u5b8c\u6210\u5b89\u88dd\u5957\u4ef6\u4e0b\u8f09\uff08\u7d50\u675f\u78bc {0}\uff09\uff0c\u66ab\u5b58\u6a94\u5df2\u6e05\u7406",
    "VerificationFailedHeadline": "\u5b89\u88dd\u5957\u4ef6\u9a57\u8b49\u672a\u901a\u904e",
    "VerificationFailedDetail": "\u5b89\u88dd\u5957\u4ef6\u9a57\u8b49\u5931\u6557\uff0c\u6a94\u6848\u5df2\u6e05\u7406\uff0c\u8acb\u91cd\u8a66",
    "CurlMissingHeadline": "\u627e\u4e0d\u5230\u4e0b\u8f09\u5143\u4ef6",
    "CurlMissingDetail": "\u5b89\u88dd\u76ee\u9304\u4e2d\u7f3a\u5c11 curl.exe\uff0c\u7121\u6cd5\u4e0b\u8f09\u5b89\u88dd\u5957\u4ef6",
    "CancelButton": "\u53d6\u6d88",
    "CloseButton": "\u95dc\u9589",
    "RetryButton": "\u91cd\u8a66"
  },
  "en": {
    "WindowTitle": "Install Creality Monitor",
    "Subtitle": "Creality Monitor Desktop Companion",
    "ConnectingHeadline": "Connecting to download server...",
    "ConnectingDetail": "Fetching installer metadata, please wait",
    "DownloadingHeadline": "Downloading Creality Monitor setup...",
    "DownloadedWithTotal": "{0} / {1} ({2}%)",
    "DownloadedNoTotal": "Downloaded {0}",
    "VerifyingHeadline": "Verifying installer integrity...",
    "VerifyingDetail": "Checking publisher signature, product name and version",
    "SearchFailedHeadline": "Could not find Creality Monitor setup",
    "SearchFailedDetail": "No Windows x64 release available. Please retry later.",
    "LaunchingHeadline": "Launching Creality Monitor setup...",
    "FooterHintNormal": "Setup will launch automatically when finished",
    "FooterHintError": "Click Retry to download again, or Close to exit",
    "DownloadFailedHeadline": "Download failed. Check your network.",
    "DownloadFailedDetail": "Could not download the installer (exit code {0}). Temp files cleaned.",
    "VerificationFailedHeadline": "Installer verification failed",
    "VerificationFailedDetail": "Could not verify this installer. File removed. Please retry.",
    "CurlMissingHeadline": "Download component not found",
    "CurlMissingDetail": "curl.exe was not found in the installation directory.",
    "CancelButton": "Cancel",
    "CloseButton": "Close",
    "RetryButton": "Retry"
  }
}
'@

function Resolve-MonitorLanguageCode {
    param(
        [int]$Language = 0,
        [string]$UiCultureName = ''
    )

    if ($Language -gt 0) {
        if ($Language -in @(2052, 4100)) { return 'zh-CN' }
        if ($Language -in @(1028, 3076, 5124)) { return 'zh-TW' }
        return 'en'
    }

    $culture = if ([string]::IsNullOrWhiteSpace($UiCultureName)) {
        [System.Globalization.CultureInfo]::CurrentUICulture.Name
    } else {
        $UiCultureName
    }

    if ($culture -match '^(?i)zh-(Hant|TW|HK|MO)\b') { return 'zh-TW' }
    if ($culture -match '^(?i)zh(-(Hans|CN|SG))?\b') { return 'zh-CN' }
    return 'en'
}

function Get-MonitorUiStrings {
    param([string]$LangCode = 'en')

    $parsed = ConvertFrom-Json -InputObject $script:MonitorUiStringsJson
    $selected = $parsed.$LangCode
    if ($null -eq $selected) { $selected = $parsed.en }

    $table = @{}
    foreach ($prop in $selected.PSObject.Properties) {
        $table[$prop.Name] = [string]$prop.Value
    }
    return $table
}

function Get-ContentLengthFromHeaders {
    param([string]$HeaderContent)

    if ([string]::IsNullOrWhiteSpace($HeaderContent)) { return [long]0 }

    $blocks = [regex]::Split($HeaderContent.Trim(), '\r?\n\r?\n')
    for ($i = $blocks.Length - 1; $i -ge 0; $i--) {
        $block = $blocks[$i]
        if ($block -notmatch '^\s*HTTP/\S+\s+2\d\d(?:\s|$)') { continue }
        $match = [regex]::Match($block, '(?im)^Content-Length:\s*(\d+)\s*$')
        if ($match.Success) {
            [long]$length = 0
            if ([long]::TryParse($match.Groups[1].Value, [ref]$length) -and $length -gt 0) {
                return $length
            }
        }
    }
    return [long]0
}

function Read-TextFileShared {
    param([string]$Path)

    if (-not (Test-Path -LiteralPath $Path)) { return '' }
    try {
        $stream = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
        try {
            $reader = New-Object IO.StreamReader($stream, [Text.Encoding]::ASCII)
            try {
                return $reader.ReadToEnd()
            } finally {
                $reader.Dispose()
            }
        } finally {
            $stream.Dispose()
        }
    } catch {
        return ''
    }
}

function Get-FileByteLengthSafe {
    param([string]$Path)

    if (-not (Test-Path -LiteralPath $Path)) { return [long]0 }
    try {
        return (New-Object IO.FileInfo($Path)).Length
    } catch {
        return [long]0
    }
}

function Format-ByteSize {
    param([double]$Bytes)

    $invariant = [System.Globalization.CultureInfo]::InvariantCulture
    if ($Bytes -lt 0) { $Bytes = 0 }
    if ($Bytes -ge 1MB) {
        return [string]::Format($invariant, '{0:0.0} MB', ($Bytes / 1MB))
    }
    if ($Bytes -ge 1KB) {
        return [string]::Format($invariant, '{0:0} KB', ($Bytes / 1KB))
    }
    return [string]::Format($invariant, '{0:0} B', $Bytes)
}

function Format-TransferSpeed {
    param([double]$BytesPerSecond)

    if ($BytesPerSecond -le 0) { return '' }
    return (Format-ByteSize -Bytes $BytesPerSecond) + '/s'
}

function Format-DownloadDetail {
    param(
        [hashtable]$Strings,
        [long]$DownloadedBytes,
        [long]$TotalBytes
    )

    if ($TotalBytes -gt 0) {
        $pct = [int][Math]::Floor(($DownloadedBytes * 100.0) / $TotalBytes)
        $pct = [Math]::Min(100, [Math]::Max(0, $pct))
        return ($Strings.DownloadedWithTotal -f (Format-ByteSize $DownloadedBytes), (Format-ByteSize $TotalBytes), $pct)
    }
    return ($Strings.DownloadedNoTotal -f (Format-ByteSize $DownloadedBytes))
}

function Get-MonitorSearchUrls {
    param([int]$GeoId)

    $china = 'https://api.crealitycloud.cn/api/cxy/search/softwareSearch'
    $globalUrl = 'https://api.crealitycloud.com/api/cxy/search/softwareSearch'
    if ($GeoId -eq 45) { return $china, $globalUrl }
    return $globalUrl, $china
}

function Get-MonitorSearchArguments {
    param([string]$Endpoint, [string]$LangCode)

    # CMake substitutes the desktop build version. Use version.inc's default for source-tree tests.
    $appVersion = '@CREALITYPRINT_VERSION@'
    if ($appVersion -notmatch '^[0-9]+(?:\.[0-9]+){2,3}$') { $appVersion = '7.0.0.0' }
    $lang = switch ($LangCode) { 'zh-CN' { 1 } 'zh-TW' { 2 } default { 0 } }
    $offset = [int][TimeZoneInfo]::Local.GetUtcOffset([DateTime]::Now).TotalSeconds
    # The installer runs before login. Use anonymous IDs and the desktop client headers.
    return '-q --fail --silent --proto "=https" --connect-timeout 4 --max-time 10 --max-filesize 4194304 ' +
        '-H "Content-Type: application/json" -H "__CXY_APP_ID_: creality_model" -H "__CXY_PLATFORM_: 11" ' +
        '-H "__CXY_BRAND_: creality" -H "__CXY_APP_CH_: creality" -H "__CXY_OS_VER_: win" ' +
        ('-H "__CXY_APP_VER_: {0}" ' -f $appVersion) +
        ('-H "__CXY_OS_LANG_: {0}" -H "__CXY_TIMEZONE_: {1}" ' -f $lang, $offset) +
        ('-H "__CXY_DUID_: {0}" -H "__CXY_REQUESTID_: {1}" ' -f [guid]::NewGuid(), [guid]::NewGuid()) +
        '--data-raw "{\"page\":1,\"pageSize\":999,\"type\":33}" ' + $Endpoint
}

function Select-MonitorRelease {
    param($Response)

    if ($null -eq $Response.code -or $Response.code -ne 0) { return }
    $source = 'https://(?:file2?-cdn\.creality\.com/(?:[a-z0-9_-]+/)*|github\.com/CrealityOfficial/[a-z0-9_.-]+/releases/download/[a-z0-9_.-]+/)'
    $candidates = foreach ($item in $Response.result.list) {
        if ($item.type -ne 33 -or $item.platform -ne 1) { continue }
        if ($item.versionNumber -notmatch '^v?([0-9]+(?:\.[0-9]+){1,3})\z') { continue }
        $number = $Matches[1]
        $version = $null
        if (-not [version]::TryParse($number, [ref]$version)) { continue }

        # The catalog and CDN may use different suffixes for the same signed build.
        # Restrict both names independently, as the CDN URL also becomes a curl argument.
        $filePattern = [regex]::Escape("Creality-Monitor-$number-Windows-x64-Setup") + '(?:-[a-z0-9]+)*\.exe\z'
        $url = [string]$item.fileUrl
        if ([string]$item.name -notmatch ('^' + $filePattern) -or $url -notmatch ('^' + $source + $filePattern)) { continue }

        $hash = [string]$item.sha256
        if ($hash -and $hash -notmatch '^[0-9a-f]{64}\z') { continue }
        [pscustomobject]@{
            Url = $url
            Version = $version
            Created = [long]$item.createTime
            ExpectedHash = $hash
        }
    }
    $candidates | Sort-Object Version, Created -Descending | Select-Object -First 1
}

function Test-MonitorSignature {
    param([string]$Path, [version]$Version)

    # SERIALNUMBER in the publisher subject is Creality's company registration ID.
    $signature = Get-AuthenticodeSignature -LiteralPath $Path
    if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notmatch '(?:^|, )SERIALNUMBER=91440300094231378E(?:,|$)') {
        return $false
    }
    $info = [Diagnostics.FileVersionInfo]::GetVersionInfo($Path)
    return ($info.ProductName.Trim() -eq 'Creality Monitor' -and $info.ProductVersion.Trim() -eq $Version.ToString())
}

function Test-MonitorInstaller {
    param([IO.FileStream]$Stream, $Release, [scriptblock]$OnChunk)

    # A published digest is an additional check, never a substitute for Authenticode.
    if ($Release.ExpectedHash) {
        $actualHash = Get-StreamSha256Hex -Stream $Stream -OnChunk $OnChunk
        if ($actualHash -ine $Release.ExpectedHash) { return $false }
    }
    return Test-MonitorSignature -Path $Stream.Name -Version $Release.Version
}

function Start-MonitorCurl {
    param([string]$CurlPath, [string]$Directory, [string]$Arguments, [switch]$ReadJson)

    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $CurlPath
    $psi.WorkingDirectory = $Directory
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.Arguments = $Arguments
    if ($ReadJson) {
        $psi.RedirectStandardOutput = $true
        $psi.StandardOutputEncoding = [Text.Encoding]::UTF8
    }
    return [Diagnostics.Process]::Start($psi)
}

function Get-CurlDownloadArguments {
    param(
        [string]$Url,
        [string]$OutputPath,
        [string]$HeaderPath
    )

    return '-q --fail --silent --location --proto "=https" --proto-redir "=https" ' +
        '--connect-timeout 8 --speed-limit 1024 --speed-time 20 --max-time 600 ' +
        ('--dump-header "{0}" --output "{1}" "{2}"' -f $HeaderPath, $OutputPath, $Url)
}

function Get-StreamSha256Hex {
    param(
        [IO.Stream]$Stream,
        [scriptblock]$OnChunk
    )

    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $Stream.Position = 0
        $buffer = New-Object byte[] (2 * 1024 * 1024)
        while ($true) {
            $read = $Stream.Read($buffer, 0, $buffer.Length)
            if ($read -le 0) { break }
            [void]$sha.TransformBlock($buffer, 0, $read, $null, 0)
            if ($null -ne $OnChunk) {
                $shouldContinue = & $OnChunk
                if ($shouldContinue -eq $false) { return $null }
            }
        }
        [void]$sha.TransformFinalBlock($buffer, 0, 0)
        return (-join ($sha.Hash | ForEach-Object { $_.ToString('x2') }))
    } finally {
        $sha.Dispose()
    }
}

function Initialize-MonitorUiEnvironment {
    Add-Type -AssemblyName System.Windows.Forms
    Add-Type -AssemblyName System.Drawing

    if (-not ('CrealityMonitorNative' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class CrealityMonitorNative
{
    public const int WM_SETICON = 0x0080;
    public const int ICON_SMALL = 0;
    public const int ICON_BIG = 1;
    public const int SM_CXICON = 11;
    public const int SM_CXSMICON = 49;

    [DllImport("user32.dll")]
    public static extern bool SetProcessDpiAwarenessContext(IntPtr value);

    [DllImport("user32.dll")]
    public static extern bool SetProcessDPIAware();

    [DllImport("user32.dll")]
    public static extern int GetSystemMetrics(int nIndex);

    [DllImport("user32.dll", CharSet = CharSet.Auto)]
    public static extern IntPtr SendMessage(IntPtr hWnd, int msg, IntPtr wParam, IntPtr lParam);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern bool DestroyIcon(IntPtr hIcon);
}
'@
    }

    try {
        if (-not [CrealityMonitorNative]::SetProcessDpiAwarenessContext([IntPtr](-4))) {
            [void][CrealityMonitorNative]::SetProcessDPIAware()
        }
    } catch {
        try { [void][CrealityMonitorNative]::SetProcessDPIAware() } catch {}
    }

    [System.Windows.Forms.Application]::EnableVisualStyles()
}

function New-CrealityMonitorLogoBitmap {
    Add-Type -AssemblyName System.Drawing
    $bytes = [Convert]::FromBase64String($script:CrealityMonitorLogoBase64)
    $ms = New-Object IO.MemoryStream(, $bytes)
    try {
        $decoded = New-Object System.Drawing.Bitmap($ms)
        try {
            return (New-Object System.Drawing.Bitmap($decoded))
        } finally {
            $decoded.Dispose()
        }
    } finally {
        $ms.Dispose()
    }
}

function New-ScaledHicon {
    param(
        [System.Drawing.Bitmap]$Source,
        [int]$Size
    )

    $dim = [Math]::Max(16, $Size)
    $canvas = New-Object System.Drawing.Bitmap($dim, $dim, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    try {
        $g = [System.Drawing.Graphics]::FromImage($canvas)
        try {
            $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
            $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
            $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
            $g.Clear([System.Drawing.Color]::Transparent)
            $g.DrawImage($Source, 0, 0, $dim, $dim)
        } finally {
            $g.Dispose()
        }
        return $canvas.GetHicon()
    } finally {
        $canvas.Dispose()
    }
}

function Set-FormBrandIcons {
    param(
        [System.Windows.Forms.Form]$Form,
        [System.Drawing.Bitmap]$LogoBitmap
    )

    $bigSize = [CrealityMonitorNative]::GetSystemMetrics([CrealityMonitorNative]::SM_CXICON)
    $smallSize = [CrealityMonitorNative]::GetSystemMetrics([CrealityMonitorNative]::SM_CXSMICON)
    if ($bigSize -lt 32) { $bigSize = 32 }
    if ($smallSize -lt 16) { $smallSize = 16 }

    $hBig = New-ScaledHicon -Source $LogoBitmap -Size $bigSize
    $hSmall = New-ScaledHicon -Source $LogoBitmap -Size $smallSize

    [void][CrealityMonitorNative]::SendMessage(
        $Form.Handle,
        [CrealityMonitorNative]::WM_SETICON,
        [IntPtr][CrealityMonitorNative]::ICON_BIG,
        $hBig
    )
    [void][CrealityMonitorNative]::SendMessage(
        $Form.Handle,
        [CrealityMonitorNative]::WM_SETICON,
        [IntPtr][CrealityMonitorNative]::ICON_SMALL,
        $hSmall
    )
    return @{ BigIcon = $hBig; SmallIcon = $hSmall }
}

function Select-UiFontFamily {
    foreach ($name in @('Microsoft YaHei UI', 'Segoe UI')) {
        try {
            $fam = New-Object System.Drawing.FontFamily($name)
            $fam.Dispose()
            return $name
        } catch {}
    }
    return [System.Drawing.SystemFonts]::MessageBoxFont.FontFamily.Name
}

function Stop-ProcessGracefully {
    param($Process)

    if ($null -eq $Process) { return }
    try {
        if (-not $Process.HasExited) {
            $Process.Kill()
            [void]$Process.WaitForExit(3000)
        }
    } catch {}
    try { $Process.Dispose() } catch {}
}

function Remove-TempDownloadFiles {
    param(
        [string]$InstallerPath,
        [string]$HeadersPath
    )

    if (-not [string]::IsNullOrWhiteSpace($InstallerPath)) {
        Remove-Item -LiteralPath $InstallerPath -Force -ErrorAction SilentlyContinue
    }
    if (-not [string]::IsNullOrWhiteSpace($HeadersPath)) {
        Remove-Item -LiteralPath $HeadersPath -Force -ErrorAction SilentlyContinue
    }
}

function New-MonitorDownloadDialogControls {
    param(
        [hashtable]$Strings,
        [System.Drawing.Bitmap]$LogoBitmap
    )

    $fontName = Select-UiFontFamily

    $form = New-Object System.Windows.Forms.Form
    $form.Name = 'CrealityMonitorDownloadDialog'
    $form.Text = $Strings.WindowTitle
    $form.StartPosition = [System.Windows.Forms.FormStartPosition]::CenterScreen
    $form.FormBorderStyle = [System.Windows.Forms.FormBorderStyle]::FixedSingle
    $form.MaximizeBox = $false
    $form.MinimizeBox = $true
    $form.ShowIcon = $true
    $form.ShowInTaskbar = $true
    $form.AutoScaleDimensions = New-Object System.Drawing.SizeF(96, 96)
    $form.AutoScaleMode = [System.Windows.Forms.AutoScaleMode]::Dpi
    $form.ClientSize = New-Object System.Drawing.Size(468, 214)
    $form.BackColor = [System.Drawing.Color]::White
    $form.Font = New-Object System.Drawing.Font($fontName, 9)

    $logoBox = New-Object System.Windows.Forms.PictureBox
    $logoBox.Name = 'LogoPictureBox'
    $logoBox.Location = New-Object System.Drawing.Point(20, 20)
    $logoBox.Size = New-Object System.Drawing.Size(44, 44)
    $logoBox.SizeMode = [System.Windows.Forms.PictureBoxSizeMode]::Zoom
    $logoBox.BackColor = [System.Drawing.Color]::Transparent
    $logoBox.Image = $LogoBitmap

    $headline = New-Object System.Windows.Forms.Label
    $headline.Name = 'HeadlineLabel'
    $headline.Location = New-Object System.Drawing.Point(76, 20)
    $headline.Size = New-Object System.Drawing.Size(372, 24)
    $headline.Font = New-Object System.Drawing.Font($fontName, 10.5, [System.Drawing.FontStyle]::Bold)
    $headline.ForeColor = [System.Drawing.Color]::FromArgb(17, 24, 39)
    $headline.Text = $Strings.ConnectingHeadline
    $headline.AutoEllipsis = $true

    $subtitle = New-Object System.Windows.Forms.Label
    $subtitle.Name = 'SubtitleLabel'
    $subtitle.Location = New-Object System.Drawing.Point(76, 46)
    $subtitle.Size = New-Object System.Drawing.Size(372, 20)
    $subtitle.Font = New-Object System.Drawing.Font($fontName, 8.5)
    $subtitle.ForeColor = [System.Drawing.Color]::FromArgb(75, 85, 99)
    $subtitle.Text = $Strings.Subtitle
    $subtitle.AutoEllipsis = $true

    $progress = New-Object System.Windows.Forms.ProgressBar
    $progress.Name = 'DownloadProgressBar'
    $progress.Location = New-Object System.Drawing.Point(20, 84)
    $progress.Size = New-Object System.Drawing.Size(428, 20)
    $progress.Minimum = 0
    $progress.Maximum = 100
    $progress.Style = [System.Windows.Forms.ProgressBarStyle]::Marquee
    $progress.MarqueeAnimationSpeed = 28

    $detail = New-Object System.Windows.Forms.Label
    $detail.Name = 'DetailLabel'
    $detail.Location = New-Object System.Drawing.Point(20, 114)
    $detail.Size = New-Object System.Drawing.Size(330, 34)
    $detail.Font = New-Object System.Drawing.Font($fontName, 8.5)
    $detail.ForeColor = [System.Drawing.Color]::FromArgb(55, 65, 81)
    $detail.Text = $Strings.ConnectingDetail
    $detail.AutoEllipsis = $true

    $speed = New-Object System.Windows.Forms.Label
    $speed.Name = 'SpeedLabel'
    $speed.Location = New-Object System.Drawing.Point(354, 114)
    $speed.Size = New-Object System.Drawing.Size(94, 22)
    $speed.Font = New-Object System.Drawing.Font($fontName, 8.5)
    $speed.ForeColor = [System.Drawing.Color]::FromArgb(107, 114, 128)
    $speed.TextAlign = [System.Drawing.ContentAlignment]::TopRight
    $speed.Text = ''

    $divider = New-Object System.Windows.Forms.Panel
    $divider.Location = New-Object System.Drawing.Point(0, 162)
    $divider.Size = New-Object System.Drawing.Size(468, 1)
    $divider.BackColor = [System.Drawing.Color]::FromArgb(223, 223, 223)

    $footer = New-Object System.Windows.Forms.Panel
    $footer.Location = New-Object System.Drawing.Point(0, 163)
    $footer.Size = New-Object System.Drawing.Size(468, 51)
    $footer.BackColor = [System.Drawing.Color]::FromArgb(243, 243, 243)

    $footerHint = New-Object System.Windows.Forms.Label
    $footerHint.Name = 'FooterHintLabel'
    $footerHint.Location = New-Object System.Drawing.Point(20, 16)
    $footerHint.Size = New-Object System.Drawing.Size(256, 20)
    $footerHint.Font = New-Object System.Drawing.Font($fontName, 8.5)
    $footerHint.ForeColor = [System.Drawing.Color]::FromArgb(107, 114, 128)
    $footerHint.Text = $Strings.FooterHintNormal
    $footerHint.AutoEllipsis = $true

    $retryBtn = New-Object System.Windows.Forms.Button
    $retryBtn.Name = 'RetryButton'
    $retryBtn.Location = New-Object System.Drawing.Point(284, 11)
    $retryBtn.Size = New-Object System.Drawing.Size(78, 28)
    $retryBtn.Text = $Strings.RetryButton
    $retryBtn.FlatStyle = [System.Windows.Forms.FlatStyle]::System
    $retryBtn.Visible = $false

    $cancelBtn = New-Object System.Windows.Forms.Button
    $cancelBtn.Name = 'CancelButton'
    $cancelBtn.Location = New-Object System.Drawing.Point(370, 11)
    $cancelBtn.Size = New-Object System.Drawing.Size(78, 28)
    $cancelBtn.Text = $Strings.CancelButton
    $cancelBtn.FlatStyle = [System.Windows.Forms.FlatStyle]::System

    $footer.Controls.AddRange(@($footerHint, $retryBtn, $cancelBtn))
    $form.Controls.AddRange(@($logoBox, $headline, $subtitle, $progress, $detail, $speed, $divider, $footer))

    return @{
        Form         = $form
        Logo         = $logoBox
        Headline     = $headline
        Subtitle     = $subtitle
        Progress     = $progress
        Detail       = $detail
        Speed        = $speed
        FooterHint   = $footerHint
        RetryButton  = $retryBtn
        CancelButton = $cancelBtn
    }
}

function Show-MonitorDownloadDialog {
    param(
        [hashtable]$Strings,
        [string]$LangCode,
        [string]$CurlPath,
        [string]$WorkingDirectory,
        [string]$InstallerPath,
        [string]$HeadersPath,
        [scriptblock]$StartDownload,
        [scriptblock]$OnFormReady
    )

    Initialize-MonitorUiEnvironment
    $logoBitmap = New-CrealityMonitorLogoBitmap
    $controls = New-MonitorDownloadDialogControls -Strings $Strings -LogoBitmap $logoBitmap
    $form = $controls.Form

    $state = [pscustomobject]@{
        Phase          = 'Connecting'
        SearchUrls     = @()
        NextServer     = 0
        SearchTask     = $null
        Release        = $null
        Cancelled      = $false
        Verified       = $false
        VerifiedStream = $null
        Process        = $null
        IconHandles    = $null
        TotalBytes     = [long]0
        SampleBytes    = [long]0
        SampleTime     = [DateTime]::UtcNow
        LastSpeedBps   = [double]0
    }

    $timer = New-Object System.Windows.Forms.Timer
    $timer.Interval = 150

    $enterErrorState = {
        param([string]$ErrorHeadline, [string]$ErrorDetail, [bool]$AllowRetry)
        $timer.Stop()
        Stop-ProcessGracefully -Process $state.Process
        $state.Process = $null
        Remove-TempDownloadFiles -InstallerPath $InstallerPath -HeadersPath $HeadersPath

        $state.Phase = 'Error'
        $controls.Headline.ForeColor = [System.Drawing.Color]::FromArgb(196, 43, 28)
        $controls.Headline.Text = $ErrorHeadline
        $controls.Detail.Text = $ErrorDetail
        $controls.Speed.Text = ''
        $controls.Progress.Style = [System.Windows.Forms.ProgressBarStyle]::Blocks
        $controls.Progress.Value = 0
        $controls.FooterHint.Text = $Strings.FooterHintError
        $controls.RetryButton.Visible = $AllowRetry
        $controls.CancelButton.Text = $Strings.CloseButton
        if ($AllowRetry) { $controls.RetryButton.Focus() }
    }

    $startTransfer = {
        try {
            if ($null -eq $state.Release) {
                if ($state.NextServer -ge $state.SearchUrls.Count) {
                    & $enterErrorState $Strings.SearchFailedHeadline $Strings.SearchFailedDetail $true
                    return
                }
                $state.Phase = 'Searching'
                $endpoint = $state.SearchUrls[$state.NextServer]
                $state.NextServer++
                $arguments = Get-MonitorSearchArguments -Endpoint $endpoint -LangCode $LangCode
                $state.Process = Start-MonitorCurl $CurlPath $WorkingDirectory $arguments -ReadJson
                $state.SearchTask = $state.Process.StandardOutput.ReadToEndAsync()
            } else {
                $state.Phase = 'Connecting'
                $state.SampleTime = [DateTime]::UtcNow
                if ($null -ne $StartDownload) {
                    $state.Process = & $StartDownload $state.Release.Url $InstallerPath $HeadersPath
                } else {
                    $arguments = Get-CurlDownloadArguments -Url $state.Release.Url -OutputPath $InstallerPath -HeaderPath $HeadersPath
                    $state.Process = Start-MonitorCurl $CurlPath $WorkingDirectory $arguments
                }
            }
            $timer.Start()
        } catch {
            & $enterErrorState $Strings.DownloadFailedHeadline ($Strings.DownloadFailedDetail -f -1) $true
        }
    }

    $startAttempt = {
        $timer.Stop()
        Stop-ProcessGracefully -Process $state.Process
        $state.Process = $null
        Remove-TempDownloadFiles -InstallerPath $InstallerPath -HeadersPath $HeadersPath

        $state.Phase = 'Connecting'
        $state.Cancelled = $false
        $state.TotalBytes = [long]0
        $state.SampleBytes = [long]0
        $state.SampleTime = [DateTime]::UtcNow
        $state.LastSpeedBps = [double]0

        $controls.Headline.ForeColor = [System.Drawing.Color]::FromArgb(17, 24, 39)
        $controls.Headline.Text = $Strings.ConnectingHeadline
        $controls.Detail.Text = $Strings.ConnectingDetail
        $controls.Speed.Text = ''
        $controls.Progress.Style = [System.Windows.Forms.ProgressBarStyle]::Marquee
        $controls.Progress.Value = 0
        $controls.FooterHint.Text = $Strings.FooterHintNormal
        $controls.RetryButton.Visible = $false
        $controls.CancelButton.Text = $Strings.CancelButton

        if ($null -eq $StartDownload -and -not (Test-Path -LiteralPath $CurlPath)) {
            & $enterErrorState $Strings.CurlMissingHeadline $Strings.CurlMissingDetail $false
            return
        }

        $state.NextServer = 0
        $state.Release = $null
        try { $geoId = (Get-WinHomeLocation -ErrorAction Stop).GeoId }
        catch { $geoId = [Globalization.RegionInfo]::CurrentRegion.GeoId }
        $state.SearchUrls = Get-MonitorSearchUrls -GeoId $geoId
        & $startTransfer
    }

    $verifyAndFinish = {
        $state.Phase = 'Verifying'
        $controls.Headline.ForeColor = [System.Drawing.Color]::FromArgb(17, 24, 39)
        $controls.Headline.Text = $Strings.VerifyingHeadline
        $controls.Detail.Text = $Strings.VerifyingDetail
        $controls.Speed.Text = '100%'
        $controls.Progress.Style = [System.Windows.Forms.ProgressBarStyle]::Blocks
        $controls.Progress.Value = 100
        [System.Windows.Forms.Application]::DoEvents()

        $stream = $null
        try {
            # Keep the verified file locked until the interactive installer exits.
            $stream = [IO.File]::OpenRead($InstallerPath)
            $trusted = Test-MonitorInstaller -Stream $stream -Release $state.Release -OnChunk {
                [System.Windows.Forms.Application]::DoEvents()
                return (-not $state.Cancelled)
            }
            if ($state.Cancelled) {
                $stream.Dispose()
                return
            }
            if (-not $trusted) {
                $stream.Dispose()
                & $enterErrorState $Strings.VerificationFailedHeadline $Strings.VerificationFailedDetail $true
                return
            }

            $controls.Headline.Text = $Strings.LaunchingHeadline
            [System.Windows.Forms.Application]::DoEvents()
            $state.Phase = 'Verified'
            $state.Verified = $true
            $state.VerifiedStream = $stream
            $form.Close()
        } catch {
            if ($null -ne $stream) { $stream.Dispose() }
            if (-not $state.Cancelled) {
                & $enterErrorState $Strings.VerificationFailedHeadline $Strings.VerificationFailedDetail $true
            }
        }
    }

    $timer.Add_Tick({
        if ($state.Cancelled -or $null -eq $state.Process) { return }

        if ($state.Phase -eq 'Searching') {
            if (-not $state.Process.HasExited -or -not $state.SearchTask.IsCompleted) { return }
            $timer.Stop()
            try {
                if ($state.Process.ExitCode -eq 0) {
                    $response = ConvertFrom-Json -InputObject $state.SearchTask.GetAwaiter().GetResult()
                    $state.Release = Select-MonitorRelease -Response $response
                }
            } catch {
                # Invalid JSON and empty/unavailable catalogs both fall through to the other region.
                $state.Release = $null
            } finally {
                $state.Process.Dispose()
                $state.Process = $null
                $state.SearchTask = $null
            }
            & $startTransfer
            return
        }

        if ($state.TotalBytes -le 0) {
            $headerText = Read-TextFileShared -Path $HeadersPath
            $parsedTotal = Get-ContentLengthFromHeaders -HeaderContent $headerText
            if ($parsedTotal -gt 0) { $state.TotalBytes = $parsedTotal }
        }

        $downloaded = Get-FileByteLengthSafe -Path $InstallerPath
        $now = [DateTime]::UtcNow
        $elapsed = ($now - $state.SampleTime).TotalSeconds
        if ($elapsed -ge 0.45) {
            $delta = $downloaded - $state.SampleBytes
            if ($delta -ge 0) { $state.LastSpeedBps = $delta / $elapsed }
            $state.SampleBytes = $downloaded
            $state.SampleTime = $now
        }

        if ($downloaded -gt 0 -or $state.TotalBytes -gt 0) {
            $state.Phase = 'Downloading'
            $controls.Headline.Text = $Strings.DownloadingHeadline
            $controls.Detail.Text = Format-DownloadDetail -Strings $Strings -DownloadedBytes $downloaded -TotalBytes $state.TotalBytes
            $controls.Speed.Text = Format-TransferSpeed -BytesPerSecond $state.LastSpeedBps

            if ($state.TotalBytes -gt 0) {
                $pct = [int][Math]::Floor(($downloaded * 100.0) / $state.TotalBytes)
                $pct = [Math]::Min(99, [Math]::Max(0, $pct))
                if ($controls.Progress.Style -ne [System.Windows.Forms.ProgressBarStyle]::Blocks) {
                    $controls.Progress.Style = [System.Windows.Forms.ProgressBarStyle]::Blocks
                }
                $controls.Progress.Value = $pct
            }
        }

        if ($state.Process.HasExited) {
            $timer.Stop()
            $exitCode = $state.Process.ExitCode
            $state.Process.Dispose()
            $state.Process = $null

            if ($state.Cancelled) { return }
            if ($exitCode -ne 0 -or -not (Test-Path -LiteralPath $InstallerPath)) {
                & $enterErrorState $Strings.DownloadFailedHeadline ($Strings.DownloadFailedDetail -f $exitCode) $true
                return
            }

            & $verifyAndFinish
        }
    })

    $controls.RetryButton.Add_Click({
        & $startAttempt
    })

    $controls.CancelButton.Add_Click({
        $state.Cancelled = $true
        $timer.Stop()
        Stop-ProcessGracefully -Process $state.Process
        $state.Process = $null
        $form.Close()
    })

    $form.Add_FormClosing({
        if ($state.Phase -ne 'Verified') {
            $state.Cancelled = $true
            $timer.Stop()
            Stop-ProcessGracefully -Process $state.Process
            $state.Process = $null
        }
    })

    $applyIcons = {
        if ($null -eq $state.IconHandles) {
            $state.IconHandles = Set-FormBrandIcons -Form $form -LogoBitmap $logoBitmap
        } else {
            [void][CrealityMonitorNative]::SendMessage(
                $form.Handle,
                [CrealityMonitorNative]::WM_SETICON,
                [IntPtr][CrealityMonitorNative]::ICON_BIG,
                $state.IconHandles.BigIcon
            )
            [void][CrealityMonitorNative]::SendMessage(
                $form.Handle,
                [CrealityMonitorNative]::WM_SETICON,
                [IntPtr][CrealityMonitorNative]::ICON_SMALL,
                $state.IconHandles.SmallIcon
            )
        }
    }

    $form.Add_HandleCreated({
        & $applyIcons
    })

    $form.Add_Shown({
        & $applyIcons
        $form.Activate()
        if ($null -ne $OnFormReady) {
            & $OnFormReady $form $controls
        }
        & $startAttempt
    })

    try {
        [void]$form.ShowDialog()
        if ($state.Verified -and -not $state.Cancelled) {
            return $state.VerifiedStream
        }
        if ($null -ne $state.VerifiedStream) {
            $state.VerifiedStream.Dispose()
        }
        return $null
    } finally {
        $timer.Stop()
        $timer.Dispose()
        Stop-ProcessGracefully -Process $state.Process
        $form.Dispose()
        $logoBitmap.Dispose()
        if ($null -ne $state.IconHandles) {
            if ($state.IconHandles.BigIcon -ne [IntPtr]::Zero) { [void][CrealityMonitorNative]::DestroyIcon($state.IconHandles.BigIcon) }
            if ($state.IconHandles.SmallIcon -ne [IntPtr]::Zero) { [void][CrealityMonitorNative]::DestroyIcon($state.IconHandles.SmallIcon) }
        }
    }
}

function Invoke-MonitorInstallFlow {
    param(
        [int]$Language = 0,
        [string]$CurlPath = (Join-Path $PSScriptRoot 'curl.exe'),
        [string]$WorkingDirectory = $PSScriptRoot,
        [scriptblock]$StartDownload,
        [scriptblock]$LaunchInstaller,
        [scriptblock]$OnFormReady
    )

    $langCode = Resolve-MonitorLanguageCode -Language $Language
    $strings = Get-MonitorUiStrings -LangCode $langCode

    $downloadDirectory = Join-Path ([IO.Path]::GetTempPath()) ('CrealityMonitor-' + [guid]::NewGuid())
    $installerPath = Join-Path $downloadDirectory 'CrealityMonitorSetup.exe'
    $headersPath = Join-Path $downloadDirectory 'headers.txt'

    $verifiedStream = $null
    try {
        [void][IO.Directory]::CreateDirectory($downloadDirectory)
        $verifiedStream = Show-MonitorDownloadDialog `
            -Strings $strings `
            -LangCode $langCode `
            -CurlPath $CurlPath `
            -WorkingDirectory $WorkingDirectory `
            -InstallerPath $installerPath `
            -HeadersPath $headersPath `
            -StartDownload $StartDownload `
            -OnFormReady $OnFormReady

        if ($null -eq $verifiedStream) { return }

        if ($null -ne $LaunchInstaller) {
            & $LaunchInstaller $installerPath $WorkingDirectory
        } else {
            $setup = Start-Process -FilePath $installerPath -WorkingDirectory $WorkingDirectory -PassThru
            try {
                $setup.WaitForExit()
            } finally {
                $setup.Dispose()
            }
        }
    } finally {
        if ($null -ne $verifiedStream) {
            $verifiedStream.Dispose()
        }
        Remove-TempDownloadFiles -InstallerPath $installerPath -HeadersPath $headersPath
        Remove-Item -LiteralPath $downloadDirectory -ErrorAction SilentlyContinue
    }
}

if ($MyInvocation.InvocationName -ne '.') {
    Invoke-MonitorInstallFlow -Language $Language
}
