param(
    [string]$SeedConfig = 'sdkconfig',
    [ValidateSet('AT','WiFi')][string]$VoiceTransport = 'AT'
)

$ErrorActionPreference = 'Stop'
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
if (-not $env:IDF_PATH) { throw '请先载入 ESP-IDF 环境。' }
$python = (Get-Command python -ErrorAction Stop).Source
$idf = Join-Path $env:IDF_PATH 'tools/idf.py'
$isWifi = $VoiceTransport -eq 'WiFi'
$preview = Join-Path $repo $(if ($isWifi) { 'build/voice-help-16mb-wifi-preview' } else { 'build/voice-help-16mb-preview' })
$profile = Join-Path $preview 'profile'
$config = (Join-Path $profile 'sdkconfig').Replace('\','/')
$layout = (Join-Path $profile 'partitions-preview.csv').Replace('\','/')
New-Item -ItemType Directory -Path $profile -Force | Out-Null
$seed = Join-Path $repo $SeedConfig
if ([IO.Path]::IsPathRooted($SeedConfig)) { $seed = $SeedConfig }
$text = @(Get-Content -LiteralPath $seed -Encoding UTF8)
if ($text -notcontains 'CONFIG_IDF_TARGET="esp32s3"' -or $text -notcontains 'CONFIG_SPIRAM=y') {
    throw '试验版要求 ESP32-S3 和已启用的 PSRAM。'
}
$unset = '^(?:# )?CONFIG_(?:ESPTOOLPY_FLASHSIZE(?:_\w+)?|PARTITION_TABLE_(?:CUSTOM_)?FILENAME|SR_MN_(?:CN|EN)_\w+|SR_WN_\w+|SR_VADN_\w+|SR_NSN_\w+|VOICE_HELP_KEYWORD_PREVIEW|VOICE_WIFI_TRANSPORT)(?:=| is not set)'
$text = @($text | Where-Object { $_ -notmatch $unset })
$text += 'CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y', 'CONFIG_ESPTOOLPY_FLASHSIZE="16MB"',
    ('CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="' + $layout + '"'),
    ('CONFIG_PARTITION_TABLE_FILENAME="' + $layout + '"'),
    'CONFIG_SR_MN_CN_MULTINET7_QUANT=y', 'CONFIG_SR_MN_EN_NONE=y',
    'CONFIG_SR_VADN_WEBRTC=y', 'CONFIG_SR_NSN_WEBRTC=y', 'CONFIG_VOICE_HELP_KEYWORD_PREVIEW=y'
if ($isWifi) {
    $text = @($text | Where-Object { $_ -notmatch '^(?:# )?CONFIG_(?:APP_PROJECT_VER(?:_FROM_(?:CONFIG|BUILD))?|ESP_WIFI_STATIC_(?:RX|TX)_BUFFER_NUM|LWIP_IP4_REASSEMBLY|ESP_SYSTEM_PANIC_\w+|BT_(?:ENABLED|NIMBLE_ENABLED|BLUEDROID_ENABLED|NIMBLE_MAX_CONNECTIONS|NIMBLE_MEM_ALLOC_MODE_(?:INTERNAL|EXTERNAL)|CTRL_BLE_MAX_ACT))(?:=| is not set)' })
    $revision = (& git -C $repo rev-parse --short HEAD).Trim()
    if ($LASTEXITCODE -ne 0) { throw '无法确定 Wi-Fi 固件版本。' }
    # Keep complete browser DTLS handshakes when the TURN envelope crosses the IPv4 MTU.
    $text += 'CONFIG_VOICE_WIFI_TRANSPORT=y', 'CONFIG_LWIP_IP4_REASSEMBLY=y', 'CONFIG_APP_PROJECT_VER_FROM_CONFIG=y',
        'CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT=y', ('CONFIG_APP_PROJECT_VER="wifi-sos-native-' + $revision + '"'),
        'CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=10','CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM=8',
        'CONFIG_BT_ENABLED=y','CONFIG_BT_NIMBLE_ENABLED=y','# CONFIG_BT_BLUEDROID_ENABLED is not set',
        'CONFIG_BT_NIMBLE_MAX_CONNECTIONS=1','# CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL is not set',
        'CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y','CONFIG_BT_CTRL_BLE_MAX_ACT=2'
}
$utf8 = [Text.UTF8Encoding]::new($false)
[IO.File]::WriteAllLines($config, $text, $utf8)
$baseLayout = Get-Content -LiteralPath (Join-Path $repo 'partitions.csv') -Raw
if ($baseLayout -match '(?m)^(model|sos_model)\s*,') { throw '基础布局已有模型分区，请重新核对试验分区。' }
[IO.File]::WriteAllText($layout, ($baseLayout.TrimEnd() + "`nsos_model, data, spiffs, 0x712000, 0x300000,`n"), $utf8)
& $python $idf -C $repo -B $preview -D "SDKCONFIG=$config" build
if ($LASTEXITCODE -ne 0) { throw '语音求助试验版构建失败。' }
$flash = Get-Content -LiteralPath (Join-Path $preview 'flasher_args.json') -Raw | ConvertFrom-Json
if ($flash.flash_settings.flash_size -ne '16MB' -or
    -not ($flash.flash_files.PSObject.Properties | Where-Object { $_.Name -eq '0x712000' -and $_.Value -match 'srmodels\.bin$' })) {
    throw '构建未包含 16 MB Flash 或没有在预期地址找到模型。'
}
$model = [IO.File]::ReadAllBytes((Join-Path $preview 'srmodels/srmodels.bin'))
if ($model.Length -gt 0x300000 -or $model.Length -lt 120 -or
    [BitConverter]::ToUInt32($model, 0) -ne 2) {
    throw '模型包格式与试验固件不匹配。'
}
$nextHeader = 40 + 40 * [BitConverter]::ToUInt32($model, 36)
if ($nextHeader + 36 -gt $model.Length) { throw '模型包条目越界。' }
$names = @([Text.Encoding]::ASCII.GetString($model, 4, 32).TrimEnd([char]0),
    [Text.Encoding]::ASCII.GetString($model, $nextHeader, 32).TrimEnd([char]0))
if ($names -notcontains 'fst' -or $names -notcontains 'mn7_cn') {
    throw '模型包格式与试验固件不匹配。'
}
Write-Output "语音求助试验版已构建：$preview（仅供已确认的 16 MB 测试设备）"
