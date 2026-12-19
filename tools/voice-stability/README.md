# 语音对讲多日稳定性测试

监督程序在 Windows 本机运行。打开 `http://127.0.0.1:18891/#stability` 查看轮测进度，也可在同一页切换到通话记录或串口日志。监督程序写入本地状态快照，由日志页读取。测试时设备扬声器应保持静音，Edge 每批在拨号前会向设备查询静音状态，并使用静音输入。测试自动确认双向媒体，不检查喇叭响度，也不把浏览器缓冲或中继往返时间当作端到端听感延迟。

Edge 每批包含 16 个短用例和一项 30 分钟长通话；长通话按批交替测试两个拨打方向。短测覆盖三端抢接、同一设备同时来电、已接通时插呼、拒接、取消和交叉呼叫后重拨。启用 App 后，App 和 Edge 轮流使用同一台 ESP32；App 首批使用短通话验证全流程，后续交替长测两个方向。长测观察 Edge 收音缓冲和 ESP32 收包时间相对设备时钟的变化。连续通过的批次累计到 10 小时后，停止拨测并继续观察设备，默认 3 小时后复测。如果复测失败，重新开始连续轮测。电脑休眠、串口持续中断、固件重启、版本变化或批次未通过都不能计入连续时间。监督程序每小时检查一次，在状态页记录通过与失败项数、设备状态、当前测试和累计通过时间。只有发现新异常时才通知指定的 Codex 会话，并附上报告路径。真实手机、4G 和端到端听感延迟需独立验收。

监督程序默认让 Edge 使用仓库内 `audio_server/src/main/resources/static/index2.html`，并按这份文件计算网页版本；页面仍连接线上信令服务并使用后端下发的 TURN。只有在线上页面已发布且需要直接验证线上入口时，才给监督程序加 `--web-source online`。

在仓库根目录启动，使用本机已安装的 Node 22、Edge、Python 3.10+、`build/radar-browser-tools/node_modules/playwright` 以及 `build/edge-silent-input.wav`。先确认 COM13 正由 18892 桥管理且没有另一批拨测占用设备；已有批次可以用 `--adopt <报告路径> --adopt-deadline <预计结束时间>` 等它正常结束。`CODEX_THREAD_ID` 会从当前环境继承，如需显式指定可用 `--thread`。报告、小时记录和排队尝试均保存在 `build/voice-stability/`。

```powershell
$image = (Get-Content build/voice-wifi-release/heap-trace/flash-reuse-fixed-audit.json -Raw | ConvertFrom-Json).image_sha256
python -u -B tools/voice-stability/watch.py --node F:/nodejs/nvm/v22.16.0/node.exe --firmware $image
```

给启动命令加 `--android-serial emulator-5560` 可启用 App 轮测。模拟器默认名为 `VoiceStability_API35`，可用 `--android-avd` 指定。先安装要测的 APK、配置测试设备和唯一客户端 ID，再在模拟器授予麦克风、通知和全屏来电权限。拨测复用 `tests/android/real-esp32-call-e2e.mjs`，结束后退出测试 App，避免接到下一批 Edge 的来电。

如果机器上的其他工具也在使用 ADB，可以给专用模拟器单独启动本机 ADB 服务。例如在 `15037` 端口启动服务并连接 `127.0.0.1:5561`，然后在 `build/voice-stability/android-adb.json` 写入 `{"serial":"emulator-5560","port":15037}`。下一批 App 测试会读取这份配置并校验实际连接的模拟器名称；批次开始和 UI 读取期间如果专用 ADB 服务重启，会重新连接该端点后再继续。

如果其他自动化会自动选中默认端口上的模拟器，可用 `-ports 15560,15561` 启动语音对讲的专用模拟器，让共享 ADB 不再自动发现它。用独立 ADB 服务连接 `127.0.0.1:15561`，并在同一份配置中加入 `"transportPort":15561`；`serial` 仍与监督程序的 `--android-serial` 一致。

每批 App 拨测开始前会核对模拟器名称。若独立 ADB 服务不再列出已配置的本机连接，或该连接显示离线，会尝试恢复连接并重新核对名称。模拟器仍不可用或名称不符时按测试环境异常记录。

需要每 25 分钟汇报一次时，在启动命令加 `--review-minutes 25 --report-every-review`。开机观察期没有新测试结果或异常时，只更新状态页。复测开始后恢复定时汇报，复测结果和新异常仍会发送。关闭 `--report-every-review` 后，只通知新异常。

监督程序直连本机串口桥，核对线上网页版本时也和 Edge 使用相同的直连路径。哈希变化和读取失败会分别提示；无法核对版本的批次不计入连续通过时间。

4G USB 压测使用独立目录，例如 `--state-dir build/voice-stability-usb-48h --transport usb --hours 48`。本地状态页用相同路径启动：`server.py --stability-dir build/voice-stability-usb-48h`。先从串口确认 RNDIS 已拿到 IP 且模组数据拨号成功；通话时以 `WebRTC media transport: USB RNDIS` 日志确认媒体路径。MQTT 信令仍走 AT。

半小时长测达到收包停滞或延迟失败阈值后，保留原失败判定，最多再观察 5 分钟。报告的 `recovery` 记录收包速率恢复、延迟先回到 1 秒以内及随后回到 250 毫秒以内的时间（从判定失败起算，连续两次采样达标），也记录再次超过 1 秒的次数。`finalDelay` 提供最后一次采样、报警后观察期的峰值、末尾 30 秒的中位数、90 分位数和最高值，以及结束前是否有至少 30 秒连续低于 1 秒的证据。Edge 用收音缓冲，设备用相对通话时钟的媒体时间差。`null` 表示观察内未确认；通话自行结束或维护停止时，观察会提前退出。App 完成恢复观察，或观察期间远端发送挂断且媒体已关闭时，确认设备和 App 都回到待机再继续本批剩余用例；原用例仍记失败。

App 通话期间读取本机串口桥超时会补读一次；补读能接上之前的日志才继续，报告在 `serialReadRetries` 留下记录。串口桥持续不可用或日志接不上时，报告保留已有样本并标为测试环境中断，该批不计入连续通过时间。此前已判定的媒体失败仍保留。

App 的双向通话采样在接通检查之后开始。脚本在同一个 30 秒窗口内等待主板接通日志和 App 主通话卡片开始计时；感知区域的“通话中”标签不作为接通依据。报告的 `appMediaSetupWaitMs` 记录等待耗时，便于区分接通慢和通话中的异常。

Edge 长测也记录浏览器报告的缓冲目标、最小缓冲和播放加减速计数（由浏览器提供时），用于区分包已到达但仍在等待播放，与浏览器主动提高缓冲目标。失败阈值仍按实际缓冲时间判断。

排查 4G 收音延迟时，可在监督程序的状态目录创建 `edge-udp-trace` 文件。下一批 Edge 拨测会在关闭浏览器后导出 `edge-turn-udp.json`，记录长通话期间 TURN UDP 3478 的到达和发送时间、套接字与报文长度，不保存音频。报告同时保留主板的音频帧、RNDIS 和 UDP 原始采样。用报告中的 `mediaStartedAtMs` 加采样的 `atMs` 对齐 Edge 的两份记录，比较 UDP 到达节奏与 RTP 收包、播放缓冲。它测的是 Edge 的 UDP 套接字，不能单独区分中继与 4G 链路。移除标记后后续批次停止采集。

需要定位中继前后哪一段开始延迟时，在同一通电话中对照原生 TURN 与网页兼容中继的出入口。长通话的 `current.samples` 和结束后的 `rounds[].samples` 在上述标记开启时提供 `rx` / `tx` 的 `ssrc` 和 `payloadType`，以及选中路径里的中继分配端口 `path.localRelay` / `path.remoteRelay`。分配端口用于确认是哪一次呼叫；实际抓包四元组需要在各中继主机上核对，尤其是 NAT 后的临时源端口。先比较同一方向，例如用 Edge `rx` 的 SSRC 对比发往 Edge 的音频。

在有授权的 Linux 中继上运行 `turn-rtp-timing.py capture`，以 `--leg 名称 源IPv4:端口 目的IPv4:端口` 指定该方向的入口和出口。以下四元组和 SSRC 仅示例：

```sh
python3 turn-rtp-timing.py capture --interface eth0 --seconds 2100 --ssrc 6 --pt 111 \
  --leg compat-in 192.0.2.10:3478 192.0.2.20:50000 \
  --leg compat-out 192.0.2.20:3478 192.0.2.30:61000 > compat.json
python3 turn-rtp-timing.py compare native.json compat.json \
  --path native-in native-out compat-in compat-out --alarm-utc 2026-12-09T11:38:16+08:00
```

Linux 端通过 `tcpdump` 按四元组、SSRC 和负载类型过滤，只采 58 字节的以太网至固定 RTP 包头，导出的 JSON 只有时间、序号和 RTP 时间戳。对照工具比较各点同一对连续包的到达间隔，时钟有固定偏差也能比较；按报警时间筛选时需核对采样主机和测试机时钟。若原生 TURN 入口已有收包空档，继续向主板 USB 和 4G 链路排查；首个新增空档在某个中继的入口与出口之间时，查该中继主机；中继出口正常而 Edge 套接字断流时，查出口到 Edge 的路径。当前只支持未分片的 IPv4 TURN ChannelData；采样丢包、包对不全或没复现均不能作为排除依据。

修复验收用 `python tools/voice-stability/verify_usb_regressions.py` 查看。只计当前固件哈希的记录：App 和 Edge 各方向的长通话分别连续通过三批，每通至少 30 分钟；App 呼出握手、三端呼入、设备呼出抢接和交叉后重拨分别连续通过十批。同批重复只计一次，复现失败后该场景从零开始。旧报告没有固件哈希的留作排查证据，不计入新版本验收。

交叉后重拨需要单独做受控回归时，在监督程序当前批次结束后设置 `VOICE_TEST_ONLY_CROSSED=1` 启动 `edge.mjs`。该模式只循环交叉后重拨，默认 10 次，不执行长通话或其他短用例；报告仍记录 `heldOfferFrames`、页面提示、设备取消交叉呼叫及重拨后的双向媒体证据。

通知入队失败可在 `build/voice-stability/queue.log` 查看原因。如果 Codex CLI 因本地 daemon 已运行而拒绝嵌入式连接，监督程序会用 `--remote unix://` 重试一次。超时或其他结果不明的失败不会自动重发，以免产生重复会话消息。

仅更新监督脚本时，可以在上一批正常结束后用 `--resume-between-batches` 重启监督程序。仅当近期快照显示设备在线、上一批通过且固件和网页版本一致时，才保留累计通过时间。

设备已经通过 10 小时目标并进入空闲观察后，若计划重启电脑，可用 `--resume-observation` 保留原复测时间和已通过的结果。重启期间没有采样，不计入监测时间；若已过复测时间，设备在线后立即复测。

自动刷机交接通过 `monitor-handoff.py --shell <PowerShell 可执行文件> --script <已验证的交接脚本> --manifest <固件清单>` 启动。交接脚本仍负责等待当前批次结束、确认设备空闲、刷机和恢复轮测。监测程序核对刷机校验记录与线上固件版本，并把结果记在 `build/voice-stability/maintenance-result.json`。失败会立即向同一 Codex 会话发送一条带日志路径的复查通知，成功只记结果，照常进行后台检查。

Edge 在用例之间检查每个拨测页是否仍有响应。失去响应时只重建该端的浏览器会话，异常写入报告；已经失败的用例不会重跑或改成通过。媒体停流和音频延迟仍按原有规则检查。

Edge 长通话收到维护停止信号后主动挂断，把中止原因和已采集的样本保存在报告的 `maintenanceStop` 中。中止的用例不计通过或失败；若此前已经判定媒体异常，仍保留失败记录。

需要上板验证固件修复时，先创建 `build/voice-stability/maintenance`，确认当前 Node 测试进程结束且设备空闲，然后刷机。拨测退出后，计划内的串口断开、网络或 USB 链路中断及普通启动日志不会触发故障告警，维护也不计入连续正常时间。拨测进程仍在运行时照常检查断线，崩溃和欠压也仍会记录。移除标记后，若串口仍未恢复，重新按 30 秒窗口告警。把实际刷入镜像的 SHA-256 写入 `build/voice-stability/firmware.sha256`，确认串口桥和设备上线后移除 `maintenance`。只改网页时走网页回归和发布即可。每次修复单独提交 Git。要停止监督程序，在同一目录创建 `stop`；当前批次退出后监督程序随之退出。删除 `stop` 后可重新启动，连续时间会从头计算。
