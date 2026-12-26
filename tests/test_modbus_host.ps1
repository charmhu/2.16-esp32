$ErrorActionPreference = 'Stop'
$temp = Join-Path ([System.IO.Path]::GetTempPath()) ("lcd216-test-" + [guid]::NewGuid())
try {
    New-Item -ItemType Directory -Path $temp | Out-Null
    New-Item -ItemType Directory -Path (Join-Path $temp 'driver') | Out-Null
    New-Item -ItemType Directory -Path (Join-Path $temp 'freertos') | Out-Null
    $headers = @('driver\gpio.h', 'driver\uart.h', 'esp_log.h', 'esp_err.h',
                 'nvs.h', 'nvs_flash.h', 'freertos\FreeRTOS.h',
                 'freertos\queue.h', 'freertos\task.h')
    foreach ($header in $headers) {
        Set-Content -LiteralPath (Join-Path $temp $header) -Value '' -Encoding ASCII
    }
    $exe = Join-Path $temp 'test_modbus.exe'
    & gcc -std=c11 -I $temp (Join-Path $PSScriptRoot 'test_modbus_host.c') -o $exe
    if ($LASTEXITCODE -ne 0) { throw 'Modbus host test compilation failed' }
    & $exe
    if ($LASTEXITCODE -ne 0) { throw 'Modbus host tests failed' }
} finally {
    if (Test-Path -LiteralPath $temp) {
        Remove-Item -LiteralPath $temp -Recurse -Force
    }
}
