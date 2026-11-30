# Confere a continuidade: imagem estática que o Windows exibe (TranscodedWallpaper) e imagem da
# tela de bloqueio vs. 1º quadro renderizado pelo player (media/first-frame.png).
# Uso: python -I tools/verify_static.py [pasta_do_app]
import os, sys, glob
import numpy as np
from PIL import Image

app = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ref = np.asarray(Image.open(os.path.join(app, 'media', 'first-frame.png')).convert('RGB')).astype(np.int16)

def cmp(name, path):
    try:
        im = Image.open(path).convert('RGB')
    except Exception as e:
        print(f'{name}: não foi possível abrir ({e})'); return
    if im.size != (ref.shape[1], ref.shape[0]):
        print(f'{name}: tamanho {im.size} ≠ {ref.shape[1]}x{ref.shape[0]} (o Windows reescala; comparação aproximada)')
        im = im.resize((ref.shape[1], ref.shape[0]), Image.LANCZOS)
    d = np.abs(np.asarray(im).astype(np.int16) - ref)
    bias = (np.asarray(im).astype(np.float32) - ref).mean((0, 1))
    print(f'{name}: mad {d.mean():.2f}  p99 {np.percentile(d, 99):.0f}  máx {d.max()}  viés RGB {bias.round(2)}')

cmp('papel de parede (TranscodedWallpaper)', os.path.expandvars(r'%APPDATA%\Microsoft\Windows\Themes\TranscodedWallpaper'))
for p in glob.glob(r'C:\ProgramData\Microsoft\Windows\SystemData\*\ReadOnly\LockScreen_*\*'):
    cmp('tela de bloqueio ' + os.path.basename(p), p)
