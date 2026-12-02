# 语音对讲 Wi-Fi 固件

在 ESP-IDF 5.4.3 PowerShell 中运行：

```powershell
./tools/build-firmware.ps1 -VoiceTransport WiFi
./tools/build-firmware.ps1 -VoiceTransport WiFi -Variant voice-radar60
./tools/build-voice-help-preview.ps1 -VoiceTransport WiFi -SeedConfig build/firmware-wifi/sdkconfig
```

第一个命令生成 `outputs/firmware/voice-wifi.bin`，第二个生成带 60 GHz 雷达的版本。它们使用 ESP32-S3、8 MB Flash 和现有 PSRAM 配置。固件保持同一个设备编号、App/网页呼叫、MQTT 信令和 WebRTC 音频处理；Wi-Fi 版不启动 ML307，不要求 SIM 卡。原来的 `AT` 和 `USB` 仍然可以单独打包。要同时带原有的蓝牙服务器地址配置，用 `-Provisioning` 并写入该设备的管理配置。

最后一个命令用于 16 MB Flash 开发板，保留已有的本地语音呼救预览和 60 GHz 雷达配置。该版本需要对应的模型分区。

1. 未配过 Wi-Fi 的设备首次开机自动进入配网。已经配过的开发板，待机长按 BOOT 约 6 秒重新进入；串口也可输入 `wifi setup`。配网窗口默认开放 5 分钟。
2. 从 [语音对讲下载页](https://voice.2811.top/demo.html) 安装安卓 App，点「我的 → 设备配网 → 搜索附近设备」。点击与设备号末六位一致的设备图标。全程无需在系统蓝牙配对。允许 App 使用附近设备权限；安卓旧版系统扫描时还可能需要定位权限。
3. App 优先填入手机当前连接的 Wi-Fi 名称。安卓未允许读取时，可点「读取手机当前 Wi-Fi」授权，也可手动输入。请使用 **2.4 GHz** 网络，开放网络可不填密码。勾选「记住密码（仅本机）」后，App 会加密保存最近一次选择记住的密码，仅在名称匹配时回填，可随时忘记。点击「连接 Wi-Fi」，App 通过加密蓝牙会话提交，设备直接试连，不用再按 BOOT。这个流程需要支持直接配网的 Wi-Fi 固件；旧固件仍可用热点配网。
4. 设备取得地址后才保存 Wi-Fi 信息，输错密码可重试，原网络配置会保留。成功后配置蓝牙和热点自动关闭。等 App 显示设备在线，再用 App 或测试网页呼叫同一个设备号。

如果手机无法扫描 BLE，可在 App 点「改用设备热点配网」，连接 `VI-Setup-xxxxxx` 后回到 App 填写路由器信息，也可用浏览器打开 `http://192.168.4.1/`。开发板的备用热点密码可在 TTL 串口的 `VOICE_WIFI` 日志里查看。

路由器断线后设备会逐步延长重试间隔。应用镜像仅写入匹配的应用分区；Wi-Fi 版 OTA 只接受 `wifi-` 版本的镜像。管理端推 OTA 时按设备所用版本分别选择镜像。
