"""Grava o firmware em pedaços curtos.

Nesta placa, um watchdog reinicia o chip ~9-11 s depois de entrar no modo de
gravação. Gravando em pedaços de 256 KB (cada um leva poucos segundos e reconecta
do zero), a gravação termina antes do reinício.

Uso (com o ambiente do ESP-IDF ativo):
    python flash_em_partes.py COM3
"""
import os
import re
import subprocess
import sys
import tempfile

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM3"
CHUNK = 256 * 1024
BUILD = os.path.join(os.path.dirname(os.path.abspath(__file__)), "xiaozhi-esp32", "build")


def esptool(*args):
    cmd = [sys.executable, "-m", "esptool", "--chip", "esp32s3", "-p", PORT, "-b", "460800",
           "--before", "default-reset", "--after", "no-reset", *args]
    return subprocess.run(cmd, capture_output=True, text=True, errors="replace")


def write_with_retry(offset, path, label):
    for attempt in range(1, 4):
        r = esptool("write-flash", hex(offset), path)
        if r.returncode == 0:
            print(f"ok   {label} @ {hex(offset)}", flush=True)
            return True
        last = (r.stdout + r.stderr).strip().splitlines()[-1:]
        print(f"falhou {label} @ {hex(offset)} (tentativa {attempt}): {last}", flush=True)
    return False


def main():
    # flash_args: first line = options, then "offset file" pairs
    with open(os.path.join(BUILD, "flash_args")) as f:
        lines = [l.strip() for l in f if l.strip()]
    pairs = []
    for line in lines[1:]:
        m = re.match(r"(0x[0-9a-fA-F]+)\s+(\S+)", line)
        if m:
            pairs.append((int(m.group(1), 16), os.path.join(BUILD, m.group(2))))

    tmp = tempfile.mkdtemp(prefix="flash_parts_")
    for base, path in pairs:
        data = open(path, "rb").read()
        name = os.path.basename(path)
        for i in range(0, len(data), CHUNK):
            part = os.path.join(tmp, f"{name}.{i // CHUNK:03d}")
            with open(part, "wb") as out:
                out.write(data[i:i + CHUNK])
            if not write_with_retry(base + i, part, f"{name} parte {i // CHUNK + 1}"):
                print("ERRO: não consegui gravar esta parte.")
                sys.exit(1)

    # Reinicia a placa no firmware novo
    subprocess.run([sys.executable, "-m", "esptool", "--chip", "esp32s3", "-p", PORT,
                    "--before", "default-reset", "--after", "hard-reset", "chip-id"],
                   capture_output=True)
    print("GRAVACAO COMPLETA")


if __name__ == "__main__":
    main()
