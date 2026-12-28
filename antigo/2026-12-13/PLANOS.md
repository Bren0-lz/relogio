# Planos do relógio

## Limites das IAs (pausado em 12/12/2026)

**Objetivo:** página no relógio com os limites de 5 h e semanal do Claude e do Codex,
sem depender de um PC específico ligado (uso desktop de casa, notebook e notebook do trabalho).

### O que já existe
- **Página "Limites" no firmware** (`watch_ui.cc`, entre Milla e Configurações, 5 páginas no total):
  cartões Claude e Codex com barras de 5 h e Semana, cores por faixa e horário de renovação.
  Busca o JSON só com a página aberta e a tela acesa (ao entrar e a cada 60 s), numa tarefa
  própria que fica parada fora disso.
  - URL padrão: `http://192.168.1.17:8765/limites.json`, guardada em NVS `watch/limits_url`.
  - Ferramenta da Milla `self.watch.set_limits_server` para trocar o endereço.
  - **Compilado, mas não gravado no relógio.** O `build/` atual já contém essa página.
- **Servidor no PC** `limites/servidor_limites.py` (+ `iniciar_servidor.bat`):
  - Claude: consulta `api.anthropic.com/api/oauth/usage` com o login de `~/.claude/.credentials.json`.
    Hoje esse login está vazio: precisa de `claude` + `/login` no terminal, e o acesso vence em
    horas se o Claude Code não for usado pelo terminal.
  - Codex: lê `rate_limits` nos arquivos `~/.codex/sessions/**/rollout-*.jsonl`.
  - Gemini/Antigravity: sem cota gravada no disco, ficou de fora.

### Próximo passo combinado (versão sem PC fixo)
1. Cada computador roda um script agendado (~5 min) que **envia** os limites que conseguir ler
   para um ponto na internet (só conexões de saída, sem porta aberta).
2. O relógio lê desse ponto por HTTPS e guarda o valor mais recente de cada IA
   (limites são da conta, então qualquer PC com dado novo serve).
3. Com todos os PCs desligados: guardar os últimos números em NVS, mostrar a hora em que foram
   obtidos e zerar sozinho as janelas cujo horário de renovação já passou.
4. Ponto na internet a escolher: **GitHub Gist secreto** (recomendado), ntfy.sh ou Cloudflare Worker.
5. Conferir se a política do notebook do trabalho permite o script.

### Ao retomar
- A página está escondida por `WATCH_ENABLE_LIMITS_PAGE 0` em `watch_ui.h` (código guardado).
- **Corrigir fuso horário:** o relógio guarda a hora como "época local" (o servidor xiaozhi já
  soma o fuso; TZ não é configurado), mas o JSON manda horários de renovação em UTC. Do jeito
  atual os horários apareceriam 3 h adiantados. Converter no PC (somar o fuso local) ou no relógio.

### Limitação conhecida
Os dados do Claude só saem de um PC quando o Claude Code está logado e em uso pelo terminal.
