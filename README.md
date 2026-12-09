<p align="center">
  <img src="docs/icon-hires.jpg" alt="FNS DVR Icon" width="180" />
</p>

<h1 align="center">FNS DVR — Cliente ONVIF / RTSP / PTZ para Nintendo Switch</h1>

<p align="center">
  Visualizador leve em C++17 otimizado para a tela <strong>Switch OLED</strong>, construído com <strong>devkitPro (<code>libnx</code>)</strong>, <strong>FFmpeg (<code>switch-ffmpeg</code>)</strong>, <strong>libcurl</strong>, <strong>libjpeg</strong> e <strong>SDL2 / SDL2_ttf</strong>.
</p>

---

## Principais Recursos (v1.3.0)

- **Interface Exclusiva *Obsidian Tactical OLED UI***:
  - Cards elevados com cantos arredondados, sombra suave, halo luminoso ciano/esmeralda (*OLED glow*), emblemas vetoriais de lente/PTZ por dispositivo, radar animado durante buscas e autenticação, barra inferior com **glifos nativos dos botões Joy-Con totalmente tocáveis**, ícones gráficos de **Wi-Fi e Bateria**, **HUD flutuante glassmorphism** em Tela Cheia e **bússola radar PTZ em tempo real**.

- **Configuração 100% Automática (Zero-Config)**:
  - Ao abrir pela primeira vez, executa automaticamente:
    1. **WS-Discovery ONVIF** (UDP multicast `239.255.255.250:3702` + fallback broadcast).
    2. **Varredura ativa da sub-rede `/24`** (detecta câmeras que bloqueiam multicast, incluindo Tapo porta `2020`, ICSEE/Yoosee `8899` e DVRs/câmeras na porta RTSP `554`).
    3. **Autenticação ONVIF Multi-Estratégia** (WS-Security `PasswordDigest` sem replay de nonce, `HTTP Digest`, `PasswordText`, **Media v10 + Media2 v20** `tr2:` e fallback RTSP Digest direto — compatível com **Intelbras Mibo iM3/iM4/iM5/iM7-S**, **DVRs MHDX/NVD**, Dahua, Hikvision, Tapo, Reolink, XMeye/ICSEE e Yoosee).
    4. **Auto-nomeação inteligente**, agrupamento de **Main + Sub-Stream** por canal e abertura direta na visualização.
- **Edição Rápida de Credenciais em Background (`L3`)**:
  - Pressione **`L3`** (clique no Analógico Esquerdo) em qualquer câmera na lista para editar **Usuário, Senha / Chave de Acesso e Nome** com texto visível (ideal para digitar chaves da etiqueta de câmeras Intelbras Mibo sem erros) e autenticação assíncrona sem travar a tela.
- **Controle Completo de Câmeras Rotativas (PTZ) + Presets**:
  - **Analógico Esquerdo ou Direito**: Pan/Tilt 360° proporcional com worker dedicado (nunca perde o comando `Stop` ao soltar o stick) e fallback automático `ContinuousMove` ↔ `RelativeMove`.
  - **`ZL` (segurar) + Analógico**: Zoom óptico PTZ.
  - **`L3`**: Cicla entre os **Presets PTZ** salvos na câmera.
  - **`R3`**: Retorna à posição inicial (**PTZ Home**).
- **Zoom Digital Suave (1.0× até 4.0×) em Câmeras Fixas**:
  - Em câmeras sem PTZ físico, segure **`ZL` + Analógico ▲/▼** para ampliar até 4×, mova o **Analógico** para deslizar pela área ampliada e pressione **`R3`** para resetar.
- **Captura de Foto (Snapshot JPEG)**:
  - Pressione **`-` (Minus)** durante a visualização em Tela Cheia para salvar uma foto JPEG de alta qualidade direto em `sdmc:/switch/fns-dvr/snapshots/`.
- **Modo Patrulha / Auto-Tour (`+`)**:
  - Pressione **`+` (Plus)** em Tela Cheia para alternar automaticamente entre todas as câmeras a cada 10 segundos (com barra de progresso discreta no topo).
- **Otimizado para Switch OLED**:
  - Fundo preto puro (`#000000`), **`appletSetMediaPlaybackState(true)`** para manter a tela ligada enquanto monitora câmeras, HUD com **relógio + bateria**, auto-fallback RTSP **TCP ↔ UDP**, decodificação **Software CPU / Hardware NVDEC (`NVTEGRA`)**, e **Grade 2×2** com paginação.
- **Atualização Automática via GitHub Releases**:
  - Pré-configurado para `feliphexp/fns-dvr` (baixa o novo `fns-dvr.nro` com barra de progresso, valida o cabeçalho `NRO0`, substitui com backup/rollback e reinicia automaticamente).

---

## Instalação no Nintendo Switch

1. Baixe o `fns-dvr.nro` na aba [Releases](https://github.com/feliphexp/fns-dvr/releases) e copie para o cartão SD:
   ```text
   sdmc:/switch/fns-dvr/fns-dvr.nro
   ```
2. Abra pelo **Homebrew Menu** (recomendado em modo **Full RAM / Title Override**, segurando `R` ao abrir um jogo).

---

## Controles (Joy-Con / Pro Controller / Touch)

### Lista de Câmeras
| Botão / Ação | Função |
| --- | --- |
| `D-Pad` / `Analógico Esq.` / `Toque` | Navegar entre câmeras |
| `A` (ou 2º toque) | Abrir câmera em Tela Cheia (ou autenticar) |
| `L3` (clicar Analógico Esq.) | **Editar Usuário / Senha / Nome** e re-autenticar |
| `Y` | **Auto-configurar** câmeras na rede (ONVIF + Sub-rede `/24`) |
| `X` | **Adicionar DVR / NVR Intelbras** (4, 8, 16 ou 32 canais) |
| `L` | Adicionar URL **RTSP manual** |
| `R` | Abrir **Grade 2×2** |
| `-` (Minus) | Configurar credenciais padrão e repositório GitHub |
| `R3` (clicar Analógico Dir.) | **Verificar / Instalar atualização** do GitHub |
| `ZL` | Remover câmera selecionada |
| `ZR` | Alternar transporte padrão (`TCP` / `UDP`) |
| `+` (Plus) | Sair do aplicativo |

### Tela Cheia (Ao Vivo)
| Botão / Ação | Função |
| --- | --- |
| `Analógico Esq. ou Dir.` | **Girar câmera PTZ** (ou **Pan Digital** se ampliada) |
| `ZL` (segurar) + `Analógico ▲/▼` | **Zoom óptico PTZ** ou **Zoom Digital (1×–4×)** |
| `L3` | Ciclar **Presets PTZ** salvos na câmera |
| `R3` | **PTZ Home** (ou resetar Zoom Digital) |
| `-` (Minus) | **Capturar Foto (Snapshot JPEG)** no cartão SD |
| `+` (Plus) | Ligar / desligar **Modo Patrulha (Auto-Tour)** |
| `L` / `R` ou `◀` / `▶` | Câmera anterior / próxima |
| `X` | Alternar **Stream Principal (HD)** ↔ **Sub-Stream (Extra)** |
| `Y` | Alternar **RTSP TCP** ↔ **UDP** |
| `ZR` | Alternar **Software CPU** ↔ **Hardware NVDEC (`NVTEGRA`)** |
| `ZL` (toque curto) | Alternar **Proporção Original** ↔ **Preencher Tela** |
| `▲` / `▼` ou `Toque` | Mostrar / ocultar HUD com telemetria |
| `B` | Voltar para a lista |

---

## Compilação (devkitPro)

```bash
dkp-pacman -S switch-dev switch-ffmpeg switch-curl switch-sdl2 switch-sdl2_ttf switch-mbedtls switch-libjpeg-turbo
make clean && make -j4
```
No Windows, basta executar `build.bat`.
