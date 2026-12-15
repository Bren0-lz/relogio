# Relógio (Waveshare ESP32-S3-Touch-AMOLED-2.06 + xiaozhi "Milla")

Firmware de relógio para a placa Waveshare ESP32-S3-Touch-AMOLED-2.06, feito sobre o
[xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) **v2.6.0** com o ESP-IDF **release/v6.1**, e
a assistente de voz "Milla".

O que tem:

- Mostrador "Solar Minimal" como tela inicial, página da Milla à direita e grade de apps
  (estilo celular) à esquerda. Os apps abrem em tela cheia e fecham arrastando o dedo para cima.
- Apps: Timer, Cronômetro, Sistema, Configurações (tela, som, redes Wi-Fi salvas, reiniciar,
  desligar) e Atualizar (recebe firmware novo pelo Wi-Fi).
- Fluidez: QSPI a 80 MHz, buffers de desenho na RAM interna com DMA, FreeRTOS a 1000 Hz, LVGL a
  cada 16 ms e fontes grandes geradas no tamanho certo (sem ampliar na hora).
- Energia: tela apagada + light sleep automático (CPU a 40 MHz), timers do LVGL pausados com a
  tela apagada, toque lido só quando o chip avisa (interrupção), corte da alimentação do painel.

O código fica **fora do OneDrive** de propósito: a compilação cria dezenas de milhares de arquivos.

## Estrutura

- `firmware/esp32-s3-touch-amoled-2.06/`: **todo o código da placa (edite aqui)**.
- `build.ps1`: baixa o xiaozhi-esp32 v2.6.0 em `xiaozhi-esp32/` se ainda não existir, copia
  `firmware/` para dentro dele e compila. A pasta `xiaozhi-esp32/` não vai para o GitHub.
  Antes de compilar ele também esvazia o som `wificonfig.ogg` (pt-BR), para o relógio não falar
  ao entrar no modo de configuração do Wi-Fi.
- `flash_em_partes.py`: grava pelo USB sem apagar a NVS.
- `atualizar_wifi.ps1`: grava pelo Wi-Fi.
- `pc/`: controle do PC pela Milla.

## Comandos (PowerShell, nesta pasta)

Compilar (português, sem wake word):

    powershell -ExecutionPolicy Bypass -File build.ps1

Gravar pelo USB, em partes (o relógio aparece como **COM5** neste PC). Não apaga a NVS, então
Wi-Fi, cadastro e configurações continuam:

    python flash_em_partes.py COM5
    python flash_em_partes.py COM5 --so-app      # mais rápido, só o app

Depois de gravar pelo USB: segure o botão de ligar 4 s e ligue de novo (ou tire e ponha o cabo).

Gravar pelo Wi-Fi (sem cabo): no relógio, arraste para a direita até a grade de Apps e toque em
"Atualizar". Ele mostra IP e código. Então:

    powershell -ExecutionPolicy Bypass -File atualizar_wifi.ps1 -Ip <IP> -Codigo <código>

A imagem nova só é confirmada depois de 1 minuto funcionando; se travar antes disso, o
bootloader volta para a versão anterior no próximo reinício.

Voltar o relógio exatamente a como estava em 14/12 (backup completo):

    python -m esptool --port COM5 write-flash 0 "$env:USERPROFILE\OneDrive\Documents\Relogio\backup_flash\flash_completa_32MB.bin"

## Onde está cada coisa

Tudo da placa em `firmware/esp32-s3-touch-amoled-2.06/`:

- `esp32-s3-touch-amoled-2.06.cc`: placa. AXP2101 (carga 4,2 V / 150 mA, botão de ligar,
  ALDO2 = alimentação do painel), RTC PCF85063, toque (FT6146 em 0x38 ou CST820B em 0x15),
  tela apagada + light sleep automático (task `watch_standby`), corte do ALDO2 depois de 15 s
  apagada, confirmação do OTA em 1 min, ferramentas MCP `self.watch.*`.
- `watch_ui.cc/.h`: interface. Páginas Apps <- Relógio "Solar Minimal" -> Milla (rosto). Os apps
  ficam na grade (`RegisterApps`) e abrem em tela cheia (`OpenApp`); arrastar para cima fecha.
  **Todo app novo vai para a grade.**
- `font_watch_digits_96.c` / `_84.c`: números grandes (Montserrat Medium, gerados com
  lv_font_conv, só dígitos, `:` e `-`).
- `watch_ota.cc/.h`: servidor de atualização pelo Wi-Fi (porta 8080, `POST /update`, cabeçalho
  `X-Codigo`).
- `config.json`: liga `CONFIG_PM_ENABLE`, tickless idle, FreeRTOS a 1000 Hz, LVGL a 16 ms e a
  fonte Montserrat 48 (ícones da grade).

Regras do `xiaozhi-esp32/AGENTS.md`: não editar `managed_components/`, `sdkconfig`, `build/`.
Nunca subir o backup da flash nem `pc/config.json`: têm a senha do Wi-Fi e o token do xiaozhi.

## Controle do PC pela Milla (`pc/`)

1. `python -m pip install --user websockets` (já instalado neste PC).
2. Copie `pc/config.exemplo.json` para `pc/config.json` e cole o endpoint do painel do xiaozhi.me
   (agente da Milla -> ponto de acesso MCP). O token fica só nesse arquivo.
3. Rode `pc/iniciar_milla_pc.bat` e veja "Conectado ao xiaozhi como '<nome>'" em `pc/milla_pc.log`.
4. Teste por voz: "como está o desktop?".
5. Para iniciar com o Windows: Win+R, `shell:startup`, ponha um atalho do `.bat` lá.

Ferramentas: `<nome>_controlar`, `<nome>_abrir` (só o que está em `pc/atalhos.json`) e
`<nome>_status`. Não rodar com `python -I` (desliga os pacotes `--user`).

## Ideias ainda não feitas

- Levantar o pulso para acender e falar com a Milla (IMU QMI8658) + contador de passos.
- Alerta do Claude Code no pulso (hook Stop/Notification).
- Página "Limites das IAs" (o plano antigo, `PLANOS.md`, ficou no outro PC).
- Modo intérprete; desligar o Wi-Fi depois de muito tempo em repouso; tela sempre ligada (AOD).
