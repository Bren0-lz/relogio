"""Troca a palavra de ativação para "oi Milla" no sdkconfig gerado.

O build.py só aceita palavras de ativação prontas (WakeNet). Para uma frase
própria usamos o MultiNet (reconhecimento de comandos em inglês, mn7_en), que
converte o texto em fonemas na própria placa. Por isso a frase é escrita como
um falante de inglês leria "oi Mila"; várias grafias separadas por ';'.

Uso: python wake_word.py <caminho do sdkconfig>
"""
import re
import sys

PHRASES = "oy mila;oy meela;oi mila"   # como o modelo em inglês "ouve" o "oi Milla"
DISPLAY = "oi Milla"                    # texto mostrado e enviado ao servidor
THRESHOLD = 20                          # 1-99: menor = mais sensível

SETTINGS = {
    "CONFIG_USE_AFE_WAKE_WORD": None,
    "CONFIG_USE_ESP_WAKE_WORD": None,
    "CONFIG_WAKE_WORD_DISABLED": None,
    "CONFIG_USE_CUSTOM_WAKE_WORD": "y",
    "CONFIG_CUSTOM_WAKE_WORD": f'"{PHRASES}"',
    "CONFIG_CUSTOM_WAKE_WORD_DISPLAY": f'"{DISPLAY}"',
    "CONFIG_CUSTOM_WAKE_WORD_THRESHOLD": str(THRESHOLD),
    "CONFIG_WAKE_WORD_DISPLAY_NAME": f'"{DISPLAY}"',
    "CONFIG_SR_MN_EN_NONE": None,
    "CONFIG_SR_MN_EN_MULTINET7_QUANT": "y",
    "CONFIG_SR_WN_WN9_HIESP": None,
}


def main(path):
    text = open(path, encoding="utf-8").read().splitlines()
    seen = set()
    out = []
    for line in text:
        m = re.match(r"^(?:# )?(CONFIG_[A-Z0-9_]+)(?:=.*| is not set)$", line)
        key = m.group(1) if m else None
        if key in SETTINGS:
            seen.add(key)
            value = SETTINGS[key]
            out.append(f"# {key} is not set" if value is None else f"{key}={value}")
        else:
            out.append(line)
    for key, value in SETTINGS.items():
        if key not in seen:
            out.append(f"# {key} is not set" if value is None else f"{key}={value}")
    open(path, "w", encoding="utf-8", newline="\n").write("\n".join(out) + "\n")
    print(f"Palavra de ativação: {DISPLAY} ({PHRASES})")


if __name__ == "__main__":
    main(sys.argv[1])
