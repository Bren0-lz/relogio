"""Deixa a Milla (xiaozhi.me) controlar este PC por voz.

Conecta (conexão de saída, sem abrir porta) ao ponto de acesso MCP do agente da Milla no xiaozhi.me
e oferece três ferramentas, com o nome do PC na frente:
  <nome>_controlar  bloquear, play_pause, proxima, anterior, volume (0-100), volume_mais,
                    volume_menos, mudo, desligar_tela, suspender (pede confirmação)
  <nome>_abrir      abre só o que está em atalhos.json
  <nome>_status     CPU, RAM, tempo ligado, hora, bateria e lista de atalhos
Nada de comando livre.

Configuração: copie config.exemplo.json para config.json e cole o endpoint do painel do xiaozhi.me
(agente da Milla -> ponto de acesso MCP). O token fica só nesse arquivo.
Dependência: python -m pip install --user websockets
Rodar sem janela: iniciar_milla_pc.bat. Log: milla_pc.log.
"""
import asyncio
import ctypes
import datetime
import json
import logging
import logging.handlers
import os
import random
import sys
import threading
import time

import websockets

PASTA = os.path.dirname(os.path.abspath(__file__))
VERSAO = "1.0"

log = logging.getLogger("milla_pc")


# ---------------------------------------------------------------------------------------------
# Windows

user32 = ctypes.windll.user32
kernel32 = ctypes.windll.kernel32

VK = {
    "play_pause": 0xB3,
    "proxima": 0xB0,
    "anterior": 0xB1,
    "volume_mais": 0xAF,
    "volume_menos": 0xAE,
    "mudo": 0xAD,
}


def tecla(vk, vezes=1):
    for _ in range(vezes):
        user32.keybd_event(vk, 0, 0, 0)
        user32.keybd_event(vk, 0, 2, 0)  # KEYEVENTF_KEYUP


def definir_volume(percent):
    # Cada toque de volume muda 2%: zera e sobe até o valor pedido.
    tecla(VK["volume_menos"], 50)
    tecla(VK["volume_mais"], max(0, min(100, percent)) // 2)


def desligar_tela():
    HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER = 0xFFFF, 0x0112, 0xF170
    user32.PostMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, 2)


def suspender():
    ctypes.windll.powrprof.SetSuspendState(0, 1, 0)


class FILETIME(ctypes.Structure):
    _fields_ = [("lo", ctypes.c_uint32), ("hi", ctypes.c_uint32)]

    def valor(self):
        return (self.hi << 32) | self.lo


def uso_cpu(intervalo=0.5):
    def tempos():
        idle, kern, user = FILETIME(), FILETIME(), FILETIME()
        kernel32.GetSystemTimes(ctypes.byref(idle), ctypes.byref(kern), ctypes.byref(user))
        return idle.valor(), kern.valor() + user.valor()
    i1, t1 = tempos()
    time.sleep(intervalo)
    i2, t2 = tempos()
    total = t2 - t1
    return round(100 * (1 - (i2 - i1) / total)) if total else 0


class MEMORYSTATUSEX(ctypes.Structure):
    _fields_ = [("dwLength", ctypes.c_uint32), ("dwMemoryLoad", ctypes.c_uint32),
                ("ullTotalPhys", ctypes.c_uint64), ("ullAvailPhys", ctypes.c_uint64),
                ("ullTotalPageFile", ctypes.c_uint64), ("ullAvailPageFile", ctypes.c_uint64),
                ("ullTotalVirtual", ctypes.c_uint64), ("ullAvailVirtual", ctypes.c_uint64),
                ("ullAvailExtendedVirtual", ctypes.c_uint64)]


class SYSTEM_POWER_STATUS(ctypes.Structure):
    _fields_ = [("ACLineStatus", ctypes.c_uint8), ("BatteryFlag", ctypes.c_uint8),
                ("BatteryLifePercent", ctypes.c_uint8), ("SystemStatusFlag", ctypes.c_uint8),
                ("BatteryLifeTime", ctypes.c_uint32), ("BatteryFullLifeTime", ctypes.c_uint32)]


def status_pc(atalhos):
    mem = MEMORYSTATUSEX()
    mem.dwLength = ctypes.sizeof(mem)
    kernel32.GlobalMemoryStatusEx(ctypes.byref(mem))
    kernel32.GetTickCount64.restype = ctypes.c_uint64
    minutos = kernel32.GetTickCount64() // 60000
    st = {
        "cpu_percent": uso_cpu(),
        "ram_percent": mem.dwMemoryLoad,
        "ram_livre_gb": round(mem.ullAvailPhys / 2**30, 1),
        "ligado_ha": f"{minutos // 1440}d {(minutos // 60) % 24}h {minutos % 60}min",
        "hora": datetime.datetime.now().strftime("%H:%M"),
        "atalhos": sorted(atalhos),
    }
    energia = SYSTEM_POWER_STATUS()
    if kernel32.GetSystemPowerStatus(ctypes.byref(energia)) and energia.BatteryFlag != 128:
        st["bateria_percent"] = energia.BatteryLifePercent
        st["na_tomada"] = energia.ACLineStatus == 1
    return st


# ---------------------------------------------------------------------------------------------
# Ferramentas

ACOES = ["bloquear", "play_pause", "proxima", "anterior", "volume", "volume_mais",
         "volume_menos", "mudo", "desligar_tela", "suspender"]


class Ferramentas:
    def __init__(self, nome, atalhos):
        self.nome = nome
        self.atalhos = atalhos

    def lista(self):
        n = self.nome
        return [
            {
                "name": f"{n}_controlar",
                "description": (
                    f"Controla o PC '{n}'. acao: bloquear, play_pause, proxima, anterior, "
                    "volume (com valor 0-100), volume_mais, volume_menos, mudo, desligar_tela, "
                    "suspender. Para suspender, pergunte ao usuário antes e só então chame com "
                    "confirmar=true."),
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "acao": {"type": "string", "enum": ACOES},
                        "valor": {"type": "integer", "minimum": 0, "maximum": 100},
                        "confirmar": {"type": "boolean"},
                    },
                    "required": ["acao"],
                },
            },
            {
                "name": f"{n}_abrir",
                "description": (f"Abre um atalho no PC '{n}'. Só estes nomes: "
                                + ", ".join(sorted(self.atalhos))),
                "inputSchema": {
                    "type": "object",
                    "properties": {"nome": {"type": "string", "enum": sorted(self.atalhos)}},
                    "required": ["nome"],
                },
            },
            {
                "name": f"{n}_status",
                "description": (f"Mostra como está o PC '{n}': CPU, RAM, tempo ligado, hora, "
                                "bateria e atalhos disponíveis."),
                "inputSchema": {"type": "object", "properties": {}},
            },
        ]

    def chamar(self, nome, args):
        n = self.nome
        if nome == f"{n}_controlar":
            return self.controlar(args.get("acao"), args.get("valor"), args.get("confirmar"))
        if nome == f"{n}_abrir":
            alvo = self.atalhos.get(args.get("nome", ""))
            if not alvo:
                raise ValueError("Atalho desconhecido. Use um de: " + ", ".join(self.atalhos))
            os.startfile(os.path.expandvars(alvo))
            return f"Abri {args['nome']}."
        if nome == f"{n}_status":
            return json.dumps(status_pc(self.atalhos), ensure_ascii=False)
        raise ValueError(f"Ferramenta desconhecida: {nome}")

    def controlar(self, acao, valor, confirmar):
        if acao == "bloquear":
            user32.LockWorkStation()
            return "PC bloqueado."
        if acao in VK:
            tecla(VK[acao])
            return f"Feito: {acao}."
        if acao == "volume":
            if valor is None:
                raise ValueError("Informe valor de 0 a 100.")
            definir_volume(int(valor))
            return f"Volume em {int(valor)}%."
        if acao == "desligar_tela":
            desligar_tela()
            return "Tela desligada."
        if acao == "suspender":
            if confirmar is not True:
                return "Precisa de confirmação: pergunte ao usuário e chame de novo com confirmar=true."
            threading.Timer(2, suspender).start()
            return "Suspendendo o PC em 2 segundos."
        raise ValueError("acao inválida. Use: " + ", ".join(ACOES))


# ---------------------------------------------------------------------------------------------
# MCP sobre WebSocket (JSON-RPC 2.0)

async def atender(ws, ferramentas):
    async for bruto in ws:
        try:
            msg = json.loads(bruto)
        except ValueError:
            log.warning("Mensagem inválida: %.200s", bruto)
            continue
        metodo = msg.get("method")
        mid = msg.get("id")
        if mid is None:
            continue  # notificação (ex.: notifications/initialized)
        try:
            if metodo == "initialize":
                versao = (msg.get("params") or {}).get("protocolVersion", "2024-11-05")
                resultado = {
                    "protocolVersion": versao,
                    "capabilities": {"tools": {"listChanged": False}},
                    "serverInfo": {"name": f"milla_pc_{ferramentas.nome}", "version": VERSAO},
                }
            elif metodo == "tools/list":
                resultado = {"tools": ferramentas.lista()}
            elif metodo == "tools/call":
                p = msg.get("params") or {}
                log.info("Chamada %s %s", p.get("name"), p.get("arguments"))
                try:
                    texto = await asyncio.to_thread(
                        ferramentas.chamar, p.get("name"), p.get("arguments") or {})
                    resultado = {"content": [{"type": "text", "text": texto}], "isError": False}
                except Exception as e:  # erro da ferramenta vai para a Milla, não derruba
                    log.warning("Erro em %s: %s", p.get("name"), e)
                    resultado = {"content": [{"type": "text", "text": str(e)}], "isError": True}
            elif metodo == "ping":
                resultado = {}
            else:
                await ws.send(json.dumps({"jsonrpc": "2.0", "id": mid, "error": {
                    "code": -32601, "message": f"Método não suportado: {metodo}"}}))
                continue
            await ws.send(json.dumps({"jsonrpc": "2.0", "id": mid, "result": resultado},
                                     ensure_ascii=False))
        except websockets.ConnectionClosed:
            raise
        except Exception:
            log.exception("Falha ao responder %s", metodo)


async def principal(config):
    nome = config.get("nome_pc", "desktop").strip().lower().replace(" ", "_")
    with open(os.path.join(PASTA, "atalhos.json"), encoding="utf-8") as f:
        atalhos = json.load(f)
    ferramentas = Ferramentas(nome, atalhos)
    espera = 1
    while True:
        try:
            async with websockets.connect(config["endpoint"], ping_interval=30,
                                          ping_timeout=30, open_timeout=20) as ws:
                log.info("Conectado ao xiaozhi como '%s'", nome)
                espera = 1
                await atender(ws, ferramentas)
                log.warning("Conexão fechada pelo servidor")
        except asyncio.CancelledError:
            raise
        except Exception as e:
            log.warning("Sem conexão (%s: %s)", type(e).__name__, e)
        atraso = espera + random.uniform(0, espera / 2)
        log.info("Tentando de novo em %.0f s", atraso)
        await asyncio.sleep(atraso)
        espera = min(espera * 2, 120)


def main():
    handler = logging.handlers.RotatingFileHandler(
        os.path.join(PASTA, "milla_pc.log"), maxBytes=512 * 1024, backupCount=2, encoding="utf-8")
    handlers = [handler]
    if sys.stdout is not None:  # pythonw não tem console
        handlers.append(logging.StreamHandler())
    logging.basicConfig(level=logging.INFO, handlers=handlers,
                        format="%(asctime)s %(levelname)s %(message)s")

    caminho = os.path.join(PASTA, "config.json")
    if not os.path.exists(caminho):
        log.error("Falta pc/config.json (copie de config.exemplo.json e cole o endpoint).")
        sys.exit(1)
    with open(caminho, encoding="utf-8") as f:
        config = json.load(f)
    if "token=" not in config.get("endpoint", "") or "COLE" in config["endpoint"]:
        log.error("O endpoint em config.json ainda não foi preenchido.")
        sys.exit(1)
    asyncio.run(principal(config))


if __name__ == "__main__":
    main()
