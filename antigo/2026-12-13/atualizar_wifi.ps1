# Envia o firmware compilado para o relógio pelo Wi-Fi (sem cabo).
#
# No relógio: Configurações > "Atualizar pelo Wi-Fi". A tela mostra o IP e um código.
# No PC (mesma rede):
#   powershell -ExecutionPolicy Bypass -File atualizar_wifi.ps1 -Ip 192.168.1.50 -Codigo 1234
#
# Atualiza só o programa (xiaozhi.bin). Mudanças nos assets (fontes, sons, emojis)
# ainda precisam do cabo USB (gravar.ps1).
param(
    [Parameter(Mandatory = $true)][string]$Ip,
    [Parameter(Mandatory = $true)][string]$Codigo
)
$ErrorActionPreference = 'Stop'
$bin = Join-Path $PSScriptRoot 'xiaozhi-esp32\build\xiaozhi.bin'
if (-not (Test-Path $bin)) {
    Write-Host "Não achei $bin. Compile antes com build.ps1."
    exit 1
}
$size = [math]::Round((Get-Item $bin).Length / 1MB, 2)
Write-Host "Enviando xiaozhi.bin ($size MB) para $Ip ..."
# curl.exe já vem no Windows 10/11
& curl.exe --fail-with-body --show-error --max-time 300 `
    -H "X-Codigo: $Codigo" -H "Content-Type: application/octet-stream" `
    --data-binary "@$bin" "http://${Ip}:8080/update"
if ($LASTEXITCODE -ne 0) {
    Write-Host "`nFalhou. Confira o IP, o código e se a tela de atualização ainda está aberta no relógio."
    exit $LASTEXITCODE
}
Write-Host "`nPronto. O relógio vai reiniciar com o firmware novo."
