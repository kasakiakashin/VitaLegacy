# VitaLegacy — guia de teste

VitaLegacy é um fork do [Vita3K](https://github.com/vita3k/vita3k) com estas adições:

| Recurso | Status |
|---|---|
| Giroscópio emulado (inclinar com o analógico) | Pronto, falta testar em jogo |
| Desbloqueio de FPS (30 → 60) por jogo | Pronto, falta testar em jogo |
| Ad-hoc pela internet (túnel P2P via relay) | Pronto; servidor e túnel testados automaticamente |
| SceNetAdhocMatching (lobby ad-hoc usado por vários jogos) | Implementado, falta testar em jogo |
| Saves na nuvem (Google Drive) | Pronto; login, HTTPS e PKCE testados, falta testar com sua conta |
| Save states | **Ainda não** (veja o fim deste arquivo) |

Executável compilado (Windows, Release): `H:\vita3k-build\bin\Release\Vita3K.exe`

## Download

Cada push na branch `main` gera o Release **continuous**: https://github.com/kasakiakashin/VitaLegacy/releases/tag/continuous

- PC (Windows): `windows-latest.zip`
- Celular (Android): `android-latest.apk`
- Linux: `.AppImage`; macOS: `.dmg`

Para os saves na nuvem funcionarem nessas builds, cadastre em *Settings → Secrets and variables → Actions* do repositório os segredos `GOOGLE_CLIENT_ID_DESKTOP` e `GOOGLE_CLIENT_SECRET_DESKTOP` (os mesmos valores de `vita3k/cloud_sync/src/drive_config.local.h`). Sem eles, a build sai sem saves na nuvem.

O APK sai sem a assinatura do Vita3K oficial, então não instala por cima dele. Para assinar com uma chave própria, cadastre também `KEYSTORE` (o .jks em base64), `SIGNING_STORE_PASSWORD`, `SIGNING_KEY_ALIAS` e `SIGNING_KEY_PASSWORD`.

---

## 1. Giroscópio

Se você tem controle com giroscópio (DualShock 4, DualSense, Switch Pro) ou está no celular, o sensor real já funcionava no Vita3K e continua funcionando.

Para quem não tem sensor, há o **giroscópio emulado**: enquanto você segura uma tecla, um analógico vira a "inclinação" do console.

- **Tecla padrão:** `G` no teclado. Pode mudar em *Controles → Hotkeys → Motion Tilt*.
- **Configuração:** *Controles → Motion Emulation (Gyroscope)*
  - **Modo:** Desligado / Segurar (padrão) / Alternar (aperta uma vez liga, aperta de novo desliga)
  - **Analógico:** qual analógico inclina (padrão: direito)
  - **Botão do controle:** opcional, para ativar pelo controle em vez do teclado
  - **Ângulo máximo:** quanto o console "inclina" com o analógico no máximo (padrão 45°)
- Enquanto a inclinação está ativa, o jogo **não** recebe aquele analógico (para a câmera não girar junto).
- Quando você solta, o console volta suavemente para a posição reta.

**Como testar:** abra um jogo que usa o giroscópio (por exemplo um com mira por movimento ou equilíbrio), segure `G` e mexa o analógico direito.

**Celular (Android):** o sensor real do aparelho funciona. As opções novas do giroscópio *emulado* ainda não têm tela no app Android.

## 2. 60 FPS

Em *Configurações*, no grupo *VBlank Frequency*, há a caixa **"Unlock frame rate (30 FPS games run at 60 FPS)"**. Ela também vale nas configurações por jogo.

- Faz o jogo esperar metade dos vblanks que ele pede (30 FPS vira 60; 20 FPS vira 30).
- **Atenção:** em jogos cuja lógica depende do frame rate, tudo pode ficar 2x mais rápido. Nesse caso desligue a opção e use os patches de 60 FPS do *Patch Manager* do Vita3K, que existem para vários jogos e corrigem isso direito.
- A opção não faz efeito em jogos que já rodam a 60.

## 3. Ad-hoc pela internet

Jogos com multiplayer ad-hoc (local) passam a funcionar entre pessoas em redes diferentes. Há dois jeitos:

- **Internet P2P (iroh, zero-config)** — recomendado: sem abrir portas, sem VPN, sem servidor. Veja 3.1.
- **Internet (VitaLegacy relay)** — servidor relay próprio, precisa de port forward ou VPN. Veja 3.2.

### 3.1 Sala P2P (iroh)

De 2 a 4 jogadores. A conexão usa [iroh](https://iroh.computer) (QUIC): tenta ligação direta por UDP (hole punching) e, se o NAT não deixar (CGNAT de operadora, por exemplo), passa pelos relays públicos gratuitos do iroh.

**Quem cria a sala:**
1. *Configurações → Rede*: ative a rede e o ad-hoc; **Ad-hoc mode:** `Internet P2P (iroh, zero-config)`.
2. Clique **Criar Sala P2P (iroh)**. Em alguns segundos aparece "Room created" e o **ticket** (um texto que começa com `endpoint...`) já está na área de transferência.
3. Mande o ticket para os outros (WhatsApp, Discord...). O botão **Copiar Ticket** copia de novo.

**Quem entra:**
1. Mesmo modo `Internet P2P (iroh, zero-config)`.
2. Cole o ticket no campo (ou deixe vazio, com o ticket copiado) e clique **Entrar na Sala (Colar Ticket)**.
3. O status mostra **P2P Direto (UDP)** ou **Via Relay**, o RTT e a lista de jogadores.

Crie/entre na sala **antes** de abrir o jogo, depois use o menu ad-hoc do jogo normalmente. A sala fica aberta enquanto o VitaLegacy estiver aberto, e as configurações lembram o papel (host/cliente) e o último ticket: se você abrir um jogo sem ter clicado, a sala é recriada/reconectada sozinha. Atenção: cada vez que o host cria a sala o ticket muda.

Por dentro: quem cria a sala roda o relay do VitaLegacy só no próprio PC (porta local, padrão 27312, não precisa abrir no roteador) e o iroh leva o tráfego dos outros até ele. O relay do host é o centro da sala (topologia estrela) e repete os broadcasts (PDP, Adhocctl, Matching) para todos. O código fica em `external/iroh-vita3k-ffi` (crate Rust, linkado estático no `Vita3K.exe`; nada de DLL extra).

### 3.2 Relay próprio

### Quem hospeda (uma pessoa)
1. *Configurações → Rede*: ative a rede e o ad-hoc.
2. **Ad-hoc mode:** `Internet (VitaLegacy relay)`.
3. Marque **"Host the relay on this computer"**. A porta padrão é 27312.
4. No roteador, abra (port forward) a porta **27312 TCP e UDP** para o seu PC, ou use uma VPN tipo Radmin/ZeroTier/Tailscale.
5. Passe seu IP público (ou o IP da VPN) para os outros jogadores.

### Quem entra
1. **Ad-hoc mode:** `Internet (VitaLegacy relay)`.
2. **Relay server:** `IP_DO_HOST:27312`.
3. **Room:** igual para todos (padrão `vitalegacy`). Salas diferentes não se enxergam.

Depois, no jogo, crie/entre na partida ad-hoc normalmente.

### Servidor dedicado (opcional)
Para não depender de um jogador, rode o servidor em qualquer máquina (VPS, Raspberry Pi etc.):

```
vitalegacy-relay --port 27312 --max-room 16
```

O executável fica em `H:\vita3k-build\vita3k\adhoc_relay\Release\vitalegacy-relay.exe` (alvo CMake `vitalegacy-relay`). Teste do protocolo: `python vita3k/adhoc_relay/tools/test_relay.py IP 27312`.

### Como funciona
Cada jogador recebe um IP virtual `10.27.x.y`. Datagramas e broadcasts vão por UDP pelo relay e conexões de stream por TCP. O jogo enxerga uma rede ad-hoc comum.

## 4. Saves na nuvem (Google Drive)

Funciona do mesmo jeito que no PPSSPP Legacy:
1. *Configurações → Network → Cloud saves (Google Drive)*.
2. Clique em **Connect Google account**. O navegador abre; escolha a conta e autorize. Se aparecer "O Google não verificou este app", clique em *Avançado → Acessar*.
3. Marque **Sync my saves with Google Drive** e clique em **Save**.

Depois disso é automático: antes do jogo abrir, alguns segundos depois de cada save e ao fechar o jogo. Também dá para clicar em **Sync now**. Os saves ficam na pasta `VitaLegacy_Saves` do seu Drive, uma subpasta por jogo. Antes de baixar por cima de um save local, o emulador guarda uma cópia em `ux0/user/00/savedata_backup/`.

O build local já usa o mesmo cliente OAuth do PPSSPP Legacy. Ele fica em um arquivo ignorado pelo git, então não vai para o GitHub. Detalhes em [vita3k/cloud_sync/README.md](vita3k/cloud_sync/README.md).

## 5. Save states

Não foram incluídos. O motivo é técnico: no Vita3K cada thread do jogo roda numa thread real do PC, e quem está esperando dentro de uma chamada do sistema (semáforo, mutex, áudio, GPU) está parado no meio de código C++. Para salvar e restaurar com segurança seria preciso:
- serializar todos os objetos do kernel e suas filas de espera;
- refazer as chamadas bloqueadas ao carregar;
- recriar o estado da GPU, do áudio e dos arquivos abertos.

Um save state feito pela metade corromperia saves e travaria jogos, por isso ficou para uma próxima etapa dedicada.

---

## Como compilar

Requisitos: Visual Studio 2022, CMake, Qt 6.11 (msvc2022_64) e Rust (`rustup`, target `x86_64-pc-windows-msvc`) para a sala P2P. Sem o `cargo`, a build sai sem P2P (ou use `-DUSE_IROH_P2P=OFF`).

```
set Qt6_ROOT=H:\Qt\6.11.3\msvc2022_64
cmake -S . -B H:\vita3k-build -G "Visual Studio 17 2022" -A x64
cmake --build H:\vita3k-build --config Release --target vita3k --parallel
```

## O que reportar ao testar
- Nome do jogo e o que você fez.
- Se travou: o arquivo `vita3k.log` da pasta do emulador.
- Ad-hoc: se os jogadores se viram no lobby, e se a partida começou e manteve a conexão.
