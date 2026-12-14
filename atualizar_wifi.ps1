# Manda o firmware compilado para o relógio pelo Wi-Fi (sem cabo).
#
# No relógio: arraste para a direita até a grade de Apps e toque em "Atualizar" (ou Configurações ->
# "Atualizar pelo Wi-Fi").
# Ele mostra o IP e um código de 4 dígitos. Depois rode:
#   powershell -ExecutionPolicy Bypass -File atualizar_wifi.ps1 -Ip 192.168.0.50 -Codigo 1234
# (sem os parâmetros, o script pergunta). O PC e o relógio precisam estar na mesma rede.
param(
    [string]$Ip,
    [string]$Codigo,
    [string]$Arquivo = "$PSScriptRoot\xiaozhi-esp32\build\xiaozhi.bin"
)
$ErrorActionPreference = "Stop"

if (-not (Test-Path $Arquivo)) {
    throw "Não achei $Arquivo. Compile antes com build.ps1."
}
if (-not $Ip) { $Ip = Read-Host "IP mostrado no relógio" }
if (-not $Codigo) { $Codigo = Read-Host "Código mostrado no relógio" }

$tamanho = (Get-Item $Arquivo).Length
Write-Host ("Enviando {0} ({1:N0} KB) para {2}..." -f (Split-Path $Arquivo -Leaf), ($tamanho / 1KB), $Ip)

$resposta = & curl.exe -sS --max-time 300 `
    -H "X-Codigo: $Codigo" `
    -H "Content-Type: application/octet-stream" `
    --data-binary "@$Arquivo" `
    -w "`n%{http_code}" `
    "http://${Ip}:8080/update"
if ($LASTEXITCODE -ne 0) {
    throw "Não consegui falar com o relógio em ${Ip}:8080 (curl $LASTEXITCODE). Ele está na tela de atualização e na mesma rede?"
}
$linhas = $resposta -split "`n"
$status = $linhas[-1].Trim()
$texto = ($linhas[0..($linhas.Count - 2)] -join "`n").Trim()
Write-Host "Relógio respondeu ($status): $texto"
if ($status -ne "200") { exit 1 }
Write-Host "O relógio vai reiniciar sozinho com o firmware novo."
