[CmdletBinding()]
param(
    [string]$OutputDir = (Join-Path $PSScriptRoot '..\vendor\weasel'),
    [switch]$WithRimeIce,
    [switch]$RegisterSystem
)

$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath($OutputDir)
if (Test-Path $root) { throw "Output directory already exists: $root. Choose a new directory to avoid overwriting user data." }
foreach ($command in @('gh', '7z')) {
    if (-not (Get-Command $command -ErrorAction SilentlyContinue)) { throw "$command is required." }
}
if ($WithRimeIce -and -not (Get-Command git -ErrorAction SilentlyContinue)) { throw 'git is required for -WithRimeIce.' }
if (Get-Process WeaselServer -ErrorAction SilentlyContinue) { throw 'Stop all WeaselServer processes before bundling: deployment can affect a running server.' }
$temp = Join-Path ([IO.Path]::GetTempPath()) ('goingthrough-weasel-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $temp | Out-Null
$key = 'HKCU:\Software\Rime\Weasel'
$hadKey = Test-Path $key
$oldValue = $null
$hadValue = $false
$registryChanged = $false
try {
    & gh release download --repo rime/weasel --pattern '*installer.exe' --dir $temp
    if ($LASTEXITCODE -ne 0) { throw 'Could not download the latest Weasel release installer.' }
    $installer = @(Get-ChildItem $temp -Filter '*installer.exe')
    if ($installer.Count -ne 1) { throw 'Expected exactly one Weasel installer.' }
    New-Item -ItemType Directory -Path $root | Out-Null
    & 7z x -y -aos "-o$root" $installer[0].FullName | Out-Null
    if ($LASTEXITCODE -ne 0) { throw 'Failed to extract the Weasel installer.' }
    foreach ($relative in @('WeaselServer.exe', 'WeaselSetup.exe', 'WeaselDeployer.exe', 'rime.dll', 'data\luna_pinyin_simp.schema.yaml')) {
        if (-not (Test-Path (Join-Path $root $relative))) { throw "Missing release asset: $relative" }
    }
    $usr = Join-Path $root 'usr'
    New-Item -ItemType Directory -Path $usr | Out-Null
    $schema = 'luna_pinyin_simp'
    if ($WithRimeIce) {
        $ice = Join-Path $temp 'rime-ice'
        & git clone --depth 1 https://github.com/iDvel/rime-ice.git $ice
        if ($LASTEXITCODE -ne 0) { throw 'Could not clone rime-ice.' }
        Get-ChildItem $ice -Force | Where-Object { $_.Name -ne '.git' } | Copy-Item -Destination $usr -Recurse -Force
        $schema = 'rime_ice'
    }
    [IO.File]::WriteAllText((Join-Path $usr 'default.custom.yaml'), "patch:`n  schema_list:`n    - schema: $schema`n", [Text.UTF8Encoding]::new($false))
    $theme = @'
patch:
  "style/+":
    color_scheme: gnome_adwaita_dark
    font_face: "Segoe UI, Microsoft YaHei UI"
    label_font_face: "Segoe UI"
    comment_font_face: "Segoe UI, Microsoft YaHei UI"
    font_point: 12
    label_font_point: 11
    comment_font_point: 11
    horizontal: true
    label_format: "%s."
  "style/layout/+":
    border_width: 1
    margin_x: 12
    margin_y: 10
    spacing: 8
    candidate_spacing: 14
    hilite_spacing: 4
    hilite_padding: 5
    hilite_padding_x: 8
    hilite_padding_y: 4
    corner_radius: 12
    round_corner: 7
    min_width: 160
    shadow_radius: 10
    shadow_offset_x: 0
    shadow_offset_y: 4
  "preset_color_schemes/gnome_adwaita_dark":
    name: "GNOME Adwaita Dark"
    back_color: 0x322C2C
    border_color: 0x4C4545
    shadow_color: 0x66000000
    text_color: 0xC0B8B8
    hilited_text_color: 0xFFFFFF
    hilited_back_color: 0x322C2C
    label_color: 0x968E8E
    candidate_text_color: 0xF0EEEE
    comment_text_color: 0x96999A
    hilited_label_color: 0xFFE8D6
    hilited_candidate_text_color: 0xFFFFFF
    hilited_candidate_back_color: 0xE48435
    hilited_comment_text_color: 0xFFEFE2
'@
    [IO.File]::WriteAllText((Join-Path $usr 'weasel.custom.yaml'), $theme, [Text.UTF8Encoding]::new($false))
    if ($hadKey) {
        $item = Get-Item $key
        $hadValue = $item.GetValueNames() -contains 'RimeUserDir'
        if ($hadValue) {
            $oldValue = $item.GetValue('RimeUserDir', $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
            $oldKind = $item.GetValueKind('RimeUserDir')
        }
    }
    New-Item $key -Force | Out-Null
    Set-ItemProperty $key -Name RimeUserDir -Value $usr -Type String
    $registryChanged = $true
    $deployer = Start-Process -FilePath (Join-Path $root 'WeaselDeployer.exe') -ArgumentList '/deploy' -WorkingDirectory $root -Wait -PassThru
    if ($deployer.ExitCode -ne 0 -or -not (Test-Path (Join-Path $usr 'build\default.yaml'))) { throw "Weasel deployment failed (exit $($deployer.ExitCode))." }
    if ($RegisterSystem) {
        Write-Warning 'RegisterSystem modifies system-wide TSF registration and the current user Weasel directory.'
        $setup = Start-Process -FilePath (Join-Path $root 'WeaselSetup.exe') -ArgumentList '/s' -WorkingDirectory $root -Wait -PassThru
        if ($setup.ExitCode -ne 0) { throw "Weasel registration failed (exit $($setup.ExitCode)). Run this command elevated." }
        $registryChanged = $false
    }
    Write-Host "Weasel bundle ready: $root"
} finally {
    if ($registryChanged) {
        if ($hadValue) { (Get-Item $key).SetValue('RimeUserDir', $oldValue, $oldKind) }
        else { Remove-ItemProperty $key -Name RimeUserDir -ErrorAction SilentlyContinue }
    }
    if (Test-Path $temp) { Remove-Item $temp -Recurse -Force }
}
