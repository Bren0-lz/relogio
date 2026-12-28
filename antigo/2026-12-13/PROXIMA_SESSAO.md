# Prompt para continuar o trabalho no relógio

Copie tudo abaixo da linha e cole numa nova sessão do Claude Code aberta em `C:\Users\Breno\Documents\relogio`.

---

Vamos continuar o trabalho no meu relógio. Responda sempre em português (pt-BR). Contexto:

## Hardware e projeto
- Placa: **Waveshare ESP32-S3-Touch-AMOLED-2.06** (ESP32-S3R8, AMOLED CO5300 via driver SH8601 em QSPI,
  touch FT3168, PMIC AXP2101, RTC PCF85063, IMU QMI8658, codecs ES8311/ES7210).
- Firmware: **xiaozhi-esp32** (assistente de voz "Milla", servidor oficial `api.tenclass.net` = xiaozhi.me),
  em `xiaozhi-esp32/`. Todo o código da placa fica em
  `xiaozhi-esp32/main/boards/waveshare/esp32-s3-touch-amoled-2.06/`
  (`esp32-s3-touch-amoled-2.06.cc` = placa/energia/ferramentas MCP; `watch_ui.cc` = páginas do relógio).
- Siga o `xiaozhi-esp32/AGENTS.md` (não editar `managed_components/`, `sdkconfig`, `build/`).
- Compilar: `powershell -ExecutionPolicy Bypass -File build.ps1` (ESP-IDF 6.1 em `C:\esp\esp-idf`, pt-BR, sem wake word).
- Gravar: o método que funciona nesta placa é **em partes**: com o ambiente do IDF ativo,
  `python flash_em_partes.py COM3` (o relógio aparece como COM3, VID 303A). Depois é preciso reiniciar
  o relógio (segurar o botão de ligar 4 s e ligar de novo, ou tirar e pôr o cabo).
- `PLANOS.md` tem o plano pausado da página "Limites das IAs" (escondida por `WATCH_ENABLE_LIMITS_PAGE 0`).

## O que foi feito em 13/12/2026

### 1. Carga da bateria (GRAVADO no relógio)
Na classe `Pmic` (AXP2101): tensão final de carga `0x64 = 0x03` (4,2 V; antes 0x02 = 4,1 V) e corrente
`0x62 = 0x06` (150 mA; antes 400 mA). Motivo: a bateria real mede ~150-200 mAh, não 400 mAh
(issue https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-2.06/issues/6). Codificação conferida na
XPowersLib. Falta observar se chega a 100% e se a autonomia melhorou.

### 2. Corte de energia da tela no repouso (GRAVADO, ainda NÃO CONFIRMADO visualmente)
- Pelo esquema oficial: ALDO2 do AXP2101 é o pull-up do `DSI_PWR_EN` (alimentação do painel). Touch e a
  lógica do painel ficam no VCC3V3/DCDC1, então o toque continua acordando o relógio.
- `Pmic::SetPanelPower(bool)` (reg 0x90 bit1). `CustomLcdDisplay::CutPanelPower()` corta o ALDO2;
  a task de standby chama isso depois de `kPanelPowerCutUs` = 15 s em repouso.
- `PanelWake()`: se a energia foi cortada, religa o ALDO2, espera 20 ms, faz `esp_lcd_panel_reset` +
  `esp_lcd_panel_init` + `invert_color(false)` + `mirror(mirror_x_, mirror_y_)` (~300 ms); senão usa o
  SLPOUT rápido de antes. Logs: "Panel supply OFF (ALDO2)" / "Panel supply ON, panel re-initialized".
- **Pendente:** eu ia perguntar ao usuário se, depois de >15 s apagada, a tela volta normal ao tocar
  (sem clarão branco, sem imagem espelhada/deslocada, sem cores erradas) e se acende rápido.
  Também testar acordar pelo botão de ligar e pelo alarme do timer depois do corte.
- Atenção: **não dá para ver esses logs pelo USB**: em light sleep o USB-Serial-JTAG some (a porta COM3
  dá erro "dispositivo não está funcionando") e só volta depois que os logs do despertar já passaram.
  Para ver, seria preciso guardar um contador/último evento em RAM/NVS e mostrar na página Sistema, ou
  logar pela UART.

### 3. Controle do PC pela Milla (feito no PC; falta o usuário configurar)
- Primeira versão (servidor HTTP na rede local + ferramentas `self.pc.*` no firmware) foi **descartada e
  apagada**: só um PC, só na rede de casa, dependia de IP e de porta aberta.
- Versão atual: `pc/milla_pc.py` conecta (conexão de saída) ao **ponto de acesso MCP do xiaozhi**
  (`wss://api.xiaozhi.me/mcp/?token=...`) e fala JSON-RPC MCP direto (initialize, tools/list, tools/call,
  ping), com reconexão e backoff. Cada PC usa um `nome_pc` e as ferramentas saem com prefixo:
  `<nome>_controlar` (bloquear, play_pause, proxima, anterior, volume, volume_mais, volume_menos, mudo,
  desligar_tela, suspender — este pede confirmação), `<nome>_abrir` (só nomes de `pc/atalhos.json`) e
  `<nome>_status` (CPU, RAM, tempo ligado, hora, bateria, atalhos). Nada de comando livre.
- Arquivos: `pc/milla_pc.py`, `pc/config.exemplo.json`, `pc/atalhos.json`, `pc/iniciar_milla_pc.bat`
  (pythonw, sem janela), log em `pc/milla_pc.log`. Dependência: `python -m pip install --user websockets`
  (já instalada neste desktop). Não rodar com `python -I` (desliga os pacotes `--user`).
- Testado só com um servidor falso local (2 conexões simultâneas atendidas). O `mcp_pipe.py` oficial
  (78/mcp-calculator) também abre uma conexão por serviço no mesmo endpoint, então vários PCs devem funcionar.
- O firmware atual **não tem** mais ferramentas de PC; o build atual é equivalente ao que está gravado.
- **Pendente (usuário):** pegar o endpoint MCP no painel do xiaozhi.me (agente da Milla → ponto de acesso MCP),
  criar `pc/config.json` a partir do exemplo (token fica só no arquivo, não mandar no chat), rodar
  `iniciar_milla_pc.bat`, ver "Conectado ao xiaozhi como '<nome>'" no log e testar por voz
  ("como está o desktop?"). Depois: pôr o `.bat` para iniciar com o Windows e instalar nos outros PCs
  (notebook de casa, notebook do trabalho — conferir a política da empresa).

## Ideias sugeridas e ainda não feitas
- Levantar o pulso para acender e falar com a Milla (IMU QMI8658 não é usado hoje) + contador de passos.
- Alerta do Claude Code no pulso (hook Stop/Notification → relógio acende e mostra o aviso).
- Modo intérprete; desconectar o Wi-Fi após muito tempo em repouso; tela sempre ligada (AOD);
  conferir se o console USB-Serial-JTAG secundário (`CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG=y`)
  atrapalha o light sleep.

Comece me perguntando como ficou o teste da tela (item 2) e se já configurei o `pc/config.json` (item 3).
