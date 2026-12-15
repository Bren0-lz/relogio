# Compila o firmware do relógio (Waveshare ESP32-S3-Touch-AMOLED-2.06), em português e sem wake word.
# Uso: powershell -ExecutionPolicy Bypass -File build.ps1
# Edite o código em firmware\esp32-s3-touch-amoled-2.06\ (não na cópia dentro do xiaozhi-esp32).
# Resultado: xiaozhi-esp32\build\xiaozhi.bin (app) e xiaozhi-esp32\build\merged-binary.bin (flash inteira).
$ErrorActionPreference = "Stop"
$raiz = $PSScriptRoot
$idf = if ($env:IDF_PATH) { $env:IDF_PATH } else { "C:\esp\esp-idf" }

if (-not (Get-Command idf.py -ErrorAction SilentlyContinue)) {
    Write-Host "Ativando o ESP-IDF em $idf ..."
    $ErrorActionPreference = "Continue"
    . "$idf\export.ps1" *> $null
    $ErrorActionPreference = "Stop"
}

# O código da placa fica em firmware\ (é o que vai para o GitHub). O xiaozhi-esp32 é só a base do
# fabricante, na versão fixa abaixo; se não existir, é baixado. A pasta da placa é copiada para ele
# antes de compilar.
$xiaozhiCommit = "4de00aed740595a8713b01f8332b9b2cf30685bc"  # xiaozhi-esp32 v2.6.0
$xiaozhi = "$raiz\xiaozhi-esp32"
if (-not (Test-Path "$xiaozhi\main")) {
    Write-Host "Baixando o xiaozhi-esp32 v2.6.0 ..."
    git init -q $xiaozhi
    git -C $xiaozhi remote add origin https://github.com/78/xiaozhi-esp32.git
    git -C $xiaozhi fetch -q --depth 1 origin $xiaozhiCommit
    if ($LASTEXITCODE -ne 0) { throw "Não consegui baixar o xiaozhi-esp32." }
    git -C $xiaozhi checkout -q FETCH_HEAD
}
$placa = "$xiaozhi\main\boards\waveshare\esp32-s3-touch-amoled-2.06"
robocopy "$raiz\firmware\esp32-s3-touch-amoled-2.06" $placa /MIR /NJH /NJS /NFL /NDL /NP | Out-Null
if ($LASTEXITCODE -ge 8) { throw "Falha ao copiar firmware\ para o xiaozhi-esp32 (robocopy $LASTEXITCODE)." }

# Sem a fala do modo de configuração do Wi-Fi: o som vira um arquivo vazio, e o xiaozhi não toca
# som vazio (Application::Alert). As instruções do modo continuam aparecendo na tela.
$somWifi = "$xiaozhi\main\assets\locales\pt-BR\wificonfig.ogg"
if ((Test-Path $somWifi) -and (Get-Item $somWifi).Length -gt 0) {
    [System.IO.File]::WriteAllBytes($somWifi, [byte[]]@())
}

Push-Location $xiaozhi
try {
    python scripts/build.py waveshare/esp32-s3-touch-amoled-2.06 `
        --name esp32-s3-touch-amoled-2.06 `
        --language pt-BR `
        --wake-word disabled
    if ($LASTEXITCODE -ne 0) { throw "A compilação falhou (código $LASTEXITCODE)." }
    $bin = Get-Item "build\xiaozhi.bin"
    Write-Host ""
    Write-Host ("Pronto: {0} ({1:N0} KB)" -f $bin.FullName, ($bin.Length / 1KB))
} finally {
    Pop-Location
}
