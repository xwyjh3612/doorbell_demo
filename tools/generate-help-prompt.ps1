param(
    [string]$Ffmpeg = 'F:/ffmpeg/bin/ffmpeg.exe',
    [string]$Voice = 'Microsoft Huihui Desktop'
)

$ErrorActionPreference = 'Stop'
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$dir = Join-Path $repo 'build/call-tones'
New-Item -ItemType Directory $dir -Force | Out-Null
$wav = Join-Path $dir 'help-confirm.wav'
$aac = Join-Path $repo 'main/help_confirm.aac'
Add-Type -AssemblyName System.Speech
$speaker = [System.Speech.Synthesis.SpeechSynthesizer]::new()
try {
    $speaker.SelectVoice($Voice)
    $speaker.Rate = 0
    $speaker.Volume = 100
    $format = [System.Speech.AudioFormat.SpeechAudioFormatInfo]::new(
        16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen,
        [System.Speech.AudioFormat.AudioChannel]::Mono)
    $speaker.SetOutputToWaveFile($wav, $format)
    $speaker.Speak('是否紧急呼救？请确认。')
} finally { $speaker.Dispose() }
& $Ffmpeg -hide_banner -loglevel error -y -i $wav -map_metadata -1 `
    -af 'volume=3dB,alimiter=limit=0.85:level=disabled:latency=1' `
    -c:a aac -profile:a aac_low -ar 16000 -ac 1 -b:a 32k -f adts $aac
if ($LASTEXITCODE -ne 0) { throw '语音求助提示音编码失败。' }
Write-Output "已生成：$aac"
