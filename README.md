# AerialWallpaper

**English** · [Português](#português)

A native, tiny (~300 KB, no dependencies) animated wallpaper player for **Windows 11** that plays a
looping video behind the desktop icons, designed around one goal: **feel like macOS aerials**.
That means no black flash at boot, the video is already moving when the sign-in screen goes away,
it is seamless from the lock screen, and it is so light you forget it is running.
It also replaces TranslucentTB with a **built-in transparent taskbar** in the same process.

> Tested on Windows 11 25H2 (build 26200), Ryzen 7 5825U / Radeon, single 1080p monitor at 125 % scale.
> It works on my machine; two monitors were tried on one other PC (see *Multiple monitors*); NVIDIA/Intel and other builds are untested.
> Issues and PRs are welcome, but there is no support commitment.

## Highlights (measured)

| | playing | paused (locked, fullscreen app, display off…) |
|---|---|---|
| CPU | ~8 % of one core (≈0.5 % of 16 threads) | ~0.2 % of one core |
| GPU | video decoder ~23 %, 3D **0 %**, DWM ~1 % | 0 |
| RAM | ~36 MB working set | ~34 MB |

For comparison, the previous mpv-based setup on the same machine used 15 % GPU 3D in mpv plus 17 % in DWM.

- **Boot:** video ready at logon + 4.1 s, before the sign-in screen leaves; playback starts at full
  speed the instant the desktop appears. No black frame (checked frame by frame with `FlashProbe`).
- **Lock / unlock:** pauses immediately on Win+L, rewinds to the 1st frame (which *is* the lock screen
  image), and on unlock it moves on from that exact picture.
- **Transparent taskbar:** 141 ms from process start; it survives Explorer restarts without ever showing
  the opaque bar in our samples. Task View (Win+Tab) keeps the default look while open.
- **Pauses** when the display is off, the session is locked, on sleep, Energy Saver, a maximized or
  fullscreen window covering the desktop (games, videos) and, optionally, on battery.

## How it works

- **Media Foundation `IMFMediaEngine`** with hardware decoding in **windowless swapchain** mode: the
  Media Engine presents each frame into a composition swapchain itself. No copies, no conversions.
- **DirectComposition** puts that swapchain behind the icons. DWM composes it (or sends it to an
  overlay plane) without CPU or GDI work.
- A fallback renderer (`Renderer=frameserver`, one `TransferVideoFrame` per frame) exists but costs
  about 2× CPU and 18 % more GPU 3D.

### Why other wallpaper players flash black or start late on 24H2/25H2

1. **A child window of `Progman` is invisible on 24H2/25H2.** `Progman` now draws the wallpaper in a
   DirectComposition visual *above* ordinary child windows. Only after message `0x052C` does Explorer
   draw it in a child `WorkerW` that sits under the icons (`DefView`) and *above* any earlier child.
   The order must be fixed to `DefView (icons) > our surface > WorkerW`.
2. **The new `WorkerW` starts empty (black).** Sending `0x052C` while Explorer is still building the
   desktop exposes an unpainted surface: that is the black flash. AerialWallpaper first shows a
   top-level **bridge window** with the 1st frame, attaches underneath it, and removes the bridge 400 ms later.
3. **The Media Engine accepts `TransferVideoFrame` before it has decoded anything** and returns black.
   The 1st frame is validated before it is ever shown.
4. **The static image must match the 1st video frame exactly.** `install.ps1` asks the player to render
   its own 1st frame (`--snapshot`) and sets it as wallpaper and lock screen, so there is no jump.
5. **Right after logon, Media Foundation is slow.** The source resolver and codec catalog (which queries
   Store codecs through StateRepository) took ~3.5 s and opening the audio endpoint ~1.5 s. The MP4
   source is now created directly from the byte-stream handler on a warm-up thread at logon + 0 ms and
   handed to the Media Engine through `MF_MEDIA_ENGINE_EXTENSION`; the codec catalog and audio are
   warmed in parallel.
6. **Task Scheduler starts tasks at "below normal" priority.** The logon task is registered with normal priority.

## Transparent taskbar (replaces TranslucentTB)

The Windows 11 taskbar is XAML inside Explorer. `AerialTaskbar.dll` (~270 KB) is loaded into it through
the official XAML diagnostics API (`InitializeXamlDiagnosticsEx`, the same mechanism TranslucentTB uses)
and sets the opacity of the background (`BackgroundFill`) and the top line (`BackgroundStroke`) to 0.

| Situation | Taskbar |
|---|---|
| Normal, Start, search, maximized window, Alt+Tab | 100 % transparent, no line |
| Task View (Win+Tab) open | Windows default (back to transparent when closed) |
| AerialWallpaper exits (`--quit`) | Windows default |

- Same process as the wallpaper: no extra app, no extra startup entry.
- Task View is detected from window events (no polling): it is the `XamlExplorerHostIslandWindow` that
  covers the whole monitor (Alt+Tab uses the same class but only the work area).
- If TranslucentTB is installed, `install.ps1` turns off **only its auto-start** (both would fight over
  the same bar); `uninstall.ps1` restores it. Use `-KeepTranslucentTB` to skip, or `TransparentTaskbar=0`.
- The DLL stays loaded in Explorer until Explorer restarts. To update it, rename the old one (Windows
  allows renaming a DLL in use) and copy the new one; `build.sh` does that.
- Antivirus note: a DLL loaded into Explorer can look suspicious. Release binaries are built by GitHub
  Actions from this source, with SHA-256 sums.

## Lock screen and sign-in screen

Truly animating the lock and sign-in screens would require injecting code into `LockApp`/`LogonUI`,
which run on Winlogon's secure desktop. That is fragile and weakens sign-in security, so it is **not
done**. Instead, the lock screen is exactly the 1st frame and the video starts from it.

**Optional (admin):** the sign-in screen blurs the image (acrylic). To keep it sharp, run
`setup\elevated-setup.ps1` as administrator. It creates a restore point, backs up the key and sets
`HKLM\SOFTWARE\Policies\Microsoft\Windows\System\DisableAcrylicBackgroundOnLogon=1`.

## Multiple monitors

`Video` plays on the **current primary monitor**. `Video2`, `Video3` … `Video8` play on the other monitors,
ordered left to right, then top to bottom. A monitor without its own video (or whose file is missing or broken)
plays `Video`.

```ini
Video=media\aerial.mp4
Video2=media\monitor2.mp4
```

- The rule follows the **role, not the screen**: whichever monitor is primary shows `Video`. A laptop used
  alone becomes the primary and shows `Video`, not `Video2`.
- Monitors with the same file share one decoder. Each video pauses when all of its monitors are covered.
- **Run `setup\install.ps1` again after changing monitors or videos.** It renders one static image per monitor
  connected at that moment; until then, the image shown at boot may differ from the video. The player itself
  never rewrites your wallpaper.
- **Lock screen limitation:** Windows takes a single lock screen image, so it is always the 1st frame of the
  primary monitor. On the other monitors there may be a visible jump when unlocking.
- The `frameserver` renderer plays `Video` only.

Guide: [one video per monitor](docs/guides/um-video-por-monitor.md). Measured cost: [measurements](docs/research/multi-monitor-medicoes.md) (both in Portuguese).


## Video

**No video is included.** Use any video you have the right to use. The project was built around
Apple's tvOS/macOS aerial videos, which are Apple's property and are not distributed here.

`tools\prepare-video.ps1` (needs `ffmpeg`, e.g. `winget install Gyan.FFmpeg`) converts a source video
into what the player plays best: 1080p60 H.264 High, CRF 16, 10-bit processing with dithering (no
banding), high-frame-rate sources blended down instead of dropping frames, a 20 s GOP, and a
**seamless loop** (the last 2 s cross-fade into the first 2 s):

```powershell
powershell -ExecutionPolicy Bypass -File tools\prepare-video.ps1 -Source "C:\path\to\source.mov"
# -> media\aerial.mp4   (options: -Height 1440 -Fps 60 -Fade 2 -Crf 16)
```

SDR sources only (HDR/PQ is refused).

## Install

1. Download `AerialWallpaper.zip` from [Releases](../../releases) (or build it, see below) and extract it
   to a permanent folder, e.g. `%LOCALAPPDATA%\AerialWallpaper`.
2. Put your video at `media\aerial.mp4` (see *Video*).
3. Run:
   ```powershell
   powershell -ExecutionPolicy Bypass -File setup\install.ps1
   ```
   No admin needed. It backs up your current wallpaper/lock screen settings to
   `%LOCALAPPDATA%\AerialWallpaper\backup`, renders the 1st frame for each monitor, sets it as that monitor's
   wallpaper (the primary's also as lock screen), and registers the `AerialWallpaper` logon task.

After changing videos or monitors, run `install.ps1` again to regenerate the 1st frames.

**Uninstall:** `powershell -ExecutionPolicy Bypass -File setup\uninstall.ps1`

## Configuration (`aerial.ini`, section `[Wallpaper]`)

| Key | Default | Effect |
|---|---|---|
| `Video` | `media\aerial.mp4` | video of the primary monitor, and default for the others |
| `Video2` … `Video8` | (empty) | videos of the other monitors (see *Multiple monitors*) |
| `EaseInMs` | `1400` | ramp-up when the video is ready only after the desktop shows (0 = full speed) |
| `FadeInMs` | `0` | opacity fade when attaching (not needed with identical frames) |
| `RewindOnLock` | `1` | rewind on lock so unlock starts from the lock screen image |
| `PauseWhenCovered` | `1` | pause with a maximized or fullscreen window |
| `PauseOnEnergySaver` | `1` | pause with Energy Saver on |
| `PauseOnBattery` | `0` | pause on battery |
| `Log` | `1` | write `logs\aerial.log` (timestamps relative to boot and logon) |
| `Renderer` | `swapchain` | `frameserver` = fallback renderer |
| `TransparentTaskbar` | `1` | transparent taskbar (0 = default taskbar) |

## Command line

```
AerialWallpaper.exe                       start (single instance)
AerialWallpaper.exe --quit                stop the running instance (restores the taskbar)
AerialWallpaper.exe --snapshot x.bmp [--at X,Y]
                                          write the 1st frame exactly as the player renders it, for the
                                          monitor containing point X,Y (physical pixels; default: primary)
AerialWallpaper.exe --simulate lock|unlock    test the lock cycle without locking
```

## Building

[llvm-mingw](https://github.com/mstorsjo/llvm-mingw) (UCRT, x86_64), from Git Bash or MSYS2:

```sh
CXX=/path/to/llvm-mingw/bin/x86_64-w64-mingw32-clang++ ./build.sh
```

Output: `AerialWallpaper.exe`, `AerialTaskbar.dll`, `tools\FlashProbe.exe`, `tools\TapInject.exe`.

## Measurement tools

- `tools\FlashProbe.exe <seconds> <out.csv>` captures the screen with Desktop Duplication and logs
  brightness, black fraction and frame-to-frame difference, plus logon/desktop/Explorer events.
  `setup\validation-on.ps1` runs it at every logon and lock; `tools\analyze_probe.py` and
  `tools\timeline.py` summarize the CSVs.
- `tools\verify_static.py` compares the wallpaper and lock screen images Windows actually shows with the 1st frame.
- `tools\TapInject.exe <dll> [init]` loads a taskbar module build into Explorer (development).

Source code comments and log messages are in Brazilian Portuguese.

## License

MIT. Not affiliated with Apple or Microsoft. Video content belongs to its respective owners.

---

## Português

[English](#aerialwallpaper) · **Português**

Player de wallpaper animado nativo e minúsculo (~300 KB, sem dependências) para o **Windows 11**. Ele toca
um vídeo em loop atrás dos ícones da área de trabalho com um objetivo: **parecer os aéreos do macOS**.
Isso quer dizer sem piscada preta no boot, com o vídeo já andando quando a tela de senha sai, contínuo
desde a tela de bloqueio e tão leve que você esquece que ele está rodando.
Ele também substitui o TranslucentTB com uma **barra de tarefas transparente embutida**, no mesmo processo.

> Testado no Windows 11 25H2 (build 26200), Ryzen 7 5825U / Radeon, um monitor 1080p com escala de 125 %.
> Funciona na minha máquina; dois monitores foram testados em outro PC (veja *Vários monitores*); NVIDIA/Intel e outros builds não
> foram testadas. Issues e PRs são bem-vindos, mas não há compromisso de suporte.

## Destaques (medidos)

| | tocando | pausado (bloqueio, app em tela cheia, tela desligada…) |
|---|---|---|
| CPU | ~8 % de 1 núcleo (≈0,5 % de 16 threads) | ~0,2 % de 1 núcleo |
| GPU | decodificador de vídeo ~23 %, 3D **0 %**, DWM ~1 % | 0 |
| RAM | ~36 MB de working set | ~34 MB |

Para comparação, a solução anterior com mpv, na mesma máquina, usava 15 % de GPU 3D no mpv e mais 17 % no DWM.

- **Boot:** o vídeo fica pronto em logon + 4,1 s, antes de a tela de senha sair, e começa em velocidade
  normal no instante em que o desktop aparece. Sem quadro preto (conferido quadro a quadro com o `FlashProbe`).
- **Bloqueio e desbloqueio:** pausa na hora com Win+L e volta ao 1º quadro (que *é* a imagem da tela de
  bloqueio); ao desbloquear, segue a partir dessa mesma imagem.
- **Barra transparente:** 141 ms desde o início do processo. Sobrevive a reinícios do Explorer sem que
  nenhuma amostra pegasse a barra opaca. A Visão de Tarefas (Win+Tab) mantém o visual padrão enquanto aberta.
- **Pausa** com a tela desligada, a sessão bloqueada, na suspensão, na Economia de Energia, com uma janela
  maximizada ou em tela cheia cobrindo o desktop (jogos, vídeos) e, opcionalmente, na bateria.

## Como funciona

- **`IMFMediaEngine` do Media Foundation** com decodificação por hardware em modo **windowless swapchain**:
  o próprio Media Engine apresenta cada quadro num swapchain de composição. Sem cópias nem conversões.
- O **DirectComposition** põe esse swapchain atrás dos ícones. O DWM o compõe (ou manda para um plano de
  overlay) sem trabalho de CPU nem GDI.
- Há um renderizador reserva (`Renderer=frameserver`, um `TransferVideoFrame` por quadro), mas ele custa
  cerca de 2× mais CPU e 18 % a mais de GPU 3D.

### Por que outros players piscam preto ou começam atrasados no 24H2/25H2

1. **Uma janela-filha do `Progman` fica invisível no 24H2/25H2.** O `Progman` agora desenha o wallpaper num
   visual DirectComposition *acima* das filhas comuns. Só depois da mensagem `0x052C` o Explorer passa a
   desenhá-lo num `WorkerW` filho, que fica abaixo dos ícones (`DefView`) e *acima* de qualquer filha criada
   antes. É preciso acertar a ordem para `DefView (ícones) > nossa superfície > WorkerW`.
2. **O `WorkerW` novo nasce vazio (preto).** Mandar o `0x052C` com o Explorer ainda montando o desktop expõe
   uma superfície não pintada: essa é a piscada preta. O AerialWallpaper mostra antes uma **janela-ponte**
   top-level com o 1º quadro, anexa por baixo dela e só a remove 400 ms depois.
3. **O Media Engine aceita `TransferVideoFrame` antes de ter decodificado algo** e devolve preto. O 1º quadro
   é validado antes de aparecer.
4. **A imagem estática precisa ser idêntica ao 1º quadro do vídeo.** O `install.ps1` pede ao player que
   renderize o próprio 1º quadro (`--snapshot`) e o define como wallpaper e tela de bloqueio, então não há salto.
5. **Logo após o logon, o Media Foundation é lento.** O resolvedor de fontes e o catálogo de codecs (que
   consulta os codecs da Store via StateRepository) levavam ~3,5 s, e abrir a saída de áudio ~1,5 s. Agora a
   fonte MP4 é criada direto pelo manipulador de byte stream numa thread de aquecimento, em logon + 0 ms, e
   entregue ao Media Engine via `MF_MEDIA_ENGINE_EXTENSION`; o catálogo de codecs e o áudio são aquecidos em paralelo.
6. **O Agendador de Tarefas inicia tarefas com prioridade "abaixo do normal".** A tarefa de logon é
   registrada com prioridade normal.

## Barra de tarefas transparente (substitui o TranslucentTB)

A barra do Windows 11 é XAML dentro do Explorer. O `AerialTaskbar.dll` (~270 KB) é carregado nela pela API
oficial de diagnóstico XAML (`InitializeXamlDiagnosticsEx`, o mesmo mecanismo do TranslucentTB) e zera a
opacidade do fundo (`BackgroundFill`) e da linha do topo (`BackgroundStroke`).

| Situação | Barra |
|---|---|
| Normal, Iniciar, pesquisa, janela maximizada, Alt+Tab | 100 % transparente, sem linha |
| Visão de Tarefas (Win+Tab) aberta | padrão do Windows (volta a transparente ao fechar) |
| AerialWallpaper encerrado (`--quit`) | padrão do Windows |

- Mesmo processo do wallpaper: sem app extra, sem outra entrada de inicialização.
- A Visão de Tarefas é detectada por eventos de janela (sem polling): é a `XamlExplorerHostIslandWindow` que
  cobre o monitor inteiro (o Alt+Tab usa a mesma classe, mas só cobre a área de trabalho).
- Se o TranslucentTB estiver instalado, o `install.ps1` desliga **só a inicialização automática** dele (os dois
  brigariam pela mesma barra), e o `uninstall.ps1` a restaura. Use `-KeepTranslucentTB` para pular, ou `TransparentTaskbar=0`.
- A DLL fica carregada no Explorer até ele reiniciar. Para atualizá-la, renomeie a antiga (o Windows permite
  renomear uma DLL em uso) e copie a nova; o `build.sh` faz isso.
- Sobre antivírus: uma DLL carregada no Explorer pode parecer suspeita. Os binários das releases são
  compilados pelo GitHub Actions a partir deste código, com somas SHA-256.

## Tela de bloqueio e tela de senha

Animar de verdade a tela de bloqueio e a de senha exigiria injetar código no `LockApp`/`LogonUI`, que rodam no
desktop seguro do Winlogon. Isso é frágil e enfraquece a segurança do logon, por isso **não é feito**. Em vez
disso, a tela de bloqueio é exatamente o 1º quadro, e o vídeo parte dele.

**Opcional (admin):** a tela de senha desfoca a imagem (acrílico). Para mantê-la nítida, rode
`setup\elevated-setup.ps1` como administrador. Ele cria um ponto de restauração, faz backup da chave e define
`HKLM\SOFTWARE\Policies\Microsoft\Windows\System\DisableAcrylicBackgroundOnLogon=1`.

## Vários monitores

`Video` toca no **monitor principal do momento**. `Video2`, `Video3` … `Video8` tocam nos demais monitores,
ordenados da esquerda para a direita e depois de cima para baixo. Um monitor sem vídeo próprio (ou com o arquivo
ausente ou com defeito) toca o `Video`.

```ini
Video=media\aerial.mp4
Video2=media\monitor2.mp4
```

- A regra segue o **papel, não a tela**: o monitor que for o principal mostra o `Video`. Um notebook usado
  sozinho vira o principal e mostra o `Video`, não o `Video2`.
- Monitores com o mesmo arquivo dividem um decodificador. Cada vídeo pausa quando todos os monitores dele estão cobertos.
- **Rode o `setup\install.ps1` de novo depois de mudar as telas ou os vídeos.** Ele gera uma imagem estática por
  monitor conectado naquele momento; até lá, a imagem do boot pode diferir do vídeo. O player nunca regrava o
  seu papel de parede.
- **Limitação da tela de bloqueio:** o Windows aceita uma imagem só, então ela é sempre o 1º quadro do monitor
  principal. Nos outros monitores pode haver um salto visível ao desbloquear.
- O renderizador `frameserver` toca só o `Video`.

Guia: [um vídeo por monitor](docs/guides/um-video-por-monitor.md). Consumo medido: [medições](docs/research/multi-monitor-medicoes.md).


## Vídeo

**Nenhum vídeo é incluído.** Use qualquer vídeo que você tenha direito de usar. O projeto foi feito em torno
dos vídeos aéreos do tvOS/macOS da Apple, que são propriedade da Apple e não são distribuídos aqui.

O `tools\prepare-video.ps1` (precisa do `ffmpeg`, por exemplo `winget install Gyan.FFmpeg`) converte um vídeo de
origem no que o player toca melhor: 1080p60 H.264 High, CRF 16, processamento em 10 bits com dithering (sem
banding), fontes de taxa alta mescladas em vez de descartar quadros, GOP de 20 s e **loop sem emenda** (os
últimos 2 s se fundem nos 2 primeiros):

```powershell
powershell -ExecutionPolicy Bypass -File tools\prepare-video.ps1 -Source "C:\caminho\do\video.mov"
# -> media\aerial.mp4   (opções: -Height 1440 -Fps 60 -Fade 2 -Crf 16)
```

Só fontes SDR (HDR/PQ é recusado).

## Instalação

1. Baixe o `AerialWallpaper.zip` em [Releases](../../releases) (ou compile, veja abaixo) e extraia numa pasta
   permanente, por exemplo `%LOCALAPPDATA%\AerialWallpaper`.
2. Coloque o seu vídeo em `media\aerial.mp4` (veja *Vídeo*).
3. Rode:
   ```powershell
   powershell -ExecutionPolicy Bypass -File setup\install.ps1
   ```
   Não precisa de admin. Ele faz backup das configurações atuais de wallpaper e tela de bloqueio em
   `%LOCALAPPDATA%\AerialWallpaper\backup`, renderiza o 1º quadro de cada monitor, define-o como wallpaper daquele
   monitor (o do principal também como tela de bloqueio) e registra a tarefa de logon `AerialWallpaper`.

Depois de trocar vídeos ou monitores, rode o `install.ps1` de novo para regenerar os primeiros quadros.

**Desinstalar:** `powershell -ExecutionPolicy Bypass -File setup\uninstall.ps1`

## Configuração (`aerial.ini`, seção `[Wallpaper]`)

| Chave | Padrão | Efeito |
|---|---|---|
| `Video` | `media\aerial.mp4` | vídeo do monitor principal e padrão dos demais |
| `Video2` … `Video8` | (vazio) | vídeos dos outros monitores (veja *Vários monitores*) |
| `EaseInMs` | `1400` | aceleração quando o vídeo só fica pronto depois de o desktop aparecer (0 = velocidade normal direto) |
| `FadeInMs` | `0` | fade de opacidade ao anexar (desnecessário com quadros idênticos) |
| `RewindOnLock` | `1` | rebobina ao bloquear, para o desbloqueio partir da imagem da tela de bloqueio |
| `PauseWhenCovered` | `1` | pausa com janela maximizada ou em tela cheia |
| `PauseOnEnergySaver` | `1` | pausa com a Economia de Energia ligada |
| `PauseOnBattery` | `0` | pausa na bateria |
| `Log` | `1` | grava `logs\aerial.log` (carimbos relativos ao boot e ao logon) |
| `Renderer` | `swapchain` | `frameserver` = renderizador reserva |
| `TransparentTaskbar` | `1` | barra de tarefas transparente (0 = barra padrão) |

## Linha de comando

```
AerialWallpaper.exe                       inicia (instância única)
AerialWallpaper.exe --quit                encerra a instância em execução (restaura a barra)
AerialWallpaper.exe --snapshot x.bmp [--at X,Y]
                                          grava o 1º quadro exatamente como o player o renderiza, do monitor
                                          que contém o ponto X,Y (pixels físicos; padrão: principal)
AerialWallpaper.exe --simulate lock|unlock    testa o ciclo de bloqueio sem bloquear
```

## Compilação

[llvm-mingw](https://github.com/mstorsjo/llvm-mingw) (UCRT, x86_64), pelo Git Bash ou MSYS2:

```sh
CXX=/caminho/do/llvm-mingw/bin/x86_64-w64-mingw32-clang++ ./build.sh
```

Gera `AerialWallpaper.exe`, `AerialTaskbar.dll`, `tools\FlashProbe.exe` e `tools\TapInject.exe`.

## Ferramentas de medição

- `tools\FlashProbe.exe <segundos> <saida.csv>` captura a tela via Desktop Duplication e registra brilho, fração
  de preto e diferença entre quadros, além de eventos de logon, desktop e Explorer. O `setup\validation-on.ps1`
  o executa a cada logon e bloqueio; `tools\analyze_probe.py` e `tools\timeline.py` resumem os CSVs.
- `tools\verify_static.py` compara as imagens de wallpaper e de tela de bloqueio que o Windows realmente mostra com o 1º quadro.
- `tools\TapInject.exe <dll> [init]` carrega um build do módulo da barra no Explorer (desenvolvimento).

Os comentários do código e as mensagens de log estão em português.

## Licença

MIT. Sem afiliação com a Apple ou a Microsoft. O conteúdo dos vídeos pertence aos respectivos donos.
