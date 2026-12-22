# OrbitStream

Transmite os jogos do seu PC (Host) para outro PC (Client), com baixa latência. Só o jogo escolhido é transmitido, com o som dele: nunca a área de trabalho, outras janelas, chamadas ou microfone.

**[Baixar a versão mais recente](https://github.com/kybiy/OrbitStream/releases/latest)**

- Conexão **P2P direta** (sem VPN), por rede local ou por VPN, sempre criptografada (TLS + AES-256-GCM)
- **60, 90 ou 120 FPS** em H.264, HEVC ou AV1 (NVENC)
- Teclado, mouse e controles Xbox 360 (ViGEmBus no Host)
- **Ctrl+Shift+F12** no Host bloqueia ou libera o controle remoto a qualquer momento
- Quem está no Host mexe no mouse e assume o controle na hora
- Atualização pelo próprio programa, com verificação SHA-256

## Requisitos
- Windows 10 ou 11 de 64 bits
- **Host:** placa NVIDIA com NVENC
- **Client:** decodificação H.264 por hardware (recomendado)

## Como usar
1. **Host:** abra `OrbitStreamHost.exe`, adicione jogos em *Biblioteca* e clique em **Iniciar transmissão**.
2. **Client:** abra `OrbitStreamClient.exe`, cole o convite `orbit://…` e digite o código de pareamento na primeira conexão.
3. Escolha o jogo e clique em **Jogar**. Para usar teclado e mouse, ligue *Teclado e mouse* no Painel do Host.

Para receber atualizações, informe `kybiy/OrbitStream` em **Configurações → Atualizações**, no Host e no Client.

O programa ainda não tem assinatura digital, então o Windows pode mostrar um aviso ao abrir.

## Compilar
Requer Visual Studio com C++ (x64) e o vcpkg incluído nele.

```powershell
.\tools\vsenv.cmd cmake --preset x64-release
.\tools\vsenv.cmd cmake --build --preset x64-release
.\tools\vsenv.cmd ctest --preset x64-release
```

Documentação: [segurança](docs/SECURITY.md) · [problemas de rede](docs/NETWORK_TROUBLESHOOTING.md) · [servidor opcional de sinalização](deploy/rendezvous-worker/README-pt-BR.md)
