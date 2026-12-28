# Compila o firmware do relógio (xiaozhi + tela de relógio) para a placa
# Waveshare ESP32-S3-Touch-AMOLED-2.06. Sem palavra de ativação: fale com a Milla
# tocando no rosto dela ou no botão BOOT.
# Uso:  powershell -ExecutionPolicy Bypass -File build.ps1
#
# (Para voltar a usar "oi Milla": tire CONFIG_WAKE_WORD_DISABLED=y do config.json
#  da placa e rode wake_word.py no sdkconfig antes do "idf.py build", como antes.)
$ErrorActionPreference = 'Stop'
Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue
$env:IDF_PATH = 'C:\esp\esp-idf'
. C:\esp\esp-idf\export.ps1
Set-Location $PSScriptRoot\xiaozhi-esp32

# Configura e compila a placa pelo script oficial (pt-BR)
python scripts/build.py waveshare/esp32-s3-touch-amoled-2.06 --language pt-BR
exit $LASTEXITCODE
