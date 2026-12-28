# Grava o firmware do relógio na placa (Waveshare ESP32-S3-Touch-AMOLED-2.06).
# Uso:  powershell -ExecutionPolicy Bypass -File flash.ps1 COM3
#       powershell -ExecutionPolicy Bypass -File flash.ps1 COM3 -Backup   (salva o firmware atual antes)
#       powershell -ExecutionPolicy Bypass -File flash.ps1 COM3 -Manual   (placa já em modo de gravação:
#                                                                          desligue, segure BOOT e ligue)
param(
    [Parameter(Mandatory = $true)][string]$Port,
    [switch]$Backup,
    [switch]$Manual
)
$ErrorActionPreference = 'Stop'
Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue
$env:IDF_PATH = 'C:\esp\esp-idf'
. C:\esp\esp-idf\export.ps1 | Out-Null
Set-Location $PSScriptRoot\xiaozhi-esp32

if ($Backup) {
    $file = Join-Path $PSScriptRoot ("backup-fabrica-{0:yyyyMMdd-HHmm}.bin" -f (Get-Date))
    Write-Host "Salvando o firmware atual (32 MB) em $file ..."
    python -m esptool --chip esp32s3 -p $Port -b 921600 read-flash 0 0x2000000 $file
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

if ($Manual) {
    # A placa já está no modo de gravação: não tenta resetar antes nem depois.
    Set-Location build
    python -m esptool --chip esp32s3 -p $Port -b 460800 --before no-reset --after no-reset write-flash '@flash_args'
} else {
    # 460800 baud: um pouco mais lento, mas mais tolerante a cabos/conexões instáveis
    idf.py -p $Port -b 460800 flash
}
exit $LASTEXITCODE
