# Espera a placa aparecer numa porta USB e grava o firmware já compilado em
# pedaços (método que funciona nesta placa).
# Uso:  powershell -ExecutionPolicy Bypass -File gravar.ps1
$ErrorActionPreference = 'Continue'
Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue
$env:IDF_PATH = 'C:\esp\esp-idf'
. C:\esp\esp-idf\export.ps1 | Out-Null

$deadline = (Get-Date).AddMinutes(30)
while ((Get-Date) -lt $deadline) {
    $port = [System.IO.Ports.SerialPort]::GetPortNames() | Where-Object { $_ -ne 'COM1' } | Select-Object -First 1
    if (-not $port) { Start-Sleep 2; continue }
    # a porta precisa ficar estável por alguns segundos
    Start-Sleep 5
    if (-not ([System.IO.Ports.SerialPort]::GetPortNames() -contains $port)) { continue }
    Write-Host "Placa encontrada em $port, gravando..."
    python $PSScriptRoot\flash_em_partes.py $port
    if ($LASTEXITCODE -eq 0) { exit 0 }
    Write-Host "Falhou, tentando de novo em 5 s..."
    Start-Sleep 5
}
Write-Host "Tempo esgotado: a placa não apareceu."
exit 1
