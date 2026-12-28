# Consumo com um vídeo por monitor

## Resumo

- Com **um vídeo só**, o consumo do decodificador ficou igual ao da versão 0.1.1 (19,4 % contra 19,1 %).
- Com **dois vídeos**, o decodificador vai a 38,1 %: cada vídeo é decodificado.
- **Uma tela coberta** volta para 19,8 %; **as duas cobertas**, 0 %.
- O segundo vídeo em **30 fps** reduz o decodificador de 38,1 % para 32,4 % e o 3D do player de 20,2 % para 10,5 %.

## Condições

- GPU AMD Radeon Graphics (integrada), 16 threads, Windows 11 build 26300.
- Monitor principal 1920x1080 e notebook 1920x1200 (escala 125 %), à esquerda do principal. Na tomada.
- Vídeo principal: H.264 1920x1080, 60 fps, loop de 10,6 s, cerca de 14 Mbps.
- Segundo vídeo: H.264 1920x1200, loop de 20 s; em 60 fps cerca de 16 Mbps, em 30 fps cerca de 28 Mbps.
- Contadores `GPUEngine` do WMI somados por processo, uma amostra a cada ~2,5 s. CPU em % de um núcleo.
- **Uma execução por cenário**: 40 s (16 ou 17 amostras) nos cenários novos, 60 s (26) na referência.

## Resultados

| Cenário | CPU | Decodificador | 3D do player | 3D do DWM | RAM |
| --- | --- | --- | --- | --- | --- |
| 0.1.1, um vídeo nas duas telas | 5,1 % | 19,1 % | 6,9 % | 14,1 % | 33 MB |
| Novo, um vídeo nas duas telas | 5,1 % | 19,4 % | 3,6 % | 11,2 % | 39 MB |
| Dois vídeos, 60 + 60 fps | 9,1 % | 38,1 % | 20,2 % | 14,6 % | 85 MB |
| Dois vídeos, principal coberta | 9,3 % | 19,8 % | 13,6 % | 8,3 % | 74 MB |
| Dois vídeos, ambas cobertas | 0,4 % | 0 % | 0 % | 0 % | 90 MB |
| Dois vídeos, 60 + 30 fps | 8,6 % | 32,4 % | 10,5 % | 11,9 % | 84 MB |

## Limites

- Com uma tela coberta, a CPU não caiu (9,3 % contra 9,1 %). A causa não foi investigada.
- O arquivo de 30 fps tem taxa de bits maior que o de 60 fps, então a comparação 60 x 30 não isola só os quadros.
- Não foram medidos consumo de energia em watts, bateria, outras GPUs nem o boot.
