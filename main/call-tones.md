# 语音对讲呼叫提示音

以下提示音仅由语音对讲设备本地播放。中文语音使用 Windows 内置语音生成，等待音乐和接通音使用项目内合成素材。

| 用途 | 文件 | 声音与节奏 |
| --- | --- | --- |
| 呼入 | `ring.aac` | 循环播报「有对讲呼入，按 BOOT 键接听」 |
| 呼出 | `outgoing_intro.aac`、`outgoing.aac` | 先播一次「已呼出」，然后循环播放等待音乐 |
| 呼出接通 | `connected_tone.pcm` | 单次约 220 毫秒的双音，无语音 |
| 联网 | `join.aac` | 中文语音“联网成功”，播放一次 |

语音和等待音乐采用 16 kHz 单声道 AAC-LC/ADTS。接听、拒绝、挂断或超时均停止循环；如果收不到结束信令，播放也受本机通话超时配置限制。提示音使用独立解码器，通话音频开始播放前会接管同一个扬声器。接通音混入最先播放的通话 PCM 帧，不另开通话音频队列。总输出仍为 95/100，通话人声增益策略不变。

`DOOR_BELL_TONE_RING` 保留原枚举值，作为呼入提示音的历史别名；`DOOR_BELL_TONE_JOIN_SUCCESS` 保留原值，作为联网提示音的历史别名。联网提示在 MQTT 已连接后通过本地通话控制队列播放，尚未联网时不播放，呼叫或升级期间不打断当前音频。其他提示音保持现有素材。安卓 App 收到设备来电时仍使用手机系统铃声。

重新生成素材：

```powershell
./tools/generate-call-voices.ps1
python tools/generate-call-tones.py --ffmpeg F:/ffmpeg/bin/ffmpeg.exe
```

生成的音频和校验清单位于 `main/`，可试听的 WAV 位于本地 `build/call-tones/`。FFmpeg 版本可能影响编码结果，以当次 `call-tones.json` 的 SHA256 为准。

联网语音使用 Windows 内置中文语音生成，可重新运行 `./tools/generate-network-prompt.ps1`。试听文件为 `build/call-tones/network-success.wav`，校验清单为 `main/network-prompt.json`。
