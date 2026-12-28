# Versão antiga do relógio (13/12/2026)

Cópia do que estava em `C:\Users\Breno\Documents\relogio`, guardada só para consulta.
**Não é compilada nem gravada no relógio.** O código atual fica em `firmware/`.

O que só existe aqui:

- Página "Limites das IAs": `FetchLimits`, `ApplyLimits` e `CreateLimitsPage` em
  `2026-12-13/firmware/watch_ui.cc`, a ferramenta `self.watch.set_limits_server`, o servidor em
  `2026-12-13/limites/` e o plano em `2026-12-13/PLANOS.md` (pausado; tem um erro de fuso anotado).
- Wake word com várias grafias: `2026-12-13/xiaozhi-base.patch` (sobre o commit `c2b74ab` do xiaozhi-esp32).

A nova versão foi reescrita, então este código serve de referência: não copie arquivos inteiros
por cima dos de `firmware/`. O backup de fábrica (`.bin`) ficou na pasta antiga, fora do git, porque
pode ter senha de Wi-Fi e token.
