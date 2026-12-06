# FNS DVR — Cliente de Câmeras ONVIF / RTSP / PTZ para Nintendo Switch

Homebrew leve em C++17 para Nintendo Switch (otimizada para a tela **Switch OLED**) construída com **devkitPro (`libnx`)**, **FFmpeg (`switch-ffmpeg`)**, **libcurl (`switch-curl`)** e **SDL2 / SDL2_ttf**.

Permite descobrir automaticamente câmeras IP ONVIF na rede local e exibir feeds RTSP de câmeras ou **DVRs / NVRs Intelbras (MHDX, NVD, Multi HD, VIP, Mibo)** diretamente na tela do console em **Tela Cheia** ou **Grade 2×2**.

---

## Principais Recursos

- **Configuração 100% Automática na Abertura (Zero-Config)**:
  - Ao abrir pela primeira vez, faz automaticamente:
    1. **WS-Discovery ONVIF** (UDP multicast `239.255.255.250:3702` + fallback broadcast).
    2. **Varredura ativa da sub-rede `/24`** (detecta câmeras que bloqueiam multicast, como Tapo porta `2020`, ICSEE/Yoosee porta `8899` e câmeras/DVRs na porta RTSP `554`).
    3. **Autenticação automática** (testa sua credencial padrão e combinações de fábrica comuns) + fallback para detecção automática de caminhos RTSP (Intelbras `/cam/realmonitor`, Tapo `/stream1`, Hikvision, Reolink, Yoosee, etc.).
    4. **Agrupamento automático** de Main + Sub-Stream por canal e abertura direta em **Tela Cheia** (1 câmera) ou **Grade 2×2** (2+ câmeras).
  - Nas próximas aberturas, já inicia direto exibindo suas câmeras salvas (basta apertar `B` para ir à lista/menu).
- **Controle de Câmeras Rotativas (PTZ) pelo Analógico**:
  - Detecta automaticamente câmeras rotativas via ONVIF (`GetServices` + `GetCapabilities` + `PTZConfiguration`).
  - Movimente com o **Analógico Esquerdo ou Direito** (velocidade proporcional em 360°), segure **`ZL` + Analógico** para **Zoom In/Out** e pressione **`R3` (clique do analógico direito)** para retornar à **posição inicial (Home)**.
  - Possui worker PTZ dedicado (garante que o comando `Stop` nunca se perca ao soltar o stick), fallback automático de `ContinuousMove` para `RelativeMove` e indicador direcional na tela.
- **Assistente Dedicado para DVR / NVR Intelbras**:
  - Gera automaticamente todos os canais (`1` a `32`) no padrão Intelbras:
    - **Main Stream (HD/Full HD)**: `rtsp://user:pass@IP:554/cam/realmonitor?channel=N&subtype=0`
    - **Sub-Stream (Extra/Leve)**: `rtsp://user:pass@IP:554/cam/realmonitor?channel=N&subtype=1`
  - Faz *URL-encoding* automático de caracteres especiais na senha (`@`, `#`, `:`, `!`, `%`, etc.).
- **Atualização Automática via GitHub Releases**:
  - Já vem configurado de fábrica para o repositório `feliphexp/fns-dvr` (e pode ser alterado em **`[-]` Config/GitHub** no Switch ou via `github_repo=` no `cameras.ini`).
  - Ao abrir o app (ou ao pressionar **`R3`** na lista), o **FNS DVR** consulta `https://api.github.com/repos/<owner>/<repo>/releases/latest`, baixa o novo `fns-dvr.nro` com barra de progresso, valida o cabeçalho `NRO0`, substitui com segurança no cartão SD e reinicia automaticamente na nova versão via `envSetNextLoad`.
  - Inclui workflow pronto em `.github/workflows/release.yml` para compilar e publicar o `.nro` automaticamente a cada tag `v*` no GitHub.
- **Estabilidade & Diagnóstico no Switch**:
  - Todas as threads de vídeo FFmpeg rodam com **2 MB de stack** dedicado (`pthread_attr_setstacksize`) e `thread_count = 1`, eliminando estouro de pilha do `libnx`.
  - Varredura de rede via `poll()` (sem limite `FD_SETSIZE`), proteção para modo **Applet** vs **Full RAM** e log detalhado salvo em `sdmc:/switch/fns-dvr/fns-dvr.log`.
- **Player RTSP de Baixa Latência com FFmpeg**:
  - Buffers de socket BSD ampliados para streaming de vídeo contínuo no Switch.
  - Renderização direta em textura YUV (`SDL_PIXELFORMAT_IYUV`) acelerada por GPU (zero conversão CPU quando o stream já chega em YUV420P).
  - Suporte a **Decodificação por Hardware NVDEC (`AV_HWDEVICE_TYPE_NVTEGRA`)** com fallback automático para CPU multi-thread (3 núcleos Cortex-A57).
  - Alternância instantânea entre **RTSP TCP** (recomendado no Wi-Fi do Switch) e **RTSP UDP**, além de reconexão automática.
- **Modo Grade 2×2 (Multi-Câmera)**:
  - Exibe até 4 câmeras simultaneamente usando o Sub-Stream leve (`subtype=1`), com paginação (`L`/`R`) para navegar por DVRs de 8 ou 16 canais.
- **Controle PTZ ONVIF**:
  - Em câmeras compatíveis com ONVIF PTZ, mova o **Analógico Direito** durante a visualização em tela cheia para movimentar a câmera (Pan/Tilt).
- **Interface Otimizada para Switch OLED**:
  - Fundo preto puro (`#000000`), HUD translúcido com auto-ocultação em 4,5 segundos, suporte à **tela sensível ao toque**, fonte nativa do sistema do Switch (acentuação completa em português) e teclado nativo do Switch (`swkbd`).

---

## Instalação no Nintendo Switch

1. Copie o arquivo compilado `fns-dvr.nro` para o cartão SD do Switch:
   ```text
   sdmc:/switch/fns-dvr/fns-dvr.nro
   ```
2. *(Opcional)* Se preferir pré-configurar suas câmeras pelo PC, copie `cameras.ini.example` para:
   ```text
   sdmc:/switch/fns-dvr/cameras.ini
   ```
3. Abra o **Homebrew Menu** no Switch (recomendado em modo **Title Override / Full RAM**, segurando `R` ao abrir um jogo, para desempenho máximo na Grade 2×2 e streams 1080p/H.265).

---

## Controles (Joy-Con / Pro Controller / Touch)

### Tela Inicial (Lista de Câmeras)
| Botão / Ação | Função |
| --- | --- |
| `D-Pad` / `Analógico Esq.` / `Toque` | Navegar entre câmeras |
| `A` (ou 2º toque no card) | Abrir câmera em Tela Cheia (ou autenticar ONVIF) |
| `Y` | **Buscar câmeras ONVIF** na rede local (WS-Discovery) |
| `X` | **Adicionar DVR Intelbras** (IP, porta, usuário, senha, nº de canais) |
| `L` | Adicionar URL **RTSP manual** |
| `R` | Abrir **Grade 2×2** (até 4 câmeras simultâneas) |
| `-` (Minus) | Configurar credenciais ONVIF padrão e **repositório GitHub** |
| `R3` (clicar Analógico Direito) | **Verificar / Instalar atualização** da GitHub Release |
| `ZL` | Remover câmera selecionada |
| `ZR` | Alternar transporte padrão (`TCP` / `UDP`) |
| `+` (Plus) | Sair do aplicativo |

### Tela Cheia (Ao Vivo)
| Botão / Ação | Função |
| --- | --- |
| `Analógico Esquerdo ou Direito` | **Girar câmera rotativa (PTZ Pan/Tilt)** com velocidade proporcional |
| `ZL` (segurar) + `Analógico ▲/▼` | **Zoom In / Zoom Out** em câmeras PTZ |
| `R3` (clicar Analógico Direito) | **PTZ Home** (voltar à posição inicial) |
| `L` / `R` ou `◀` / `▶` | Trocar para câmera anterior / próxima |
| `X` | Alternar **Stream Principal (HD)** ↔ **Sub-Stream (Extra/Leve)** |
| `Y` | Alternar transporte **RTSP TCP** ↔ **UDP** |
| `ZR` | Alternar decodificador **Software CPU** ↔ **Hardware NVTEGRA (NVDEC)** |
| `ZL` (toque curto) | Alternar proporção **Original** ↔ **Preencher Tela** |
| `▲` / `▼` ou `Toque na tela` | Mostrar / ocultar HUD com telemetria (Codec, Resolução, FPS, kbps) |
| `B` | Voltar para a lista |

### Grade 2×2
| Botão / Ação | Função |
| --- | --- |
| `D-Pad` / `Toque` | Selecionar quadrante |
| `A` (ou 2º toque) | Ampliar câmera selecionada para Tela Cheia |
| `L` / `R` | Trocar página (Canais 1–4, 5–8, 9–12...) |
| `X` | Alternar Sub-Stream ↔ Stream Principal na grade |
| `Y` | Alternar RTSP TCP ↔ UDP |
| `B` | Voltar para a lista |

---

## Compilação (devkitPro)

### Dependências (via `dkp-pacman`)
```bash
dkp-pacman -S switch-dev switch-ffmpeg switch-curl switch-sdl2 switch-sdl2_ttf switch-mbedtls
```

### Compilar no Windows
Execute `build.bat` ou abra o terminal MSYS2 do devkitPro na pasta do projeto e rode:
```bash
make -j4
```
O binário final `fns-dvr.nro` será gerado na raiz da pasta.

---

## Estrutura do Projeto

- `Makefile` — Regras de build devkitA64 / `switch_rules` (compatível com diretórios com espaço).
- `include/types.hpp` — Estruturas de câmeras, perfis ONVIF, configurações e telemetria.
- `include/onvif_client.hpp` / `source/onvif_client.cpp` — Descoberta WS-Discovery UDP + cliente ONVIF SOAP 1.2 / WS-Security / PTZ via `libcurl` e `mbedtls`.
- `include/intelbras.hpp` / `source/intelbras.cpp` — Gerador de URLs RTSP Intelbras (`channel` / `subtype`) e URL-encoding seguro de credenciais.
- `include/rtsp_player.hpp` / `source/rtsp_player.cpp` — Decodificador RTSP multi-thread com `switch-ffmpeg`, suporte a `NVTEGRA` e fallback para software.
- `include/config_store.hpp` / `source/config_store.cpp` — Persistência em `sdmc:/switch/fns-dvr/cameras.ini`.
- `include/swkbd_helper.hpp` / `source/swkbd_helper.cpp` — Integração com o teclado virtual nativo do Switch (`swkbd`).
- `include/ui_app.hpp` / `source/ui_app.cpp` — Interface gráfica SDL2/SDL2_ttf otimizada para Switch OLED (Lista, Tela Cheia, Grade 2×2, HUD e Touch).
- `source/main.cpp` — Inicialização de rede (`socketInitialize`, `nifm`), fonte do sistema (`pl`), `libcurl` e `FFmpeg`.
