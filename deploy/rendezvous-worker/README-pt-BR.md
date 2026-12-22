# Rendezvous opcional (Modo B) — Cloudflare Worker gratuito

O **Modo A** (copiar e colar o código) não precisa de servidor nenhum. O **Modo B** só automatiza essa troca:
o Host publica o código P2P numa "sala" e o Client busca pelo código da sala. O Worker guarda **apenas** dois textos
curtos públicos (endpoints UDP + nonce de punch) por **3 minutos**. Ele **nunca** vê chaves, senha, código de
pareamento nem vídeo; a sessão continua exigindo a identidade TLS fixada do Host e o pareamento do OrbitStream.

## Publicar (uma vez, ~5 min, plano gratuito)
1. Instale o Node.js e rode `npx wrangler login`.
2. Dentro desta pasta: `npx wrangler kv namespace create ROOMS` e copie o `id` para o `wrangler.toml`.
3. `npx wrangler deploy` — o comando mostra a URL, ex.: `https://orbitstream-rendezvous.SEUUSUARIO.workers.dev`.

## Usar
- Host: Conexão Direta P2P → "URL de sinalização (Rendezvous)" = a URL acima → **Gerar código P2P**. Aparece o
  código da sala (ex.: `K7M2QX9A`).
  Desde a R8.1 a sala é **fixa** (12 caracteres, guardada no Host): o Host republica sozinho enquanto estiver
  transmitindo, inclusive depois de reiniciar. **Cancelar** para a publicação.
- Client: modo "Direto P2P (sem VPN)" → mesma URL → digite o código da sala → **Conectar**.
- Sem URL, use o Modo A (cole o código inteiro, nos dois sentidos).

- Depois da primeira conexão o computador salvo conecta com **1 clique**, e uma queda inesperada reconecta sozinha.
- Já usava o Worker da R8.0? Rode `npx wrangler deploy` de novo com este `worker.js` (o antigo funciona, mas recusa
  trocar a oferta de uma sala ocupada e o Host precisa apagar e esperar).

## Privacidade e limites
- Salas expiram sozinhas (TTL 180 s) e podem ser apagadas (`DELETE /r/SALA`).
- Plano gratuito do Cloudflare: 100 mil requisições/dia — suficiente para uso pessoal
  (o Host consulta a sala a cada 0,5 s nos 2 primeiros minutos e depois a cada 2 s, ~43 mil leituras em 24 h).
- O KV pode levar até ~60 s para propagar uma mudança entre regiões; nesse caso a conexão demora mais, sem falhar à toa.
- Teste rápido: `curl -X PUT https://SUA-URL/r/ABCDEF12 -d "OSO1-testetesteteste"` e depois `curl https://SUA-URL/r/ABCDEF12`.
