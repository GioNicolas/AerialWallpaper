# Um vídeo por monitor

## Configurar

No `aerial.ini`, `Video` é o vídeo do **monitor principal do momento**. `Video2` a `Video8` são os dos demais,
da esquerda para a direita (depois de cima para baixo).

```ini
Video=media\aerial.mp4
Video2=media\aerial2.mp4
```

Depois rode `setup\install.ps1` de novo: ele grava o primeiro quadro de cada vídeo como papel de parede do monitor.

## O que esperar

- Sem `Video2`, todos os monitores mostram `Video`, como antes.
- Uma janela maximizada ou em tela cheia pausa só o vídeo daquela tela.
- Monitores com o mesmo arquivo dividem um decodificador.
- Com um monitor só, ele é o principal e mostra `Video`.
- Um vídeo extra ausente ou com erro dá lugar a `Video`; o motivo vai para `logs\aerial.log`. Ele é tentado de
  novo ao mudar as telas, desbloquear ou voltar da suspensão.
- A tela de bloqueio aceita uma imagem só: a do monitor principal.

## Gastar menos

Cada vídeo diferente é decodificado à parte. Use o mesmo arquivo nas telas, ou converta o vídeo da segunda
tela para 30 fps (`tools\prepare-video.ps1 -Fps 30`). Números em [medições](../research/multi-monitor-medicoes.md).
