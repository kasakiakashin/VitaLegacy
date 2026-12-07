# Saves na nuvem (Google Drive): configuração do build

O VitaLegacy espelha `ux0/user/<usuário>/savedata` numa pasta `VitaLegacy_Saves` no Google Drive de
quem usa o app. Para isso o build precisa de um cliente OAuth do Google ("App para computador").
Você cria esse cliente uma vez e depois qualquer pessoa conecta a própria conta com um clique.

Enquanto o build não tiver um cliente, a tela mostra um aviso e o botão de conectar fica desativado.

## 1. Projeto e API
1. No [Google Cloud Console](https://console.cloud.google.com/), crie um projeto (ou use o mesmo do PPSSPP Legacy).
2. Em **APIs e serviços → Biblioteca**, ative a **Google Drive API**.

## 2. Tela de consentimento
- Tipo **Externo**. Escopo: só `https://www.googleapis.com/auth/drive.file`.
  Com esse escopo o app só enxerga o que ele mesmo criou, e o Google não exige verificação.
- Em **Público-alvo**, clique em **Publicar app**. Em modo "Teste" o token expira a cada 7 dias.

## 3. Cliente OAuth
Em **Credenciais → Criar credenciais → ID do cliente OAuth → App para computador**, depois crie
`vita3k/cloud_sync/src/drive_config.local.h` (o git ignora esse arquivo):

```cpp
#pragma once
#define GOOGLE_CLIENT_ID_DESKTOP "1234567890-abc...apps.googleusercontent.com"
#define GOOGLE_CLIENT_SECRET_DESKTOP "GOCSPX-..."
```

Outra opção é passar os dois como defines do compilador.

O login usa o navegador do sistema e um servidor temporário em `127.0.0.1` (fluxo "loopback" com
PKCE). Por isso o mesmo cliente serve para PC e celular.

## Como funciona
- Em **Configurações → Network → Cloud saves (Google Drive)**: clique em **Connect Google account**,
  escolha a conta no navegador e marque **Sync my saves with Google Drive**. Depois clique em **Save**.
- A conta fica em `<config>/gdrive.yml`. **Disconnect** apaga esse arquivo e revoga o acesso no Google.
- A sincronização acontece:
  - antes do jogo abrir (espera até 15 s);
  - 3 s depois de o jogo gravar um save;
  - quando o jogo fecha;
  - quando você clica em **Sync now**.
- Cada pasta de save (uma por jogo) é tratada como um todo:
  - se só um lado mudou desde a última sincronização, esse lado vence;
  - se os dois mudaram, vence o lado com o arquivo mais recente;
  - arquivos com o mesmo MD5 não são transferidos.
- Antes de um download substituir um save local, a cópia vai para `ux0/user/<usuário>/savedata_backup/<jogo>_<data>_<hora>/`.

Teste dos auxiliares (PKCE, MD5, JSON, HTTPS): `cmake --build <build> --target cloud-sync-test`.
