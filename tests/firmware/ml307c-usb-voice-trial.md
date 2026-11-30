# ML307C-DL USB 语音对讲测试版

这版面向当前 ESP32-S3 开发板。MQTT 沿用 UART AT；WebRTC 的 UDP 数据通过 ML307C-DL USB RNDIS。语音只保留最新包，UDP 发送遇到拥堵就丢弃，原 ICE／DTLS 握手处理保持。实际测试时 App 和网页照常使用。

USB D−、D+ 分别接 GPIO19、GPIO20，保持共地；UART 仍用 GPIO17/18。当前音频板实际使用 GPIO15/16/7 连接 MAX98357，GPIO14/13/12 连接麦克风。原代码有一条写错的功放 GPIO 日志，测试版已纠正打印，未改变音频接线。

启动日志：

- `USB local DHCP address` 表示 ESP32 与模组之间的本地网络可用；未插卡也可能出现。
- `USB media ready (RNDIS IP and modem dial up)` 表示 USB 已取到 IP 且模组确认 IPv4 拨号，下一步用 App 或网页验证通话。
- `VOICE_USB_UDP` 在媒体套接字打开、关闭时记录路径和收发包数，可和 WebRTC 接通日志一起核对。

测试时先拨一通短电话确认双向声音，再连续对讲几分钟，比较前后语音延迟是否增长。用同一张 SIM 卡、同一供电及同一个通话端和 AT 版对照。

2026-11-29 实机刷入并校验通过。启动时两个 I2S 接口初始化成功，RNDIS 获得本地地址 `192.168.0.100`，观察窗口内未掉线，COM13 串口日志已恢复。4G 注册和 MQTT 未连上，此次尚无外网通话证据。刷机结果和启动日志分别在 `build/ml307c-usb-voice/install.json` 和 `build/ml307c-usb-voice/install-boot.log`。

2026-11-30 插卡后，模组注册成功；USB 短暂重复枚举后获得本地 IP。重启 ESP32 后，原测试固件确认 IPv4 拨号和 USB 媒体就绪，UART AT MQTT 登录成功。实物与安卓模拟器通过外网测试四轮：App 呼叫设备首轮通过 ICE 探测但未完成 DTLS；后两轮各通过 20 秒双向音频观察。设备呼叫 App 通过 25 秒双向音频观察。三轮接通均有 USB 发送和接收统计，未看到 USB 断开或 AFE 缓冲区满。结果分别存于 `build/ml307c-usb-voice/{app-to-device,device-to-app,app-to-device-2,app-to-device-3}/results.json`。短测确认两种方向可以接通；首次建连失败原因未确定，音质、端到端延迟和长时间稳定性未验收。

同日追加实测（同一固件、同一 SIM）：

- 安卓短测 8/8 通过，两个呼叫方向各 4 轮，每轮接通后观察 20 秒。3 轮设备呼叫 App 时出现短暂 DTLS 握手报错，随后恢复并通过；没有通话中断或 USB 掉线。
- 安卓长测保持同一通电话 600 秒。板端采到 302 组双向音频统计，期间未见 USB 掉线、板端或模组重启、AFE 缓冲区满。用 ESP32 的接收音频时间戳与本机单调时钟对比，末 60 秒相对首 60 秒的中位变化为 +33 ms。该数值反映 App 到 ESP32 接收端的相对变化，包含设备间时钟差；不代表麦克风到喇叭的绝对延迟，也不能排除更长通话中的积压。
- Edge 两次带测量探针的尝试以及一次无探针的普通页面对照均未接通。普通页面已通过 ICE 和 TURN 通道确认，随后卡在 DTLS，未进入通话。Edge 无长测延迟结论。

本批结果位于 `build/ml307c-usb-voice/batch-20261130-0833/`，长测统计为 `android-long/drift-summary.json`。测试后已挂断，设备继续运行 USB 测试固件。

固件镜像位于 `build/ml307c-usb-voice/voice-usb-rndis.bin`，原板应用备份位于 `build/voice-at-baseline-diag.bin`。只替换当前 `0x10000` 应用，保留分区表、NVS、OTA 数据和语音模型分区。当前 COM13 可用 `build/run-ml307c-usb-voice-board.ps1 -Action restore` 还原；脚本先验证芯片和分区，再校验写入结果。

复现：从仓库根目录在 ESP-IDF 5.4.3 的 PowerShell 环境下执行：

```powershell
$idfPython = Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts/python.exe'
& $idfPython examples/ml307_usb_net_demo/prepare_ml307c_voice.py
$usbBuild = (Resolve-Path build/ml307c-usb-voice-rebuild).Path
& $idfPython (Join-Path $env:IDF_PATH 'tools/idf.py') `
    -C build/ml307c-usb-voice-rebuild-src -B $usbBuild `
    -D "SDKCONFIG=$usbBuild/sdkconfig" -D IDF_TARGET=esp32s3 reconfigure
cmake --build $usbBuild --parallel 4
```

脚本从固定的 Git 提交提取固件，应用仓库里的 16 MB 开发板配置和分区表，并在隔离目录给固定版本的乐鑫驱动应用[本地链路补丁](ml307c-rndis-no-sim.md)。第一次构建需要访问 GitHub 和 ESP-IDF 组件注册表；浅克隆若缺少固定的语音对讲基线，应先补齐 Git 历史。构建只生成镜像，不刷机。上述实测日志、设备备份、刷机脚本和测试镜像是本机 `build/` 里的记录，不属于 Git 交付物。
