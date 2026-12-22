# OrbitStream — Network troubleshooting / Solução de problemas de rede (R4.2)

OrbitStream connects the Client directly to the Host over TCP (default port **47900**), encrypted with
TLS and pinned to the Host's certificate fingerprint. It has **no relay and no internet service**: the
two PCs must reach each other on the same LAN or over a VPN such as Radmin VPN or Tailscale.
OrbitStream never changes Windows Firewall, adapters, routes, DNS or VPN settings.

O OrbitStream conecta o Cliente diretamente ao Host por TCP (porta padrão **47900**), criptografado com
TLS e preso à impressão digital do certificado do Host. **Não há relay nem serviço na internet**: os dois
PCs precisam se enxergar na mesma rede local ou por uma VPN como Radmin VPN ou Tailscale. O OrbitStream
nunca altera o Firewall do Windows, adaptadores, rotas, DNS ou configurações de VPN.

---

## Português (BR)

### Conectar por Radmin VPN (PCs em redes diferentes)

1. Instale o Radmin VPN nos **dois** PCs (feito por você; o OrbitStream não instala nada) e entre na
   **mesma rede** do Radmin. No Radmin, os dois PCs devem aparecer com o ponto verde (online).
2. No Host, abra `OrbitStreamHost.exe` → **Painel**.
3. Ligue **"Permitir dispositivos da minha rede"**.
4. Em **"Endereço de rede usado pelo outro computador"**, escolha a linha **`26.x.x.x · Radmin VPN`**.
   (O OrbitStream reconhece o Radmin pelo driver "Famatech Radmin VPN", não pelo número 26.)
   Se a linha não aparecer, confira se o Radmin está conectado e clique no botão de atualizar ao lado.
5. Clique em **"Iniciar transmissão"**. O Host passa a escutar **somente** nesse endereço
   (o Painel mostra "Escutando em 26.x.x.x:47900").
6. Se o Windows perguntar sobre o firewall para `OrbitStreamHost.exe`, a decisão é sua. O adaptador do
   Radmin costuma estar no perfil **Público**; se você marcar só "Redes privadas", o Windows pode
   bloquear conexões pelo Radmin. O OrbitStream não cria nem altera regras.
7. Clique em **"Copiar"** ao lado do convite (`orbit://26.x.x.x:47900/pair?fp=…`) e envie ao outro PC.
8. Clique no **olho** para ver o código de pareamento (24 caracteres, `XXXX-XXXX-XXXX-XXXX-XXXX-XXXX`,
   vale 10 minutos, só na primeira conexão) ou use **"Copiar código"**.
9. No Cliente, abra `OrbitStreamClient.exe` → **Início**, cole o convite. Abaixo do campo aparece
   "Destino 26.x.x.x:47900 · identidade TLS A1B2…8F90": confira com o Host.
10. Clique em **"Testar conexão"** (não precisa de código e não abre transmissão). Ele verifica
    TCP → TLS → identidade do certificado e mostra cada etapa.
11. Se o teste passar, cole o código (com ou sem hífens, maiúsculas ou minúsculas) e clique em
    **"Conectar"**. O campo mostra "Código completo (24 caracteres)" antes de liberar o botão.
12. Depois do primeiro pareamento, o computador fica salvo e o código não é mais pedido.

**Não gere um código novo** enquanto o outro PC está digitando: cada código novo invalida o anterior
(o Host avisa "Novo código gerado — o anterior deixou de valer").

### O que cada erro significa

| Mensagem no Cliente | Etapa | O que verificar |
|---|---|---|
| A conexão esgotou o tempo | TCP | Host transmitindo? Endereço/adaptador certo (26.x para Radmin)? Radmin online nos dois PCs? Um firewall é uma possibilidade, não uma certeza. |
| Conexão recusada pelo destino | TCP | O Host está aberto mas não escuta nessa porta/endereço: inicie a transmissão, confira a porta e o adaptador escolhido. |
| O destino está inacessível | TCP | Este PC não tem rota até o endereço: VPN desconectada ou rede errada. |
| A conexão segura (TLS) falhou | TLS | Versões diferentes do OrbitStream, ou outro programa na porta. |
| A impressão digital TLS do host não confere | Identidade | O certificado não bate com o convite/computador salvo. Copie um convite novo do Host. Nunca aceito automaticamente. |
| O host recusou o código de pareamento | Autenticação | Código antigo ou incompleto. Copie de novo com "Copiar código". |
| O código de pareamento expirou | Autenticação | Gere um novo no Host e use em até 10 minutos. |
| Códigos errados demais: pareamento pausado | Autenticação | Tentativas erradas demais; aguarde e use o código atual. |

Clique em **"Detalhes técnicos"** para ver etapa, código do sistema (ex.: 10060 = tempo esgotado,
10061 = recusada) e tentativas; **"Copiar"** copia esse texto (sem códigos nem chaves).

### Diagnóstico

- **Host → Dispositivos → "Diagnóstico de rede"**: servidor, endereço em que escuta, adaptador escolhido,
  adaptadores disponíveis, Radmin detectado, acesso pela rede, TLS, tentativas recebidas e a última
  (ex.: "198.51.100.242 — rejected: wrong session code"). Se **nenhuma tentativa** aparece enquanto o
  Cliente dá "tempo esgotado", os pacotes não chegam ao Host (rede, VPN ou firewall).
- **Cliente → Diagnóstico → "Conexão"**: destino, porta, TCP, TLS, certificado, pareamento, último erro.
- "Copiar resumo" nos dois: texto sem códigos de pareamento, chaves ou teclas digitadas.

---

## English

### Connecting over Radmin VPN (PCs on different networks)

1. Install Radmin VPN on **both** PCs yourself and join the **same** Radmin network; both must show online.
2. Host: open `OrbitStreamHost.exe` → **Dashboard** → turn on **"Allow devices on my network"**.
3. In **"Network address used by the other computer"** pick **`26.x.x.x · Radmin VPN`** (detected by
   its "Famatech Radmin VPN" driver, never by the 26.x number). Missing? Check Radmin, then refresh.
4. **Start hosting**. The Host listens **only** on that address ("Listening on 26.x.x.x:47900").
5. If Windows asks about the firewall for `OrbitStreamHost.exe`, that choice is yours. Radmin's adapter
   is usually on the **Public** profile; allowing "Private networks" only may block Radmin traffic.
   OrbitStream never creates or changes rules.
6. **Copy** the invitation and send it; reveal or **Copy code** (24 characters, 10 minutes, first time only).
7. Client: paste the invitation on **Home**; check "Destination 26.x.x.x:47900 · TLS identity A1B2…8F90".
8. **Test connection** (no code, no stream): TCP → TLS → certificate identity, step by step.
9. Paste the code (dashes, spaces and case don't matter) → **Connect**.

Don't generate a new code while the other PC is typing: each new code invalidates the previous one.

### Errors

Timeout → nothing answered (host not hosting, wrong adapter/address, VPN offline; a firewall is
possible but not confirmed). Refused → host reachable but not listening there. Unreachable → no
route (VPN down). TLS failed → version mismatch or another program on the port. Identity changed →
copy a fresh invitation (never auto-accepted). Wrong/expired code → copy the current code again.
"Technical details" shows stage, system code (10060 timeout, 10061 refused) and attempts.

### Diagnostics

Host → Devices → **Network diagnostics**; Client → Diagnostics → **Connection**. "Copy summary"
never includes pairing codes, keys or typed text. If the Host shows **no attempts** while the Client
times out, the packets are not reaching the Host.
