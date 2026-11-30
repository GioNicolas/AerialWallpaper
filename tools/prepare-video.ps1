# Converts a source video (e.g. a 4K HEVC aerial) into what the player plays best:
#  - 1080p (or -Height) H.264 High, CRF 16, 10-bit processing with error-diffusion dither (no banding)
#  - high-frame-rate sources are blended down to -Fps (tmix) instead of dropping frames
#  - SEAMLESS LOOP: the last -Fade seconds cross-fade into the first -Fade seconds, and the output
#    starts right after them, so end -> start is invisible
#  - long GOP (one keyframe every 20 s): fewer keyframe "pulses", cheap hardware decode
# Requires ffmpeg/ffprobe on PATH (with zscale), e.g.: winget install Gyan.FFmpeg
param(
    [Parameter(Mandatory)][string]$Source,
    [string]$Output = (Join-Path (Split-Path $PSScriptRoot -Parent) 'media\aerial.mp4'),
    [int]$Height = 1080,
    [int]$Fps = 60,
    [double]$Fade = 2,
    [int]$Crf = 16,
    [switch]$NoHwDecode
)
$ErrorActionPreference = 'Stop'
$inv = [Globalization.CultureInfo]::InvariantCulture
$dur = [double]::Parse((& ffprobe -v error -show_entries format=duration -of csv=p=0 $Source), $inv)
$rate = (& ffprobe -v error -select_streams v:0 -show_entries stream=avg_frame_rate -of csv=p=0 $Source).Trim()
$num, $den = $rate -split '/'
$srcFps = [double]$num / [double]$(if ($den) { $den } else { 1 })
$blend = [math]::Max(1, [math]::Round($srcFps / $Fps))
$trc = (& ffprobe -v error -select_streams v:0 -show_entries stream=color_transfer -of csv=p=0 $Source).Trim()
if ($trc -in 'smpte2084', 'arib-std-b67') { throw "HDR source ($trc) is not supported: use the SDR version of the video" }
# untagged sources: assume BT.709 (zscale needs to know the input colorspace)
$tag = if ($trc -in '', 'unknown') { 'setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709:range=tv,' } else { '' }
if ($dur -le 4 * $Fade) { throw "source too short ($dur s) for a $Fade s cross-fade" }

# output = source[Fade .. Fade+len], whose last Fade seconds blend into source[0 .. Fade]
$len = [math]::Floor(($dur - $Fade - 0.05) * $Fps) / $Fps
$offset = $len - $Fade
$f = { param($x) $x.ToString('0.###', $inv) }
$chain = "${tag}zscale=w=-2:h=${Height}:filter=lanczos,format=yuv420p10le" + $(if ($blend -gt 1) { ",tmix=frames=$blend" } else { '' }) + ",fps=$Fps"
$graph = "[0:v]$chain,trim=start=0.1:duration=$(& $f $len),setpts=PTS-STARTPTS[a];" +
         "[1:v]$chain,trim=duration=$(& $f $Fade),setpts=PTS-STARTPTS[b];" +
         "[a][b]xfade=transition=fade:duration=$(& $f $Fade):offset=$(& $f $offset),zscale=dither=error_diffusion,format=yuv420p[v]"
$hw = if ($NoHwDecode) { @() } else { @('-hwaccel', 'd3d11va') }
New-Item -ItemType Directory -Force (Split-Path $Output) | Out-Null
"source: $(& $f $dur) s @ $(& $f $srcFps) fps -> $(& $f $len) s @ $Fps fps, ${Height}p, loop cross-fade $Fade s"
$gop = 20 * $Fps
& ffmpeg -v error -stats -y @hw -ss (& $f ($Fade - 0.1)) -i $Source @hw -t (& $f ($Fade + 0.1)) -i $Source `
    -filter_complex $graph -map '[v]' -an `
    -c:v libx264 -preset slow -crf $Crf -tune film -x264-params aq-mode=3 -profile:v high -level 4.2 `
    -g $gop -keyint_min $gop -sc_threshold 0 -bf 2 `
    -colorspace bt709 -color_primaries bt709 -color_trc bt709 -color_range tv -movflags +faststart $Output
if ($LASTEXITCODE -ne 0) { throw "ffmpeg failed ($LASTEXITCODE)" }
"done: $Output  (run setup\install.ps1 again to regenerate the 1st frame)"
