# Host-only TinyUSB stub: no device family is selected by the SDK here.
$ErrorActionPreference = 'Stop'
$exe = Join-Path ([IO.Path]::GetTempPath()) ("link_tx_" + [guid]::NewGuid() + '.exe')
Push-Location "$PSScriptRoot/../../firmware"
try {
    gcc -std=c11 -DCFG_TUSB_MCU=0 -Itests -Isrc tests/link_tx.c src/link.c src/protocol.c -o $exe
    if ($LASTEXITCODE) { throw 'link_tx compile failed' }
    & $exe
    if ($LASTEXITCODE) { throw 'link_tx check failed' }
    'link_tx checks passed'
} finally {
    Pop-Location
    if (Test-Path -LiteralPath $exe) { Remove-Item -LiteralPath $exe }
}
