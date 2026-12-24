"""Grava o firmware no relógio pelo USB, em pedaços pequenos (a gravação inteira falha nesta placa).

Uso (com o ambiente do ESP-IDF ativo ou só com o esptool instalado):
    python flash_em_partes.py COM5              # bootloader, partições, app e assets
    python flash_em_partes.py COM5 --sem-assets # pula os 8 MB de assets (mais rápido)
    python flash_em_partes.py COM5 --so-app     # só o app (+ otadata, para voltar a dar boot no ota_0)

Nunca grava a NVS (0x9000): o relógio continua com o Wi-Fi, o cadastro no xiaozhi e as configurações.
No último bloco, faz hard-reset automático para o relógio já subir com o firmware novo.
"""
import json
import os
import subprocess
import sys
import tempfile

RAIZ = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.join(RAIZ, "xiaozhi-esp32", "build")
PEDACO = 512 * 1024
TENTATIVAS = 4
NVS = (0x9000, 0x4000)


def esptool(porta, args, flash_settings, after="no-reset"):
    cmd = [sys.executable, "-m", "esptool", "--chip", "esp32s3", "--port", porta,
           "--after", after, "write-flash",
           "--flash-mode", flash_settings["flash_mode"],
           "--flash-freq", flash_settings["flash_freq"],
           "--flash-size", flash_settings["flash_size"], *args]
    return subprocess.run(cmd, capture_output=True, text=True)


def main():
    if len(sys.argv) < 2 or sys.argv[1].startswith("-"):
        sys.exit(__doc__)
    porta = sys.argv[1]
    opcoes = set(sys.argv[2:])

    with open(os.path.join(BUILD, "flasher_args.json"), encoding="utf-8") as f:
        flasher = json.load(f)
    arquivos = {int(k, 16): os.path.join(BUILD, v) for k, v in flasher["flash_files"].items()}
    flash_settings = flasher["flash_settings"]

    app_off = int(flasher["app"]["offset"], 16)
    otadata_off = int(flasher["otadata"]["offset"], 16) if "otadata" in flasher else None
    escolhidos = {}
    for off, caminho in sorted(arquivos.items()):
        if NVS[0] <= off < NVS[0] + NVS[1]:
            continue
        nome = os.path.basename(caminho)
        if "--so-app" in opcoes and off not in (app_off, otadata_off):
            continue
        if "--sem-assets" in opcoes and "assets" in nome:
            continue
        escolhidos[off] = caminho

    total = sum(os.path.getsize(p) for p in escolhidos.values())
    gravado = 0
    with tempfile.TemporaryDirectory(prefix="flash_partes_") as tmp:
        for off, caminho in sorted(escolhidos.items()):
            with open(caminho, "rb") as f:
                dados = f.read()
            nome = os.path.basename(caminho)
            print(f"{nome}: {len(dados) // 1024} KB em 0x{off:x}")
            for i in range(0, len(dados), PEDACO):
                parte = dados[i:i + PEDACO]
                arq = os.path.join(tmp, f"parte_{off + i:08x}.bin")
                with open(arq, "wb") as f:
                    f.write(parte)
                ultimo = (gravado + len(parte) == total)
                for t in range(1, TENTATIVAS + 1):
                    r = esptool(porta, [hex(off + i), arq], flash_settings,
                                after="hard-reset" if ultimo else "no-reset")
                    if r.returncode == 0:
                        break
                    print(f"  0x{off + i:08x}: falhou (tentativa {t})\n{(r.stdout + r.stderr)[-500:]}")
                else:
                    sys.exit(f"Não consegui gravar 0x{off + i:08x}. Rode de novo.")
                gravado += len(parte)
                print(f"  0x{off + i:08x} ok  ({gravado * 100 // total}%)")

    print("\nPronto. O relógio foi reiniciado com o novo firmware"
          " (se não acender sozinho, segure o botão de ligar por 4 s).")


if __name__ == "__main__":
    main()
