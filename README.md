<div align="center">

# OrbitStream

**Jogue os jogos do seu PC em outro PC, com baixa latência, por conexão direta e sem VPN.**

[![Versão](https://img.shields.io/badge/vers%C3%A3o-R9.1-2ea44f)](https://github.com/kybiy/OrbitStream/releases/latest)
![Windows 10 e 11](https://img.shields.io/badge/Windows-10%20%7C%2011-0078D6)
![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C)
![Direct-P2P](https://img.shields.io/badge/conex%C3%A3o-Direct--P2P-14b8a6)

### [⬇ Baixar a versão mais recente](https://github.com/kybiy/OrbitStream/releases/latest)

![Tela principal do OrbitStream Host](docs/screenshots/host-painel.png)

</div>

O OrbitStream tem dois programas, ambos em C++ nativo para Windows:

- **Host:** roda no PC que tem os jogos. Captura o jogo, codifica na placa de vídeo e envia.
- **Client:** roda no PC onde você vai jogar. Mostra o jogo e envia teclado, mouse e controle de volta.

**Nesta página:** [Recursos](#recursos) · [Como usar](#como-usar) · [Atalhos](#atalhos) · [Compilar](#compilar-a-partir-do-código-fonte) · [Problemas comuns](#problemas-comuns)

## Recursos

| Recurso | O que faz |
|---|---|
| **Direct-P2P sem VPN** | Liga os dois PCs direto pela internet, inclusive atrás de CGNAT quando o NAT é do tipo cone. Vídeo, áudio e controle passam pela mesma conexão criptografada. |
| **60, 90 e 120 FPS** | Codificação NVENC de ultrabaixa latência em H.264, HEVC ou AV1, com decodificação pela placa de vídeo do Client. |
| **Prioridade do mouse local** | Alguém mexeu no mouse do Host? O mouse e o teclado remotos pausam na hora e voltam sozinhos após 3 segundos. O controle Xbox 360 não é interrompido. |
| **Bloqueio de emergência** | `Ctrl+Shift+F12` no Host bloqueia ou libera o controle remoto. Funciona até no menu, antes de alguém conectar, e acompanha o botão da tela. |
| **Mudo automático do Host** | Silencia as caixas ou o fone do Host durante o jogo, enquanto o som continua indo para o Client. |
| **Privacidade** | Só a janela e o som do jogo escolhido são enviados. Chamadas, microfone e outros programas ficam de fora. |
| **Controle Xbox 360** | O controle ligado no Client aparece no Host como um Xbox 360, por meio do driver ViGEmBus. |
| **Menu Rápido** | `Ctrl+Alt+O` durante o jogo: taxa de bits ao vivo, volume, tela cheia e estatísticas. |
| **Atualizador** | Baixa a versão nova do GitHub, confere o SHA-256 e guarda a anterior. Nada é instalado sem o seu clique. |

<details>
<summary><b>Detalhes técnicos</b></summary>

- **Conexão:** STUN e UDP Hole Punching. O vídeo e o áudio usam UDP com AES-256-GCM, e o canal de controle usa TLS (Schannel) no mesmo socket. O pacote chega a 1380 B quando a rota permite; senão, usa 1164 B.
- **Perdas de rede:** correção de erros (FEC), retransmissão seletiva (NACK) e volta para TCP com TLS se o UDP for bloqueado (rede local e VPN).
- **Vídeo:** captura só da janela do jogo, cadência travada em fase, decodificação por DXVA e `ALLOW_TEARING` em tela cheia sem bordas com o pacing de baixa latência ligado.
- **Áudio:** captura do processo do jogo (Process Loopback) em Opus 48 kHz estéreo.
- **Mudo do Host:** se o Host fechar de forma inesperada, o som é restaurado na próxima vez que ele abrir.
- **Atualizador:** recusa pacotes com caminhos inseguros (Zip Slip) e restaura a versão anterior se a troca falhar.
- **Identidade:** o Client fixa o certificado do Host e avisa se ele mudar. Veja o [modelo de segurança](docs/SECURITY.md).

</details>

## Como usar

### Requisitos

| | Host (PC com os jogos) | Client (PC onde você joga) |
|---|---|---|
| **Windows** | 10 ou 11, 64 bits | 10 ou 11, 64 bits |
| **Placa de vídeo** | NVIDIA com NVENC | Com decodificação H.264 por DXVA |
| **HEVC e AV1** | Se a placa codificar | Se a placa decodificar |
| **Controle Xbox 360** | Driver ViGEmBus instalado | Controle compatível com XInput |

### 1. Baixar e abrir

1. Baixe o `.zip` em [Releases](https://github.com/kybiy/OrbitStream/releases/latest).
2. Extraia em uma pasta sua, **nos dois PCs**. Não há instalador.

O programa ainda não tem assinatura digital, então o Windows pode mostrar um aviso na primeira vez.

### 2. Configurar o Host

1. Abra `OrbitStreamHost.exe`.
2. Em **Biblioteca**, adicione os jogos que o Client poderá abrir.
3. Em **Configurações**, revise:
   - **Permitir teclado e mouse:** por segurança, começa desligado toda vez que o Host abre.
   - **Prioridade automática do mouse local:** já vem ligada.
   - **Mutar som local do Host durante o jogo:** opcional.
4. No **Painel**, clique em **Iniciar transmissão**.

![Configurações de áudio e entrada do Host](docs/screenshots/host-configuracoes.png)

### 3. Conectar o Client

| Modo | Quando usar | Servidor |
|---|---|---|
| [**A: copiar e colar**](#modo-a-copiar-e-colar) | Pela internet, sem preparar nada | Nenhum seu |
| [**B: 1 clique**](#modo-b-1-clique) | Pela internet, com frequência | Um Worker gratuito da Cloudflare |
| [**Rede local ou VPN**](#rede-local-ou-vpn) | PCs na mesma rede | Nenhum |

Na **primeira conexão**, digite também o **código de pareamento** que aparece no Painel do Host. Depois disso, ele não é mais pedido.

![Conexão Direta P2P e atualizações no Host](docs/screenshots/host-p2p-atualizacoes.png)

#### Modo A: copiar e colar

1. **Host:** em **Configurações → Conexão Direta P2P**, clique em **Gerar código P2P** e envie o código `OSO1-…` para quem está no Client.
2. **Client:** em **Início**, abra **Avançado (endereço manual)** e escolha **Direto P2P (sem VPN)**. Cole o código `OSO1-…` e clique em **Conectar**.
3. **Client:** copie a resposta `OSA1-…` que apareceu e envie de volta para o Host.
4. **Host:** cole a resposta em **Colar resposta do Cliente** e clique em **Conectar**.

Depois que a resposta aparece no Client, você tem **5 minutos** para colá-la no Host. Cada código vale para uma conexão.

![Tela de conexão do Client](docs/screenshots/client-conexao.png)

#### Modo B: 1 clique

O Worker troca os códigos por você. Ele só guarda dois textos curtos de conexão por alguns minutos: vídeo, chaves e código de pareamento nunca passam por ele.

1. Publique o Worker seguindo o [guia em `deploy/rendezvous-worker`](deploy/rendezvous-worker/README-pt-BR.md). O último passo é `npx wrangler deploy`.
2. **Host:** cole o endereço do Worker em **URL de sinalização** e clique em **Gerar código P2P**. Aparece um **código de sala** fixo.
3. **Client:** no modo **Direto P2P**, informe o mesmo endereço e o código da sala, e clique em **Conectar**.

Nas próximas vezes, basta clicar em **Conectar** no computador salvo. Se a rede cair, o Client reconecta sozinho.

#### Rede local ou VPN

1. **Host:** no Painel, ligue **Permitir dispositivos da minha rede**, escolha o endereço e inicie a transmissão.
2. **Host:** copie o convite `orbit://…` e envie para o Client.
3. **Client:** cole o convite em **Início** e clique em **Conectar**.

O passo a passo com VPN e o significado de cada erro estão em [problemas de rede](docs/NETWORK_TROUBLESHOOTING.md).

### 4. Jogar e ajustar a qualidade

Abra a **Biblioteca** do Client, escolha o jogo e clique em **Jogar**. Clique no vídeo para prender o mouse ao jogo.

![Menu Rápido durante uma transmissão](docs/screenshots/client-overlay.png)

Pontos de partida para 1080p. Se a imagem travar, desça um nível:

| Conexão | 60 FPS | 90 ou 120 FPS |
|---|---|---|
| Internet ou Wi-Fi comum | 8 a 12 Mbps | 12 a 18 Mbps |
| Internet rápida ou Wi-Fi 5 GHz | 15 a 20 Mbps | 25 Mbps |
| Cabo de rede nos dois PCs | 25 Mbps | 35 a 45 Mbps |

FPS, codec e tela cheia ficam nas **Configurações** do Client:

![Configurações do Client](docs/screenshots/client-configuracoes.png)

### 5. Receber atualizações

No Host **e** no Client, abra **Configurações → Atualizações** e cole isto em **Repositório do GitHub**:

```text
kybiy/OrbitStream
```

Clique em **Verificar atualizações**. Se houver versão nova, clique em **Atualizar e reiniciar**. Use a mesma versão nos dois PCs.

## Atalhos

| Atalho | Onde | O que faz |
|---|---|---|
| `Ctrl+Shift+F12` | Host | Bloqueia ou libera o controle remoto |
| `Ctrl+Alt+O` | Client | Abre o Menu Rápido |
| `Ctrl+Shift+O` | Client | Abre o menu do jogo |
| `Alt+Enter` ou `F11` | Client | Entra ou sai da tela cheia |
| `Ctrl+Alt+M` | Client | Solta o mouse |
| `F2` | Client | Mostra ou esconde as estatísticas |

O atalho do menu do jogo e o da tela cheia podem ser trocados nas Configurações do Client.

## Compilar a partir do código-fonte

**Você precisa de:**

- Visual Studio com **Desenvolvimento para desktop com C++** e o componente **vcpkg**. O projeto é compilado no Visual Studio 2026. O 2022 precisa estar atualizado e ainda não foi testado.
- CMake 3.28 ou mais novo e Ninja (vêm com o Visual Studio).
- Git.

No PowerShell:

```powershell
git clone https://github.com/kybiy/OrbitStream.git
cd OrbitStream
.\tools\vsenv.cmd cmake --preset x64-release
.\tools\vsenv.cmd cmake --build --preset x64-release
.\tools\vsenv.cmd ctest --preset x64-release
```

O `tools\vsenv.cmd` encontra o Visual Studio e prepara o ambiente. As dependências são baixadas na primeira vez. Os programas ficam em `out\build\x64-release\bin`.

Os testes que usam a placa de vídeo ficam separados e pedem uma NVIDIA:

```powershell
.\tools\vsenv.cmd ctest --preset x64-release-gpu
```

## Problemas comuns

<details>
<summary><b>O P2P não conecta (4G, 5G ou rede de empresa)</b></summary>

Essas redes costumam usar **NAT simétrico**, que muda a porta a cada destino. A conexão direta só funciona se o outro lado tiver um NAT comum (cone). Se os dois lados forem simétricos, ou se o UDP estiver bloqueado, use outra rede ou uma VPN com o modo **Rede local ou VPN**.

</details>

<details>
<summary><b>Vale a pena usar 120 FPS em um monitor de 60 Hz?</b></summary>

Em geral, não. O monitor mostra só 60 quadros por segundo, e os outros gastam rede e decodificação. Prefira 60 FPS com mais taxa de bits.

</details>

<details>
<summary><b>O controle Xbox 360 não funciona</b></summary>

Instale o driver [ViGEmBus](https://github.com/nefarius/ViGEmBus/releases) **no Host** e abra o Host de novo. Em **Configurações → Entrada**, deve aparecer **Prontos (ViGEmBus)**. O OrbitStream não instala o driver por você. O projeto ViGEmBus foi encerrado pelo autor, mas a última versão continua disponível.

</details>

<details>
<summary><b>Aparece "Atalho Ctrl+Shift+F12 em uso por outro app"</b></summary>

Outro programa já registrou esse atalho. O botão **Bloquear controle remoto** do Painel continua funcionando, e o atalho também funciona com a janela do Host em foco. Você pode fechar o outro programa ou escolher um **Atalho extra** em **Configurações → Entrada**.

</details>

<details>
<summary><b>O teclado e o mouse não respondem no jogo</b></summary>

Confira no Host:

1. **Permitir teclado e mouse** está ligado? Ele desliga toda vez que o Host fecha.
2. O controle remoto está bloqueado? Aperte `Ctrl+Shift+F12` para liberar.
3. O jogo está em primeiro plano no Host?
4. O jogo roda como administrador? O Windows impede o controle remoto nesse caso.

</details>

## Estado do projeto

O OrbitStream está em desenvolvimento ativo. A pausa automática do mouse local passou nos testes automatizados, mas ainda não foi validada entre dois PCs físicos.

As imagens desta página mostram a interface real com dados de exemplo.
