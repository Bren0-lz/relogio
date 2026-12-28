"""Controle do PC pela Milla, via ponto de acesso MCP do xiaozhi.

Este script se conecta (só conexão de saída) ao ponto de acesso MCP do seu agente
no xiaozhi.me e oferece à Milla ferramentas para este computador: bloquear, mídia,
volume, desligar a tela, suspender, abrir atalhos e ver o status.

Vários computadores: rode este script em cada um, com um "nome_pc" diferente no
config.json ("desktop", "notebook", "trabalho"...). As ferramentas de cada PC
chegam à Milla com o nome do PC na frente, ex.: desktop_controlar, trabalho_status.

Configuração (config.json, nesta pasta; veja config.exemplo.json):
    {"nome_pc": "desktop", "endpoint": "wss://api.xiaozhi.me/mcp/?token=..."}
O endpoint é uma senha: quem tiver ele controla seus PCs. Não compartilhe.
A variável de ambiente MCP_ENDPOINT, se existir, substitui o do arquivo.

Uso:  python milla_pc.py            (conecta e fica rodando; log em milla_pc.log)
      python milla_pc.py --teste    (mostra as ferramentas e o status do PC e sai)
Requer: pip install websockets
"""
import asyncio
import ctypes
import ctypes.wintypes as wt
import json
import logging
import os
import re
import sys
import threading
import time

PASTA = os.path.dirname(os.path.abspath(__file__))
CONFIG = os.path.join(PASTA, "config.json")
ATALHOS = os.path.join(PASTA, "atalhos.json")
LOG = os.path.join(PASTA, "milla_pc.log")
VERSAO = "1.0"

ATALHOS_PADRAO = {
    "projeto do relógio": os.path.dirname(PASTA),
    "downloads": os.path.join(os.path.expanduser("~"), "Downloads"),
    "documentos": os.path.join(os.path.expanduser("~"), "Documents"),
    "calculadora": "calc.exe",
    "bloco de notas": "notepad.exe",
    "gerenciador de tarefas": "taskmgr.exe",
    "youtube": "https://www.youtube.com",
    "spotify": "spotify:",
}

log = logging.getLogger("milla_pc")

user32 = ctypes.windll.user32
kernel32 = ctypes.windll.kernel32


# ------------------------------------------------------------------ configuração
def carregar_config():
    try:
        with open(CONFIG, encoding="utf-8") as f:
            cfg = json.load(f)
    except (OSError, ValueError):
        cfg = {}
    nome = re.sub(r"[^a-z0-9]+", "_", str(cfg.get("nome_pc", "pc")).lower()).strip("_") or "pc"
    endpoint = os.environ.get("MCP_ENDPOINT") or str(cfg.get("endpoint", ""))
    return nome, endpoint


def carregar_atalhos():
    if not os.path.exists(ATALHOS):
        with open(ATALHOS, "w", encoding="utf-8") as f:
            json.dump(ATALHOS_PADRAO, f, indent=2, ensure_ascii=False)
    try:
        with open(ATALHOS, encoding="utf-8") as f:
            dados = json.load(f)
        return {str(k).strip().lower(): str(v) for k, v in dados.items()}
    except (OSError, ValueError):
        return {}


# ------------------------------------------------------------------ ações do Windows
VK = {
    "play_pause": 0xB3, "proxima": 0xB0, "anterior": 0xB1,
    "mudo": 0xAD, "volume_menos": 0xAE, "volume_mais": 0xAF,
}


def tecla(vk, vezes=1):
    for _ in range(vezes):
        user32.keybd_event(vk, 0, 0, 0)
        user32.keybd_event(vk, 0, 2, 0)  # KEYEVENTF_KEYUP


class FILETIME(ctypes.Structure):
    _fields_ = [("lo", wt.DWORD), ("hi", wt.DWORD)]


def uso_cpu(intervalo=0.4):
    def amostra():
        idle, kern, user = FILETIME(), FILETIME(), FILETIME()
        kernel32.GetSystemTimes(ctypes.byref(idle), ctypes.byref(kern), ctypes.byref(user))
        f = lambda ft: (ft.hi << 32) | ft.lo
        return f(idle), f(kern) + f(user)

    i1, t1 = amostra()
    time.sleep(intervalo)
    i2, t2 = amostra()
    total = t2 - t1
    return round(100 * (1 - (i2 - i1) / total)) if total > 0 else 0


class MEMORYSTATUSEX(ctypes.Structure):
    _fields_ = [("dwLength", wt.DWORD), ("dwMemoryLoad", wt.DWORD),
                ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
                ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
                ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
                ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]


class SYSTEM_POWER_STATUS(ctypes.Structure):
    _fields_ = [("ACLineStatus", ctypes.c_ubyte), ("BatteryFlag", ctypes.c_ubyte),
                ("BatteryLifePercent", ctypes.c_ubyte), ("SystemStatusFlag", ctypes.c_ubyte),
                ("BatteryLifeTime", wt.DWORD), ("BatteryFullLifeTime", wt.DWORD)]


def status_pc():
    mem = MEMORYSTATUSEX()
    mem.dwLength = ctypes.sizeof(mem)
    kernel32.GlobalMemoryStatusEx(ctypes.byref(mem))
    energia = SYSTEM_POWER_STATUS()
    kernel32.GetSystemPowerStatus(ctypes.byref(energia))
    kernel32.GetTickCount64.restype = ctypes.c_ulonglong
    ligado_min = kernel32.GetTickCount64() // 60000
    st = {
        "cpu_pct": uso_cpu(),
        "ram_pct": int(mem.dwMemoryLoad),
        "ram_livre_gb": round(mem.ullAvailPhys / 2**30, 1),
        "ligado_ha": f"{ligado_min // 60} h {ligado_min % 60} min",
        "hora_pc": time.strftime("%H:%M"),
        "atalhos": list(carregar_atalhos()),
    }
    if energia.BatteryFlag != 128 and energia.BatteryLifePercent <= 100:
        st["bateria_pct"] = int(energia.BatteryLifePercent)
        st["na_tomada"] = energia.ACLineStatus == 1
    return st


ACOES = ["bloquear", "play_pause", "proxima", "anterior", "volume", "volume_mais",
         "volume_menos", "mudo", "desligar_tela", "suspender"]


def controlar(acao, valor=None):
    """Devolve (ok, texto para a Milla). Só ações da lista ACOES."""
    if acao == "bloquear":
        user32.LockWorkStation()
        return True, "Computador bloqueado."
    if acao in ("play_pause", "proxima", "anterior", "mudo"):
        tecla(VK[acao])
        return True, {"play_pause": "Música pausada/retomada.", "proxima": "Próxima faixa.",
                      "anterior": "Faixa anterior.", "mudo": "Mudo alternado."}[acao]
    if acao in ("volume_mais", "volume_menos"):
        passos = int(valor) if isinstance(valor, (int, float)) and 1 <= valor <= 50 else 5
        tecla(VK[acao], passos)
        return True, f"Volume {'aumentado' if acao == 'volume_mais' else 'diminuído'}."
    if acao == "volume":
        if not isinstance(valor, (int, float)) or not 0 <= valor <= 100:
            return False, "Informe o volume de 0 a 100."
        tecla(VK["volume_menos"], 50)          # cada tecla muda 2%: zera e sobe
        tecla(VK["volume_mais"], round(valor / 2))
        return True, f"Volume em {int(valor)}%."
    if acao == "desligar_tela":
        user32.PostMessageW(0xFFFF, 0x0112, 0xF170, 2)  # SC_MONITORPOWER = desligar
        return True, "Tela desligada."
    if acao == "suspender":
        threading.Timer(1.5, lambda: ctypes.windll.powrprof.SetSuspendState(0, 1, 0)).start()
        return True, "Suspendendo o computador."
    return False, "Ação desconhecida. Válidas: " + ", ".join(ACOES)


def abrir(nome):
    atalhos = carregar_atalhos()
    nome = str(nome or "").strip().lower()
    alvo = atalhos.get(nome)
    if alvo is None:
        return False, "Não conheço esse atalho. Disponíveis: " + ", ".join(atalhos)
    os.startfile(alvo)
    return True, f"Abrindo {nome}."


# ------------------------------------------------------------------ ferramentas MCP
def ferramentas(nome_pc):
    rotulo = f"o computador '{nome_pc}' do usuário"
    return [
        {
            "name": f"{nome_pc}_controlar",
            "description": (
                f"Controla {rotulo} (Windows). acao: 'bloquear' (bloqueia a tela), "
                "'play_pause', 'proxima', 'anterior' (teclas de mídia), 'volume' (define em "
                "`valor`% de 0 a 100), 'volume_mais'/'volume_menos' (`valor` = passos de 2%, "
                "padrão 5), 'mudo', 'desligar_tela', 'suspender' (CUIDADO: confirme com o "
                "usuário antes). Responda em português com a mensagem devolvida."),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "acao": {"type": "string", "enum": ACOES},
                    "valor": {"type": "integer", "minimum": 0, "maximum": 100},
                },
                "required": ["acao"],
            },
        },
        {
            "name": f"{nome_pc}_abrir",
            "description": (
                f"Abre em {rotulo} um atalho configurado (pastas, programas, sites), ex.: "
                "'projeto do relógio', 'youtube', 'calculadora'. Se não existir, a resposta "
                "lista os nomes válidos."),
            "inputSchema": {
                "type": "object",
                "properties": {"nome": {"type": "string", "maxLength": 64}},
                "required": ["nome"],
            },
        },
        {
            "name": f"{nome_pc}_status",
            "description": (
                f"Status de {rotulo}: CPU %, RAM %, RAM livre, há quanto tempo está ligado, "
                "hora, bateria (se for notebook) e os atalhos que podem ser abertos."),
            "inputSchema": {"type": "object", "properties": {}},
        },
    ]


def chamar_ferramenta(nome_pc, nome, args):
    args = args if isinstance(args, dict) else {}
    if nome == f"{nome_pc}_controlar":
        acao = str(args.get("acao", ""))
        ok, msg = controlar(acao, args.get("valor"))
        log.info("controlar %s ok=%s", acao, ok)
        return ok, msg
    if nome == f"{nome_pc}_abrir":
        ok, msg = abrir(args.get("nome"))
        log.info("abrir ok=%s", ok)
        return ok, msg
    if nome == f"{nome_pc}_status":
        return True, json.dumps(status_pc(), ensure_ascii=False)
    return False, f"Ferramenta desconhecida: {nome}"


def tratar(nome_pc, msg):
    """Uma mensagem JSON-RPC do xiaozhi -> resposta (ou None para notificações)."""
    if not isinstance(msg, dict):
        return None
    metodo, mid = msg.get("method"), msg.get("id")
    if mid is None:
        return None  # notificação (ex.: notifications/initialized)
    params = msg.get("params") or {}
    if metodo == "initialize":
        resultado = {
            "protocolVersion": params.get("protocolVersion", "2024-11-05"),
            "capabilities": {"tools": {}},
            "serverInfo": {"name": f"milla-pc-{nome_pc}", "version": VERSAO},
        }
    elif metodo == "ping":
        resultado = {}
    elif metodo == "tools/list":
        resultado = {"tools": ferramentas(nome_pc)}
    elif metodo == "tools/call":
        try:
            ok, texto = chamar_ferramenta(nome_pc, params.get("name"), params.get("arguments"))
        except OSError as e:
            ok, texto = False, f"Falhou no PC: {e.strerror or e}"
        resultado = {"content": [{"type": "text", "text": texto}], "isError": not ok}
    else:
        return {"jsonrpc": "2.0", "id": mid,
                "error": {"code": -32601, "message": f"Método não suportado: {metodo}"}}
    return {"jsonrpc": "2.0", "id": mid, "result": resultado}


# ------------------------------------------------------------------ conexão
async def rodar(nome_pc, endpoint):
    import websockets

    espera = 2
    while True:
        try:
            async with websockets.connect(endpoint, ping_interval=30, ping_timeout=30,
                                          max_size=1 << 20) as ws:
                log.info("Conectado ao xiaozhi como '%s'", nome_pc)
                espera = 2  # conexão boa: zera o backoff
                async for quadro in ws:
                    if isinstance(quadro, bytes):
                        quadro = quadro.decode("utf-8", "replace")
                    try:
                        msg = json.loads(quadro)
                    except ValueError:
                        log.warning("Mensagem inválida ignorada")
                        continue
                    # Ações lentas (status mede a CPU por 0,4 s) rodam fora do laço.
                    resposta = await asyncio.to_thread(tratar, nome_pc, msg)
                    if resposta is not None:
                        await ws.send(json.dumps(resposta, ensure_ascii=False))
        except Exception as e:  # rede caiu, servidor reiniciou, token errado...
            log.warning("Desconectado (%s). Tentando de novo em %d s", type(e).__name__, espera)
        await asyncio.sleep(espera)
        espera = min(espera * 2, 300)


def main():
    logging.basicConfig(
        level=logging.INFO, format="%(asctime)s %(message)s",
        handlers=[logging.FileHandler(LOG, encoding="utf-8"), logging.StreamHandler()])
    nome_pc, endpoint = carregar_config()
    carregar_atalhos()
    if "--teste" in sys.argv:
        print("PC:", nome_pc)
        print("Ferramentas:", [t["name"] for t in ferramentas(nome_pc)])
        print(json.dumps(status_pc(), ensure_ascii=False, indent=2))
        return
    if not endpoint.startswith(("wss://", "ws://")):
        log.error("Falta o endpoint MCP em config.json (veja config.exemplo.json)")
        sys.exit(1)
    try:
        import websockets  # noqa: F401
    except ImportError:
        log.error("Falta a biblioteca: rode  python -m pip install --user websockets")
        sys.exit(1)
    asyncio.run(rodar(nome_pc, endpoint))


if __name__ == "__main__":
    main()
