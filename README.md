# ESP32 4G 语音对讲

当前主板按A18外壳继续[两层语音对讲主板设计](hardware/voice_mainboard_v8_a18/README.md)，保留RGB指示灯、呼叫键、可选生命体征接口、4针TTL和USB预留。最新两层审查版见[主板预览](hardware/voice_mainboard_v8_a18/power_relayout_candidate/exports/preview.html)与[设计完成度及待验证项](hardware/voice_mainboard_v8_a18/设计完成度与交付.md)。尚未生产放行，未连接、DRC和电源线宽以同版PCB的原生报告为准；V7及下文V6/V5费用保留为历史方案。四层工程保留作对照。

本项目是基于 ESP32-S3 + ML307 4G 的双向实时语音对讲系统。ESP32 使用 MQTT，安卓 App 和浏览器使用 WebSocket/WSS，`audio_server` Spring Boot 服务在两者之间转发 WebRTC 信令。双方通过 WebRTC/UDP/TURN 进行 Opus 16kHz 单声道语音对讲，信令服务不承载音频编解码。

独立安卓 App 支持呼叫、接听、拒接、挂断和麦克风控制，在线下载与现场操作见 [安卓演示说明.md](安卓演示说明.md)。演示入口：[https://voice.2811.top/demo.html](https://voice.2811.top/demo.html)。

0.9 版可在「设置 → 来电权限」开启后台弹窗。在其他 App 内也能看到来电页，通知与锁屏仍可直接接听。

0.8 版在首页和锁屏来电页显示动态听筒；呼出预警按日期呈现，可查看今天或近 7 天的记录。

0.7 版支持演示设备多手机接听：各手机安装并打开 App 即可同时收到来电。先接听的手机通话，其余手机停铃并显示接听者名称。设置中可把自动生成的本机名称改成“前台”或“调度室”。[呼出预警与并发呼叫说明](呼出预警与多路呼叫验证.md)

0.5版加入随无人、静止、活动变化的感知动效，以及按日期查看的状态时间线。历史由独立语音服务器保存30天，记录规则见[感知时间线与历史记录.md](感知时间线与历史记录.md)。同时移除App可恢复音频中断的8秒自动挂断，测试范围见[安卓音频恢复验证.md](安卓音频恢复验证.md)。

新增 [语音对讲 V6 集成 UPS 主板](hardware/voice_mainboard_v6/README.md)：真实充电、保护、升压与电源切换电路替换 V5 的接口预留，加入 ESP32 供电来源、电池电压和估算电量检测。新主板固件选项默认关闭，待机独立上报电源状态，App 已加入显示；[最新原生 PCB 预览与检查](hardware/voice_mainboard_v6/exports/review.html)如实列出剩余工作，尚未生产放行。以下 V5 价格与检查保留为历史方案，不能用于新 V6 下单。

当前降本设计见 [语音对讲V5主板](hardware/voice_mainboard_v5/README.md)：按用户确认的UPS输出稳压5V设计后级，ESP32-S3-WROOM-1-N8R8＋ML307C-DL直接贴板，100×75mm双层、单面SMT，圆口接5V/2A适配器。5V直接供I2S功放及可选雷达，分别降压给ESP32与4G模组，保留电量采样、BOOT接听及TTL四针。UPS内部芯片尚未确定，板上预留区域和六个焊线孔是电气接口，不能作为真实UPS芯片封装投产。本版材料＋UPS5元额度约44.09元，含PCB/加工/测试预算约52.59元/台；低价SIM座精确焊盘与器件验收完成后条件预算约50.69元/台。详见[当前逐项BOM和费用](hardware/voice_mainboard_v5/cost/费用说明.md)，均为1000台预算，非嘉立创工厂整单报价，不含电池和外设。[最新检查记录](hardware/voice_mainboard_v5/exports/validation.json)与实物验收边界随工程保存；尚未生产放行。此前[V4完整分立电源方案](hardware/voice_mainboard_v4/README.md)保留供对照。

此前的 [首批5台分阶段实施方案](首批5台分阶段实施方案.md)采用完整开发板和现有模块，先做直供电装盒演示，基础物料预算约565元。历史直供电预算不包含本轮集成主板设计。

硬约束仍是**基础语音款所有零件量产成本≤80元**。此前评估的[7元UPS模块及主板集成成本](7元UPS模块集成成本与80元整机目标.md)及100台4～6元电源目标不代表当前V3板的实际价格。V3选择了具体电源芯片并形成BOM，当前架构未达到80元目标；电量继续采用ESP32 ADC粗估，整机量产预算应包含电池、外壳、适配器等全部物料。

本轮[UPS板公开零件价格](7元UPS板公开零件价格核查.md)已列SL1045及同类电感/MOS/阻容的实际阶梯价。照片无法确认两颗主IC和完整BOM，因此尚无原板全物料公开成本合计；同类参考价格不直接作为原板替换采购料号。

完整产品需求、结构/PCB协同设计、软件运维和生产交付见 [从样机到小批销售和量产的完整路线](语音对讲产品从样机到量产路线.md)。开发板演示不能替代后续新PCB和批次工艺验证。

设备呼入使用双短电话铃，呼出使用回铃音；MQTT 联网后播放中文“联网成功”。音频素材与重新生成方法见 [提示音说明](main/call-tones.md)。

长期外接电源、偶尔断电由小电池接管的电源模块选型与接线见 [长期插电与备用电源](长期插电与备用电源.md)，包含 5V I2S 功放负载。

此前的四层模块版见 [语音对讲V3：ML307R-DL贴板与板载UPS](hardware/voice_mainboard_v3/README.md)。其[5/100/1000片费用](hardware/voice_mainboard_v3/cost/费用说明.md)及[可修改Excel](outputs/voice-v3-20261122/语音对讲V3主板费用.xlsx)保留为历史资料；1000片总成预算约125元/台包括外接开发板/模块，不是当前V5主板报价。V2/V3/V4及更早方案保留可追溯记录，后续降本以V5原生工程、实际BOM和新的1000台费用范围为依据。

本批现有手工样机的[40轮实机测试](tests/at_recovery_batch_20261121.md)已完成：33轮各自满半小时、7轮失败，电脑监督器中断1轮排除并补测；另在挂断阶段捕获ESP异常。官方协议、主动丢旧包策略及本批镜像未因PCB设计更改，旧样机结果不代表新板验收。

此前已画出 [可编辑原理图与PCB元件摆放草图](hardware/voice_carrier_v1/README.md)，保留可选生命体征雷达接口；PCB尚未布线，外壳及模块实物尺寸待核对。[带定制底板和备用电池的5台与100台预算](首版5台与100台成本.md)分别约1000元、1.39万元，属于后续候选配置，尚未取得完整供应商报价，不是当前直供电5台的采购预算。

后续评估定制备用电源底板时可参考 [此前采购与贴片清单、电路图和询价说明](outputs/first5-supplier/首批5台采购与商家询价.md)：底板每块42个SMT元件、13个插件，现有模块另外组装。当前5台直供电阶段不用这份底板BOM下单，后续设计与验证完成后再发布生产文件。

以现有约60元语音硬件为基准，备用小电池、电源管理、外壳和定制主板的增量预算，以及可选生命体征检测清单，参阅 [硬件清单与成本预算.md](硬件清单与成本预算.md)。

先用现有开发板制作带外壳和面板按钮的演示样机，选型、采购搜索入口及GPIO接线参阅 [演示样机外壳与按钮.md](演示样机外壳与按钮.md)。

## 协议约束

**ESP32 现有协议和官方 WebRTC/peer 组件保持不变。兼容转换在 Java 服务端完成。**

| 消息 | ESP32 上行字段 | ESP32 下行字段 | 浏览器常用字段 |
| --- | --- | --- | --- |
| `offer` / `answer` | `data` | `data` | `sdp` |
| `candidate` | `data` | `candidate` | `candidate` |
| `version_report` | `version` 为字符串 | — | 服务端转为整数 |
| `ota` | — | `url`、数字 `version`、可选 `md5` | 服务端配置 |

Java `SignalingMessage.normalizeMediaFields()` 补齐两种媒体字段，不改变设备使用的字段。因此默认 `index.html` 和 `index2.html` 均可使用。

## 当前通话行为

- 本地挂断只关闭媒体连接，保留 MQTT 信令实例，允许下一次呼叫。
- 只有主叫且已经成功接通过一次，异常断开后才自动重拨。等待 1500ms，最多重试三次；重拨连接失败或超时会继续剩余尝试。
- 等待重拨时状态为 `RECONNECTING`，可以主动挂断取消。对端明确 `bye` / `reject` / `timeout` 结束通话，不触发重拨。
- 呼出及接听后的连接超时使用 NVS 配置 `call_timeout`，默认 120 秒；0 或超过 3600 秒的旧配置回退为 120 秒。收到 answer 后仍等待实际 WebRTC connected，避免卡在连接中。
- 固定 `call_control` 任务串行处理命令、框架事件和截止时间。框架回调只入队，不在 peer 自身线程中等待关闭 peer。
- 固定 `mqtt_messages` 任务按接收顺序处理下行消息，避免每条消息创建临时任务。队列容量分别为 24 和 16；队列满时记录错误。
- 设备接听过来电后再次呼出，先更新缓存 ICE 的主叫角色，再启动媒体连接，避免交替呼叫时沿用上一通的被叫角色。

## OTA

仅在空闲状态启动升级，升级期间禁止新呼叫。URL 与 MD5 在创建下载任务前检查。MD5 缺失或为空时保持现有升级行为；提供 32 位十六进制 MD5 时，在接收数据期间计算，下载完成后比对。校验失败不会切换启动分区，并释放 OTA 写入句柄。

## 构建与测试

在已启用的 ESP-IDF PowerShell 中，用 `./tools/build-firmware.ps1 -VoiceTransport WiFi` 打包 Wi-Fi 版。默认仍是 AT，也可显式传 `-VoiceTransport AT`；ML307C-DL 开发板可用 `-VoiceTransport USB`。Wi-Fi 版沿用现有 App、网页、MQTT 信令和 WebRTC 音频，在没有 4G 模组或 SIM 卡的情况下工作。可叠加 `-Variant voice-radar60` 等硬件变体。详见 [Wi-Fi 固件与配网](docs/语音对讲Wi-Fi配网.md)。

雷达检测为编译时可选，默认关闭。运行`./tools/build-firmware.ps1 -Variant voice`生成基础语音版，`-Variant voice-radar`生成24G感应版，`-Variant voice-radar60`生成60GHz呼吸/心率版；关闭时不编译雷达模块和入口。App 0.4支持后台及锁屏接听、感知数据及实际数值趋势，通话期间暂停网络上传、继续本地雷达接收。接线、配置开关和验证说明见[可选雷达固件.md](可选雷达固件.md)。

恢复以前的整套联调环境，参阅 [测试环境恢复.md](测试环境恢复.md)。在项目根目录运行 `./audio_server/start-test.ps1` 可启动本机 Java 服务。

R24D 人体感应雷达的独立读取 demo 见 [examples/radar_uart_demo/README.md](examples/radar_uart_demo/README.md)，实测记录见 [TEST_RESULTS.md](examples/radar_uart_demo/TEST_RESULTS.md)。使用 UART2、TX=GPIO8、RX=GPIO5，不改动主程序的通话协议。

换到开发板丝印TX/RX后的独立诊断程序见 [examples/radar_pin_demo/README.md](examples/radar_pin_demo/README.md)。当前`rx44-1`版使用原生USB控制台，UART2默认GPIO44/115200只接收，运行时可切换GPIO43/44/5与波特率；接GPIO44需隔离板载CH343发送端，GPIO43替代测试需在程序启动并切换配置后才接入。

雷达改回GPIO5/8并使用CH343 UART口（本机COM13）的独立测试版见 [examples/radar_gpio5_demo/README.md](examples/radar_gpio5_demo/README.md)。当前`rx5-uart-2`默认GPIO5/115200接收，支持GPIO6/8切换，保存最近512字节；GPIO8不作为发送输出，重启恢复GPIO5。两个demo的控制台接口不同，采集脚本会检查设备及运行程序。

GPIO6持续采集与实时监测页面见 [examples/radar_monitor/README.md](examples/radar_monitor/README.md)，本机地址为 [http://127.0.0.1:18888](http://127.0.0.1:18888)。已验证GPIO6/115200的有效初始化及多次有人/无人上报，页面区分历史数据、新报文及设备串口连接状态。

新接入的 R60ABD1 60GHz 呼吸睡眠雷达演示见 [examples/radar_r60abd1_demo/README.md](examples/radar_r60abd1_demo/README.md)，本机页面为 [http://127.0.0.1:18890](http://127.0.0.1:18890)。沿用 GPIO6 接收，电脑端解析呼吸、心率、体动和距离，无需替换语音固件。

固件使用 ESP-IDF 5.4.3，当前目标为 ESP32-S3、8MB Flash、PSRAM。进入已激活的 ESP-IDF 环境后运行：

```sh
idf.py build
```

服务端需要 Java 8 和 Maven：

```sh
cd audio_server
mvn test package
```

主机测试编译完整的应用源文件，仅替换平台 include 和硬件 API。OTA 测试使用 ESP-IDF 中真实的 Mbed TLS MD5 实现，模拟下载分片与分区写入：

```sh
python -m pip install --target build/host-tools ziglang
python tests/run_host_tests.py --idf /path/to/esp-idf
```

也可通过 `--compiler` 指定 clang、gcc 或 zig。脚本可从现有 `build/project_description.json` 自动读取 ESP-IDF 路径。

当前自动化覆盖 11 个通话场景（含呼入、呼出、联网提示音和 BOOT 接听保护）、8 个 OTA 场景、4 个 UDP 最新包场景、UART FIFO 回调死锁回归、雷达解析及上传保护、14 个 Java 协议/观测/路由用例，以及9个Android状态检查。UDP 测试使用实际双线程，验证主动丢旧包、读取快照完整性及 10 万次并发覆盖；改动和验证边界见 [tests/udp_receive_notes.md](tests/udp_receive_notes.md)。主机测试不验证 ML307 实际网络、音质或设备重启，需要硬件联调确认这些行为。

2026-11-20 [连续通话验收与复测](tests/real_call_validation_20261120.md)：19:06 的独立 30 分钟通话通过，901 次双向统计、零 AFE 满告警、零 AT 超时、零模组启动通知；19:52 使用同一固件再次测试，约 14 分 43 秒后 AT 超时、ML307 重新初始化，随后出现 AFE 满告警，复测失败。呼叫端为原生 App（Android 10 模拟器），对端为实物 ESP32-S3 / ML307R-DL，沿用现有手机充电器供电，雷达电源未接入。当前故障仍未排除，根因尚未确定，声音延迟未测量。

2026-11-21 [更换手机充电器及接线排查的复测](tests/real_call_validation_20261121.md)：08:50 的独立半小时通过；随后八轮已接通测试完成，四轮各自1800秒通过、四轮中断，另四次早期准备失败单列。第8轮在12:22出现发送应答超时及AFE，未捕获模组启动通知；之后新增五次呼叫都未接通，追加五轮有效通话尚待网络恢复后补足。静态检查未发现业务调用ML307重启或开启UDP透传，普通模式中的临时数据输入异常恢复仍需排查，见 [命令模式检查](tests/ml307_command_mode_review_20261121.md)。根因尚未确定，指示灯闪烁和网络已注册不证明AT/UDP通路健康；本轮未改动或重刷固件。

## 阅读入口

- `main/main.cpp`：设备初始化。
- `main/webrtc_mqtt.c`：通话控制与重拨。
- `main/mqtt_signaling.cpp`：保持现有设备协议的 MQTT 实现。
- `main/otaupgrade.cpp`：HTTP OTA、校验与资源清理。
- `audio_server/src/main/java`：WebSocket 与 MQTT 信令桥接。
- `MAIN系统功能梳理.md`、`MQTT信令简要说明.md`、`audio_server/AI_PROJECT_GUIDE.md`：详细模块说明。
