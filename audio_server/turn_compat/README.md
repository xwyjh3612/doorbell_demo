# 语音对讲网页 TURN 兼容中继

浏览器可将初始 DTLS ClientHello 分成多个握手片段。当前 ESP32 运行库要求这条消息在一个记录中到达，因此会在 ICE 已联通后报 `-0x7080`。本服务在网页专用 TURN 入口合并同一条 ClientHello 的片段，不改握手正文、设备信令或语音数据。TURN 鉴权及权限检查仍由现有 TURN 服务执行；上游确认释放分配后，中继立即释放对应会话。App 和设备仍使用原 TURN 服务。

在此目录运行 `go test ./...` 和 `go build -trimpath -o voice-web-turn-compat .`。将二进制安装到 `/usr/local/libexec/voice-web-turn-compat`，再安装同目录的 systemd 单元。部署机需要允许入站 UDP 3478，并能访问单元中指定的上游 TURN 服务。该端口只供网页浏览器分配 TURN 中继，未修改原服务。按网页源码中的 `browserIceServers` 映射使用；其他站点默认保留信令返回的地址。回退时先恢复原网页，再停止此单元。

公网网页使用此入口时，只在语音信令中发布公网 IPv4 中继候选。呼出或接听如果只收到非公网候选，网页会在发送呼叫或接听应答前重新申请一次；接听时保留当前来电和收到的远端候选。此入口透传上游 TURN 分配应答；如果网页仍提示只收到非公网地址，应核对上游 TURN 的 `relay-ip` 和 `external-ip` 映射，确保每个公布的中继端口都能从公网访问。
