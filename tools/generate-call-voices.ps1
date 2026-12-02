param(
    [string]$Ffmpeg = 'F:/ffmpeg/bin/ffmpeg.exe',
    [string]$Voice = 'Microsoft Huihui Desktop',
    [string]$BootVoice = 'Microsoft Zira Desktop',
    [switch]$IncomingOnly
)

$ErrorActionPreference = 'Stop'
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$dir = Join-Path $repo 'build/call-tones'
New-Item -ItemType Directory $dir -Force | Out-Null
Add-Type -AssemblyName System.Speech

function Write-Prompt($Name, $File, $Text, $SpokenText, $Pause) {
    $wav = Join-Path $dir "$Name.wav"
    $aac = Join-Path $repo "main/$File"
    $speaker = [System.Speech.Synthesis.SpeechSynthesizer]::new()
    try {
        $speaker.SelectVoice($Voice)
        $speaker.Rate = 0
        $speaker.Volume = 100
        $format = [System.Speech.AudioFormat.SpeechAudioFormatInfo]::new(
            16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen,
            [System.Speech.AudioFormat.AudioChannel]::Mono)
        $speaker.SetOutputToWaveFile($wav, $format)
        $speaker.Speak($SpokenText)
    } finally { $speaker.Dispose() }
    & $Ffmpeg -hide_banner -loglevel error -y -i $wav -map_metadata -1 `
        -af "volume=4dB,alimiter=limit=0.85:level=disabled:latency=1,apad=pad_dur=$Pause" `
        -c:a aac -profile:a aac_low -ar 16000 -ac 1 -b:a 32k -f adts $aac
    if ($LASTEXITCODE -ne 0) { throw "提示音编码失败：$File" }
    [ordered]@{name=$Name; file=$File; text=$Text; voice=$Voice; sample_rate=16000; channels=1;
        size=(Get-Item -LiteralPath $aac).Length;
        sha256=(Get-FileHash -LiteralPath $aac -Algorithm SHA256).Hash.ToLower()}
}

$prompt = [System.Speech.Synthesis.PromptBuilder]::new([Globalization.CultureInfo]::GetCultureInfo('zh-CN'))
$prompt.StartVoice($Voice)
$prompt.AppendText('有对讲呼入，按')
$prompt.EndVoice()
$prompt.StartVoice($BootVoice)
$prompt.AppendText('boot')
$prompt.EndVoice()
$prompt.StartVoice($Voice)
$prompt.AppendText('键接听。')
$prompt.EndVoice()
$voices = @(Write-Prompt incoming ring.aac '有对讲呼入，按 BOOT 键接听。' $prompt '0.75')
if (-not $IncomingOnly) { $voices += Write-Prompt outgoing_intro outgoing_intro.aac '已呼出。' '已呼出。' '0.14' }
$names = @($voices | ForEach-Object { $_.name })
$records = @(Get-Content -LiteralPath (Join-Path $repo 'main/call-tones.json') -Raw | ConvertFrom-Json |
    Where-Object { $_.name -notin $names })
ConvertTo-Json -InputObject @($voices + $records) -Depth 8 |
    Set-Content -LiteralPath (Join-Path $repo 'main/call-tones.json') -Encoding utf8
