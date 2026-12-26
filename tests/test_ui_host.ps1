param(
    [string]$Simulator = 'C:\work\3.16\ESP3.49V2\simulator',
    [string]$Build = 'C:\work\3.16\ESP3.49V2\build\desktop'
)
$ErrorActionPreference = 'Stop'
$main = Join-Path (Split-Path $PSScriptRoot -Parent) 'main'
$temp = Join-Path ([System.IO.Path]::GetTempPath()) ("lcd216-ui-test-" + [guid]::NewGuid())
try {
    New-Item -ItemType Directory -Path $temp | Out-Null
    $exe = Join-Path $temp 'test_ui.exe'
    $fonts = Get-ChildItem -LiteralPath $main -Filter 'lv_font_zh*.c' | ForEach-Object { $_.FullName }
    $args = @('-std=gnu11', '-O1', '-DLV_CONF_SKIP', '-DLV_COLOR_DEPTH=16',
              '-DLV_DPI_DEF=130', '-DLV_USE_STDLIB_MALLOC=LV_STDLIB_CLIB',
              '-I', (Join-Path $Build 'lvgl'), '-I', $Simulator,
              '-I', (Join-Path $Simulator 'amoled216'), '-I', $main,
              (Join-Path $PSScriptRoot 'test_ui_host.c'), (Join-Path $main 'hjh_splash.c'))
    $args += $fonts
    $args += @((Join-Path $Build 'liblvgl.a'), '-o', $exe)
    & gcc @args
    if ($LASTEXITCODE -ne 0) { throw 'UI host test compilation failed' }
    & $exe
    if ($LASTEXITCODE -ne 0) { throw 'UI host tests failed' }
} finally {
    if (Test-Path -LiteralPath $temp) {
        Remove-Item -LiteralPath $temp -Recurse -Force
    }
}
