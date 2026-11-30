# ML307C-DL 与 ESP32-S3：无卡 USB RNDIS 实测

2026-11-29，实物使用 GPIO19（D−）、GPIO20（D+）和共地，独立串口用于刷机和观察。ML307C-DL 枚举为 `2ECC:3012`，UART 查到 USB 模式为 `0`（RNDIS）。商家《ML307C_拨号上网用户手册》9–11、20、27 页说明了 RNDIS／ECM 模式和独立的 AT 拨号步骤；乐鑫的 [RNDIS 驱动](https://github.com/espressif/esp-iot-solution/tree/f721a40c032f6168844fe3bd321bc182e2593348/components/usb/iot_usbh_rndis)基线为 `f721a40`（0.5.3）。

| 无卡实物测试 | 结果 |
| --- | --- |
| 原驱动，只启用 USB，不启用拨号或 IP 栈 | 5 次初始化成功，5 次随即断开。每次均在异步控制读取附近出现异常 |
| 诊断对照，禁止处理全部异步应答 | 60 秒无掉线，收到 1 个以太网帧 |
| 候选改动，仅在同步初始化结束后清理已消费的启动通知 | 90 秒无掉线；驱动完成 8 次本地 ARP 帧发送；另收到 2 个以太网帧，未将其计为 ARP 请求的应答 |
| 同一候选驱动，接入 ESP32 IP 栈 | 95 秒采集窗口内一次连接、零掉线；DHCP 获得 `192.168.0.100/24`，网关 `192.168.0.1`；无 SIM，未拨号。记录在 `build/ml307c-rndis-stack-hardware.log` |

候选只在初始化后留出 25 ms，让延迟到达的启动通知入队，然后清理这次初始化的积压；稳态保留异步通知。它能绕过实物上复现的秒掉故障，仍需插卡验证拨号、掉线重连及长时间通话。试验没有改模组的 USB 工作模式，也没有调整语音对讲协议或丢旧包策略。

补丁：[ml307c-rndis-startup-notices.patch](./ml307c-rndis-startup-notices.patch)。可在乐鑫仓库根目录使用 `git apply --check --directory=components/usb/iot_usbh_rndis <补丁的绝对路径>` 校验。完整日志留在项目 `build/`：`rndis-offline-probe-hardware.log`、`rndis-no-async-hardware.log`、`rndis-stale-notice-hardware.log`；三种配置各有同名 JSON 报告。帧测试镜像位于 `build/rndis-stale-notice/voice_ml307_usb_net_demo.bin`。

带 IP 栈的联网探针来自 `examples/ml307_usb_net_demo`，在 `build/ml307c-rndis-stack-src` 中使用独立的补丁版驱动；官方工作树保留原样。镜像是 `build/ml307c-rndis-stack/voice_ml307_usb_net_demo.bin`，默认 RNDIS、空 APN、不改变模组模式；SIM 未就绪时只观察 USB，不拨号或探测外网。此镜像仅作联网测试，不含语音；刷写和恢复均只操作实物的当前应用分区。

无卡获得的是模组和 ESP32 之间的本地 IP。插卡后保持 RNDIS 模式，通过 UART 执行拨号，确认运营商数据连接，再测外网 UDP 和双向语音。若要比较时延，使用同一张卡、同一供电和服务端，与 UART AT 基线对照，记录连续通话中延迟是否增长。
