param(
    [ValidateSet('voice', 'voice-radar', 'voice-radar60', 'mainboard-v6', 'mainboard-v6-radar60', 'mainboard-v7', 'mainboard-v7-radar60')]
    [string]$Variant = 'voice',
    [ValidateSet('AT', 'USB', 'WiFi')]
    [string]$VoiceTransport = 'AT',
    [switch]$Provisioning,
    [ValidateRange(1, 32)]
    [int]$Jobs = 2
)
$ErrorActionPreference = 'Stop'
$voiceWorkspace = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
if (-not $env:IDF_PATH) { throw '请先启用ESP-IDF环境（运行ESP-IDF的export.ps1）。' }
$voiceIdfPython = if ($env:IDF_PYTHON_ENV_PATH) { Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts\python.exe' }
$voicePython = if ($voiceIdfPython -and (Test-Path -LiteralPath $voiceIdfPython)) {
    $voiceIdfPython
} else { (Get-Command python -ErrorAction Stop).Source }
$voiceIdf = Join-Path $env:IDF_PATH 'tools\idf.py'
if ($VoiceTransport -eq 'USB') {
    if ($PSBoundParameters.ContainsKey('Variant')) {
        throw 'USB 暂只支持已验证的 ML307C-DL / ESP32-S3 16 MB 开发板配置，请不要同时指定 -Variant。'
    }
    $usbRecipe = Join-Path $voiceWorkspace 'examples\ml307_usb_net_demo\prepare_ml307c_voice.py'
    $usbArgs = @('--product')
    if ($Provisioning) { $usbArgs += '--provisioning' }
    & $voicePython $usbRecipe @usbArgs
    if ($LASTEXITCODE -ne 0) { throw 'USB 固件准备失败' }
    $usbFolder = if ($Provisioning) { 'firmware-usb-platform' } else { 'firmware-usb' }
    $usbSource = Join-Path $voiceWorkspace ('build\' + $usbFolder + '-src')
    $usbBuild = Join-Path $voiceWorkspace ('build\' + $usbFolder)
    & $voicePython $voiceIdf -C $usbSource -B $usbBuild `
        -D "SDKCONFIG=$($usbBuild.Replace('\','/'))/sdkconfig" -D 'IDF_TARGET=esp32s3' reconfigure
    if ($LASTEXITCODE -ne 0) { throw 'USB 固件配置失败' }
    & cmake --build $usbBuild --parallel $Jobs
    if ($LASTEXITCODE -ne 0) { throw 'USB 固件编译失败' }
    $usbImage = Join-Path $usbBuild $(if ($Provisioning) { 'voice-usb-rndis-platform.bin' } else { 'voice-usb-rndis.bin' })
    Copy-Item -LiteralPath (Join-Path $usbBuild 'doorbell_demo.bin') -Destination $usbImage -Force
    Write-Output "已生成 USB 固件：$usbImage"
    return
}
$voiceIsWifi = $VoiceTransport -eq 'WiFi'
$voiceBuild = Join-Path $voiceWorkspace $(if ($voiceIsWifi) {
    if ($Provisioning) { 'build\firmware-wifi-platform' } else { 'build\firmware-wifi' }
} elseif ($Provisioning) { 'build\firmware-at-platform' } else { 'build' })
$voiceConfigDir = if ($voiceIsWifi) { $voiceBuild } else {
    Join-Path $voiceWorkspace $(if ($Provisioning) { 'build\firmware-profile-platform' } else { 'build\firmware-profile' })
}
$voiceConfig = Join-Path $voiceConfigDir 'sdkconfig'
$voiceOutput = Join-Path $voiceWorkspace 'outputs\firmware'
New-Item -ItemType Directory -Path $voiceConfigDir, $voiceOutput -Force | Out-Null
# Seed from the project's tested hardware configuration, without changing it.
# A single private build config allows incremental builds when switching variants.
if (-not (Test-Path -LiteralPath $voiceConfig)) {
    $voiceSeed = Join-Path $voiceWorkspace 'sdkconfig'
    if (-not (Test-Path -LiteralPath $voiceSeed)) {
        throw '请先按项目说明配置ESP32-S3硬件并生成根目录sdkconfig。'
    }
    Copy-Item -LiteralPath $voiceSeed -Destination $voiceConfig
}
$voiceLines = @(Get-Content -LiteralPath $voiceConfig -Encoding UTF8 |
    Where-Object { $_ -notmatch '^(?:# )?CONFIG_VOICE_(RADAR_(ENABLE|R60)|POWER_MONITOR_ENABLE|STATUS_INDICATOR_ENABLE|WIFI_TRANSPORT)(?:=| is not set)' })
if ($voiceIsWifi) {
    $voiceLines = @($voiceLines | Where-Object { $_ -notmatch '^(?:# )?CONFIG_(?:APP_PROJECT_VER(?:_FROM_(?:CONFIG|BUILD))?|ESP_WIFI_STATIC_(?:RX|TX)_BUFFER_NUM|LWIP_IP4_REASSEMBLY|ESP_SYSTEM_PANIC_\w+)(?:=| is not set)' })
    # The TURN envelope can push a complete browser DTLS ClientHello over the IPv4 MTU.
    $voiceLines += 'CONFIG_VOICE_WIFI_TRANSPORT=y', 'CONFIG_LWIP_IP4_REASSEMBLY=y', 'CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT=y'
    $voiceRevision = (& git -C $voiceWorkspace rev-parse --short HEAD).Trim()
    if ($LASTEXITCODE -ne 0) { throw '无法确定 Wi-Fi 固件版本' }
    $voiceLines += @('CONFIG_APP_PROJECT_VER_FROM_CONFIG=y', ('CONFIG_APP_PROJECT_VER="wifi-direct-' + $voiceRevision + '"'))
    # Keep internal RAM available for the call and MQTT tasks when Wi-Fi and BLE run together.
    $voiceLines += @('CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=10','CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM=8')
} else {
    $voiceLines += '# CONFIG_VOICE_WIFI_TRANSPORT is not set'
}
$voiceHasRadar = $Variant -in @('voice-radar','voice-radar60','mainboard-v6-radar60','mainboard-v7-radar60')
$voiceHasRadar60 = $Variant -in @('voice-radar60','mainboard-v6-radar60','mainboard-v7-radar60')
$voiceHasPower = $Variant -like 'mainboard-*'
$voiceHasIndicator = $Variant -like 'mainboard-v7*'
$voiceLines += $(if ($voiceHasRadar) {
    'CONFIG_VOICE_RADAR_ENABLE=y'
} else { '# CONFIG_VOICE_RADAR_ENABLE is not set' })
$voiceLines += $(if ($voiceHasRadar60) { 'CONFIG_VOICE_RADAR_R60=y' }
    else { '# CONFIG_VOICE_RADAR_R60 is not set' })
$voiceLines += $(if ($voiceHasPower) { 'CONFIG_VOICE_POWER_MONITOR_ENABLE=y' }
    else { '# CONFIG_VOICE_POWER_MONITOR_ENABLE is not set' })
$voiceLines += $(if ($voiceHasIndicator) { 'CONFIG_VOICE_STATUS_INDICATOR_ENABLE=y' }
    else { '# CONFIG_VOICE_STATUS_INDICATOR_ENABLE is not set' })
if ($Provisioning -or $voiceIsWifi) {
    $voiceLines = @($voiceLines | Where-Object { $_ -notmatch '^(?:# )?CONFIG_BT_(ENABLED|NIMBLE_ENABLED|BLUEDROID_ENABLED|NIMBLE_MAX_CONNECTIONS|NIMBLE_MEM_ALLOC_MODE_(INTERNAL|EXTERNAL)|CTRL_BLE_MAX_ACT)(?:=| is not set)' })
    $voiceLines += @('CONFIG_BT_ENABLED=y','CONFIG_BT_NIMBLE_ENABLED=y','# CONFIG_BT_BLUEDROID_ENABLED is not set','CONFIG_BT_NIMBLE_MAX_CONNECTIONS=1','# CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL is not set','CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y','CONFIG_BT_CTRL_BLE_MAX_ACT=2')
}
[IO.File]::WriteAllLines($voiceConfig, $voiceLines, [Text.UTF8Encoding]::new($false))
& $voicePython $voiceIdf -C $voiceWorkspace -B $voiceBuild `
    -D "SDKCONFIG=$($voiceConfig.Replace('\','/'))" -D 'IDF_TARGET=esp32s3' reconfigure
if ($LASTEXITCODE -ne 0) { throw "固件配置失败：$Variant" }
& cmake --build $voiceBuild --parallel $Jobs
if ($LASTEXITCODE -ne 0) { throw "固件编译失败：$Variant" }
# Verify compile exclusion and linked symbols, rather than trusting the flag alone.
& $voicePython (Join-Path $PSScriptRoot 'verify-firmware-variant.py') `
    --root $voiceWorkspace --build $voiceBuild --variant $Variant --transport $VoiceTransport.ToLowerInvariant()
if ($LASTEXITCODE -ne 0) { throw "固件变体验证失败：$Variant" }
$voiceArtifact = $Variant
if ($voiceIsWifi) { $voiceArtifact += '-wifi' }
if ($Provisioning) { $voiceArtifact += '-platform' }
$voiceImage = Join-Path $voiceOutput ($voiceArtifact + '.bin')
Copy-Item -LiteralPath (Join-Path $voiceBuild 'doorbell_demo.bin') -Destination $voiceImage -Force
$voiceRecord = @{variant=$Variant; transport=$VoiceTransport.ToLowerInvariant(); radar=$voiceHasRadar; radar60=$voiceHasRadar60; power_monitor=$voiceHasPower; status_indicator=$voiceHasIndicator;
    size=(Get-Item -LiteralPath $voiceImage).Length;
    sha256=(Get-FileHash -LiteralPath $voiceImage -Algorithm SHA256).Hash.ToLower();
    built_at=(Get-Date -Format o); app_offset='0x10000';
    note='App image only. Verify device partitions and preserve NVS/OTA selection before flashing.'}
$voiceRecord | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $voiceOutput ($voiceArtifact + '.json')) -Encoding UTF8
Write-Output "已生成：$voiceImage"
