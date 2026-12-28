"""Servidor de limites das IAs para a página "Limites" do relógio.

Publica em http://<IP do PC>:8765/limites.json os limites de 5 h e semanal:
  - Claude: consulta a Anthropic com o login que o Claude Code salvou no PC
            (~/.claude/.credentials.json). O login só é enviado à própria
            Anthropic e nunca aparece no JSON nem nos logs. Se aparecer "login expirou",
            basta abrir o Claude Code uma vez que ele renova sozinho.
  - Codex:  lê o último registro de limite que o Codex grava nas sessões
            (~/.codex/sessions/**/rollout-*.jsonl). Atualiza quando o Codex é usado.

Uso:  python servidor_limites.py            (porta 8765)
      python servidor_limites.py --once     (imprime o JSON e sai, para testar)
"""
import glob
import json
import os
import sys
import threading
import time
import urllib.error
import urllib.request
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = 8765
HOME = os.path.expanduser("~")
CLAUDE_CREDENTIALS = os.path.join(HOME, ".claude", ".credentials.json")
CLAUDE_USAGE_URL = "https://api.anthropic.com/api/oauth/usage"
CLAUDE_REFRESH_S = 180          # consulta a Anthropic no máximo a cada 3 min
CODEX_SESSIONS = os.path.join(HOME, ".codex", "sessions")


def iso_to_epoch(value):
    if not value:
        return 0
    try:
        return int(datetime.fromisoformat(str(value).replace("Z", "+00:00")).timestamp())
    except ValueError:
        return 0


def pct(value):
    try:
        return max(0, min(100, int(round(float(value)))))
    except (TypeError, ValueError):
        return -1


def window(used, reset_epoch, now):
    """Se a janela já renovou, o uso conhecido não vale mais: mostra 0%."""
    if reset_epoch and reset_epoch <= now:
        return 0, 0
    return used, reset_epoch


# ---------------------------------------------------------------- Claude
_claude_lock = threading.Lock()
_claude_cache = {"at": 0, "item": None}


def _claude_fetch():
    with open(CLAUDE_CREDENTIALS, encoding="utf-8") as f:
        oauth = json.load(f).get("claudeAiOauth") or {}
    token = oauth.get("accessToken")
    if not token:
        raise RuntimeError("sem login")
    expires_ms = oauth.get("expiresAt") or 0
    if expires_ms and expires_ms / 1000 < time.time():
        raise RuntimeError("login expirou")
    req = urllib.request.Request(CLAUDE_USAGE_URL, headers={
        "Authorization": "Bearer " + token,
        "anthropic-beta": "oauth-2025-04-20",
        "Accept": "application/json",
        "User-Agent": "relogio-limites/1.0",
    })
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            data = json.load(resp)
    except urllib.error.HTTPError as e:
        if e.code in (401, 403):
            raise RuntimeError("login expirou") from None
        raise RuntimeError(f"erro {e.code}") from None
    finally:
        token = None
    five = data.get("five_hour") or {}
    week = data.get("seven_day") or {}
    return {
        "name": "Claude",
        "h5": pct(five.get("utilization")),
        "h5_reset": iso_to_epoch(five.get("resets_at")),
        "d7": pct(week.get("utilization")),
        "d7_reset": iso_to_epoch(week.get("resets_at")),
        "updated": int(time.time()),
        "note": "",
    }


def claude_item(now):
    with _claude_lock:
        cached = _claude_cache["item"]
        if cached is None or now - _claude_cache["at"] >= CLAUDE_REFRESH_S:
            _claude_cache["at"] = now
            try:
                cached = _claude_fetch()
            except Exception as e:  # mantém o último valor bom e avisa
                note = str(e) if isinstance(e, RuntimeError) else "sem conexão"
                if cached is None:
                    cached = {"name": "Claude", "h5": -1, "h5_reset": 0, "d7": -1,
                              "d7_reset": 0, "updated": 0}
                cached = dict(cached, note=note)
            _claude_cache["item"] = cached
    item = dict(cached)
    item["h5"], item["h5_reset"] = window(item["h5"], item["h5_reset"], now)
    item["d7"], item["d7_reset"] = window(item["d7"], item["d7_reset"], now)
    return item


# ----------------------------------------------------------------- Codex
def _tail_lines(path, max_bytes=512 * 1024):
    with open(path, "rb") as f:
        f.seek(0, os.SEEK_END)
        size = f.tell()
        f.seek(max(0, size - max_bytes))
        data = f.read().decode("utf-8", errors="replace")
    lines = data.splitlines()
    return lines[1:] if size > max_bytes else lines


def codex_item(now):
    item = {"name": "Codex", "h5": -1, "h5_reset": 0, "d7": -1, "d7_reset": 0,
            "updated": 0, "note": "sem dados"}
    files = glob.glob(os.path.join(CODEX_SESSIONS, "**", "rollout-*.jsonl"), recursive=True)
    files.sort(key=os.path.getmtime, reverse=True)
    for path in files[:5]:
        for line in reversed(_tail_lines(path)):
            if '"rate_limits"' not in line:
                continue
            try:
                obj = json.loads(line)
            except ValueError:
                continue
            limits = (obj.get("payload") or {}).get("rate_limits") or obj.get("rate_limits")
            if not limits or not limits.get("primary"):
                continue
            primary = limits.get("primary") or {}
            secondary = limits.get("secondary") or {}
            h5, h5_reset = window(pct(primary.get("used_percent")),
                                  int(primary.get("resets_at") or 0), now)
            d7, d7_reset = window(pct(secondary.get("used_percent")),
                                  int(secondary.get("resets_at") or 0), now)
            return {"name": "Codex", "h5": h5, "h5_reset": h5_reset, "d7": d7,
                    "d7_reset": d7_reset, "updated": iso_to_epoch(obj.get("timestamp")),
                    "note": ""}
    return item


# ---------------------------------------------------------------- server
def snapshot():
    now = int(time.time())
    return {"ts": now, "items": [claude_item(now), codex_item(now)]}


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path.split("?")[0] != "/limites.json":
            self.send_error(404)
            return
        body = json.dumps(snapshot(), ensure_ascii=False, separators=(",", ":")).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt, *args):
        if sys.stderr is not None:  # pythonw (sem janela) não tem stderr
            sys.stderr.write("%s %s\n" % (self.address_string(), fmt % args))


def main():
    if "--once" in sys.argv:
        print(json.dumps(snapshot(), ensure_ascii=False, indent=2))
        return
    server = ThreadingHTTPServer(("0.0.0.0", PORT), Handler)
    print(f"Servidor de limites em http://0.0.0.0:{PORT}/limites.json", flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
