# DLNA 交互修复任务书（单机版 mono）

## 〇、工作要求（执行者必读）

1. 先通读本文档，再读文中提到的源码（主要是 `lib/control/control.cpp/.h`、`lib/player/player.cpp/.h`、`lib/source/source_url.cpp/.h`、`src/mono.cpp`），确认理解现有逻辑后再动手。
2. **分两轮做**：第一轮只做 P1 和 P2，做完停下汇报，等实测通过后再做 P3–P6。
3. 严格遵守第四节"约束"。文中行号是大概位置，以实际代码为准；方案与代码对不上或有更好做法时，先说明理由再改，不要擅自扩大改动范围。
4. 保持现有代码风格和中文注释习惯，新增逻辑写简短注释说明"为什么"。
5. 每轮改完运行 `pio run -e mono`、`pio run -e multi_host`、`pio run -e multi_slave`，三个都要编译通过。
6. 每轮汇报：改了哪些文件、每处做了什么（附关键 diff）；编译结果；对照第五节需要实测哪几条、串口日志应看到什么；仍有风险的地方。

## 一、背景

- 硬件：ESP32-S3 N16R8 + PCM5102，PlatformIO（`pio run -e mono`）。
- 角色：设备是 UPnP/DLNA **MediaRenderer**，主要控制点是**网易云音乐（Android，cling 系事件库）**，也兼容 BubbleUPnP。
- 代码分层：
  - `src/mono.cpp`：组装层，主循环里 `g_player.takeTrackEnded()` → `g_ctrl.onTrackEnded()`。
  - `lib/control/control.cpp/.h`：Web + SSDP + AVTransport / RenderingControl / ConnectionManager SOAP + GENA 事件。**本次主要改这里。**
  - `lib/player/player.cpp/.h`：解码泵(core0) → PSRAM 环形缓冲 → 出声泵(core1)，音量/EQ/限幅在出声泵里做。
  - `lib/source/source_url.cpp/.h`：封装 ESP32-audioI2S（`lib/ESP32-audioI2S` 已 vendor，含补丁），`isRunning()` = 解码在跑 **或** 下游缓冲还有积压。
- 控制点的工作方式（理解问题的关键）：
  - 控制点**订阅 GENA**，靠 AVTransport 的 `LastChange` 事件里 `TransportState` 判断状态；收到 **STOPPED** 就认为"当前曲目播完"，然后推下一首（`SetAVTransportURI`）或依赖 renderer 自己播预载的 `SetNextAVTransportURI`。
  - 控制点**每秒轮询** `GetPositionInfo` 画进度条，SOAP 超时几次会认为设备掉线。
  - 音量靠 RenderingControl 的 `SetVolume/GetVolume`，以及 RC 的 `LastChange` 事件同步滑块。

## 二、用户反馈的现象

1. DLNA 状态和设备不同步（手机显示与实际不符）。
2. 音量调整不同步、不准。
3. 不能每次都正确进入下一首（有时停住、有时连跳/跳错）。
4. 整体交互"卡"、不跟手。

## 三、问题与修改方案（按优先级）

### P1. 切歌过程中误报 STOPPED → 手机连跳/跳错歌（最关键）

**原因**：`handleAVTransport` 收到 `SetAVTransportURI` 后调 `m_src->play(url)`（`control.cpp` 约 815 行）。`play()` 会立刻停旧歌并清缓冲，新 URL 连接需要 0.5–2s，此期间 `isRunning()==false`。`pollTransportState()`（约 191 行）看到持续 250ms 的 false 就发 `STOPPED`，控制点误以为新歌已播完，于是继续推下一首。

**修改**：
1. `control.h` 新增成员：`uint32_t m_transitionUntil = 0;`，并新增私有函数 `void startTrack(const String& url);`。
2. 实现 `startTrack`：统一完成"开始播一首"的所有状态处理：
   ```cpp
   void ControlPanel::startTrack(const String& url) {
     m_lastURI = url;
     m_paused = false; m_pauseNotified = false;
     m_stopSent = false;
     m_seekSuppressUntil = 0;
     m_falseSince = 0;
     m_lastRunning = false;           // 让起播边沿能再次触发 PLAYING
     m_transitionUntil = millis() + 8000;
     if (m_src) m_src->play(url.c_str());
     sendClrAll();
     sendEventLastChange("TRANSITIONING");
   }
   ```
3. 以下所有调用 `m_src->play(...)` 的地方都改为调 `startTrack(...)`：
   - `handleAVTransport` 的 SetAVTransportURI 分支（注意保留 `m_nextURI = ""`、`m_autoPlayed = true`、暂停中发 `PLY` 给从机）；
   - Play 分支里"从 CurrentURI 重播"；
   - `pollTransportState()` 开头的 `m_pendingNext` 推进；
   - `handleApiControl` 的 play、`handleApiPlay`；
   - `autoPlay()`（如果它也调 play）。
4. `pollTransportState()`：
   - 起播边沿（`run && !m_lastRunning`）处清 `m_transitionUntil = 0`；
   - STOPPED 判定条件增加 `&& millis() > m_transitionUntil`；
   - 超时（8s 仍未起播）则照常允许报 STOPPED（地址失效时让控制点切走）。
5. `GetTransportInfo` 与 `sendPendingInitialEvents()` 的状态计算：在 `m_transitionUntil` 窗口内且未运行时返回 `TRANSITIONING`。
6. SCPD_AVT 中 TransportState 的 allowedValueList 加上 `<allowedValue>TRANSITIONING</allowedValue>`（约 650 行）。

### P2. 播完只有一个入口（修复"有预载下一首却停住"）

**原因**：`source_url.cpp` 的 `checkStallAndRecover()`（约 142–150 行）在"到末尾停滞"时直接 `m_audio.stopSong()`，**没有调 `onEof()`**。结果 player 的 `m_eofPending` 不置位 → `takeTrackEnded()` 不触发 → `onTrackEnded()` 不执行 → 有 `m_nextURI` 预载时设备不自己接着播，只靠 poll 发一个 STOPPED，网易云在这种情况下常常停住。

**修改**：
1. `checkStallAndRecover()` 的到尾分支：`m_audio.stopSong();` 之后紧接着调用 `onEof();`（注意此时已持有 `lock()`，`onEof` 只置标志，不会再加锁，安全）。
2. `ControlPanel::onTrackEnded()` 保持现有逻辑（有预载 → 置 `m_pendingNext`；无预载 → 发 STOPPED）。
3. `pollTransportState()` 的 STOPPED 兜底分支里加一条：如果 `m_nextURI` 非空且不是用户 Stop 导致的停止，就改为推进下一首而不是发 STOPPED。实现方式：新增 `bool m_userStopped`，在 AVT Stop / API stop 时置 true，在 `startTrack` 里清 false；兜底分支 `if (!m_userStopped && m_nextURI.length()) { m_pendingNext = m_nextURI; m_nextURI = ""; return; }`。

### P3. 音量统一入口 + 精度 + 事件同步 + 静音

**原因**：
- 音量有三个入口各写各的：DLNA `handleRC`（约 1055 行，不写 NVS）、`handleApiVolume`（约 1461 行，写 NVS）、设置页 `applySettingsToRuntime`（约 1254 行）。`/api/status` 读的是 NVS 里的 `s.volumePct`，DLNA 调完后不一致，重启后也恢复成旧值。
- 0–100 被 `v*21/100` 压成 22 档，1–4% 直接静音；LCD 显示 `vol*100/21` 又是另一个数。
- 音量变化后**不发 RenderingControl 的 LastChange**，手机滑块不会跟着网页/API 变化。
- `SetMute` 没实现，落入 else 分支后返回 `GetVolumeResponse`，动作名不匹配，控制点会判定出错。

**修改**：
1. `Player` 新增 `void setVolumePct(int pct);`、`void setMute(bool m);`、`int volumePct() const;`，内部用 `volatile int m_volPct`、`volatile bool m_mute`。
   出声泵（`player.cpp` 约 276–279 行）改为：
   ```cpp
   int pct = m_mute ? 0 : m_volPct;              // 0..100
   int32_t tg = (int32_t)((int64_t)pct * pct * m_gainCeil / 10000);  // 平方曲线，听感更线性
   ```
   不再读 `m_src->audio().getVolume()`。`Stats.volume` 改为返回 0–100 百分比；`mono.cpp` 的 LCD 直接显示 `s.volume`（去掉 `*100/21`）。
   一对多版（multi_host）不用 Player，保留原 `m_src->setVolume(0..21)` 路径（`m_player == NULL` 时回退）。
2. `ControlPanel` 新增 `void setVolumePct(int v, bool persist = true);`，作为**唯一**入口：
   - 夹到 0–100，写 `m_volPct`；
   - `m_player ? m_player->setVolumePct(v) : m_src->setVolume(v * 21 / 100)`；
   - `persist` 时写 `m_set->mutableGet().volumePct`，并**延迟保存**：置 `m_volSaveAt = millis() + 2000`，在 `loop()` 到点才 `m_set->save()`（拖动滑块时避免狂写 Flash）；
   - 置 `m_rcDirty = true`。
3. `handleRC`、`handleApiVolume`、`applySettingsToRuntime` 全部改调 `setVolumePct`。
4. `loop()` 里：`m_rcDirty` 且距上次发送 ≥ 200ms → 发 RC LastChange（复用 `sendPendingInitialEvents` 中 i==1 那段拼包代码，抽成 `sendRcLastChange()`，包含 Volume 和 Mute），然后清标志。这样也天然对拖动做了节流。
5. `handleRC` 补全动作：
   - `SetMute`：解析 `<DesiredMute>`（"1"/"true" 为真），调 `m_player->setMute`，置 `m_rcDirty`，回 `SetMuteResponse`；
   - `GetMute`：返回真实 `m_mute`；
   - `GetVolume` 单独判断；未知动作回真实动作名的空响应（和 AVT 的兜底做法一致）。
   - SCPD_RC（约 697 行起）补上 SetMute 动作及 Mute 状态变量的声明，以及 `A_ARG_TYPE_Channel` 等需要的参数类型（如已有则跳过）。

### P4. GENA 发送阻塞主循环 → 手机觉得卡/掉线

**原因**：`sendEventSub()`（约 252–298 行）同步执行：`connect` 超时 1500ms + 读回复最多 300ms，期间 `m_server.handleClient()` 不执行，控制点每秒一次的 `GetPositionInfo` 会超时。

**修改（二选一，推荐 A）**：
- **A（简单）**：`connect` 超时降到 300ms；发送后不再循环等待状态行（或最多等 50ms）；失败照旧返回 false 交给重试逻辑。
- **B（彻底）**：建一个 FreeRTOS 队列 + 低优先级任务（core0 或 core1，prio 1），`sendEventSub` 只把 `(idx, body)` 入队；任务里做网络发送并维护 seq。注意 `SubState` 跨任务访问需加互斥。

### P5. SOAP 动作识别改为精确匹配

**原因**：`handleAVTransport` 用 `b.indexOf("Play")` / `indexOf("Stop")` 等子串顺序匹配（约 794–989 行）。`SetPlayMode` 含 "Play" 会被当成 Play；如果 `CurrentURIMetaData`（DIDL，含歌名）里出现 "Stop"、"Next" 等英文单词，也可能误判。

**修改**：
1. 函数开头统一取动作名：先读 `SOAPACTION` 请求头（格式 `"urn:...:AVTransport:1#Play"`，取 `#` 之后、去引号）；取不到再从 body 的 `<u:XXX` 截取（复用现有 `actName` 代码）。注意要把 `"SOAPACTION"` 加进 `begin()` 里的 `collectHeaders` 列表（约 107 行，数组长度同步改为 5）。
2. 所有分支改成 `if (act == "SetAVTransportURI") ... else if (act == "Play") ...` 的精确比较。`handleRC`、`handleCM` 同样处理。

### P6. 其它小修

1. **Pause**（约 885 行）：去掉 `m_src->isRunning()` 条件，改为 `!m_paused && m_lastURI.length()` 即可暂停（缓冲中暂停也要生效）。
2. **Next**（约 980 行）：置 `m_pendingNext` 的同时清 `m_nextURI`。
3. **API**：`handleApiControl` 的 play/pause/stop/next 与 DLNA 走同一套函数（`startTrack`、`m_userStopped` 等），避免状态分叉。
4. 切到新曲起播时（起播边沿）发 PLAYING 事件，事件里已经有 `CurrentTrackDuration`；确认此时 `durationSec()` 已有值，没有的话在拿到时长后的第一次 poll 补发一次 PLAYING。

## 四、约束（不要做的事）

- 不要在 `onTrackEnded()`、EOF 回调、出声泵、`onExternalPCM` 里做网络操作或调用 `play()`：EOF 回调运行在解码泵上下文、已持有 `SourceURL` 的锁，在里面 `play()` 会死锁。只置标志，交给 `pollTransportState()`（loopTask）执行。
- 不要改动 `lib/ESP32-audioI2S` 内部（已 vendor 的补丁要保持）。
- 保持一对多版本（`multi_host` / `multi_slave`）可编译：`m_player`、`m_set` 可能为 NULL，所有新调用都要判空。
- 不要改 GENA 事件"属性格式"和"每服务一份 SID"的现有做法（这是已经修过的坑）。

## 五、验收标准

1. 三个环境都能编译：`pio run -e mono`、`pio run -e multi_host`、`pio run -e multi_slave`。
2. 网易云投屏连续播 ≥ 10 首歌单：每首都完整播完并进入下一首，不连跳、不停住（含"有预载下一首"和"无预载"两种情况）。
3. 切歌瞬间串口不应出现 STOPPED 事件（`-DLOG_LEVEL=2` 下看 `[GENA] LastChange(AVT)`），应看到 `TRANSITIONING → PLAYING`。
4. 音量：手机调 1%、5%、50%、100% 都有对应的听感变化；网页 / API 调音量后手机滑块会跟随；重启后音量保持 DLNA 最后设置的值；LCD、`/api/status`、`GetVolume` 三处数值一致。
5. 静音：手机点静音能静音，再点恢复原音量。
6. 拖动音量滑块和进度条时网页与手机都不卡顿，`GetPositionInfo` 不超时。
7. 暂停中 Seek 仍保持暂停；Stop 之后不会自动播下一首。

---

# 第二轮：复审问题修复（R1–R3）

> 第一轮 P1–P6 已复审通过，三个环境编译通过。下面是复审发现的遗留问题，按同样的工作要求执行（第〇节、第四节约束仍然有效）。

### R1. 缓冲/建连阶段暂停，恢复后丢一段音频（中等，必须修）
**原因**：P6 去掉了 Pause 的 `isRunning()` 前提，但 `SourceURL::pause()`（`lib/source/source_url.h` 约 29 行）只在 `m_audio.isRunning()` 为真时才调 `pauseResume()`。建连/攒水阶段点暂停：`m_userPaused=true`，出声泵冻结；但解码库随后连上并开始解码，`onExternalPCM` 背压 300ms 后开始丢帧（`m_drop`）。恢复时 `resume()` 看到库已在运行，不会切换，结果听感是跳过一段，进度也不准。

**修改**：
1. `SourceURL` 增加 `volatile bool m_pauseDeferred = false;`
2. `pause()`：`m_userPaused = true;` 加锁后若库在运行就 `pauseResume()`，否则置 `m_pauseDeferred = true`。
3. `resume()`：`m_userPaused = false; m_pauseDeferred = false;` 其余逻辑不变（库被暂停过才切回）。
4. `loop()`（解码泵，已持锁）：在 `m_audio.loop()` 之后加：若 `m_pauseDeferred && m_userPaused && m_audio.isRunning()` → `m_audio.pauseResume(); m_pauseDeferred = false;`
5. `play()` 和 `stop()` 里清 `m_pauseDeferred = false`（以及确认 `m_userPaused` 在 play/stop 时也被清掉，避免新歌一开始就被冻结——如原来没清，一并补上）。
6. 不要在 `onExternalPCM` 里加任何等待逻辑。

**验收**：推一首新歌后立即（1 秒内）点暂停，等 5 秒再播放，应从开头附近接着播，不跳段；`-DLOG_LEVEL=2` 下暂停期间 `drop` 不增长。

### R2. 一对多版：静音时调音量会自动解除静音（轻微）
**原因**：`ControlPanel::setVolumePct()` 回退路径（`m_player == NULL`）直接 `m_src->setVolume(m_volPct * 21 / 100)`，静音状态下也会下发非 0 音量。

**修改**：回退路径改为 `m_src->setVolume(m_muted ? 0 : m_volPct * 21 / 100);`（只记值，静音时不真正出声）。单机版路径（Player）不用改，Player 内部已按 `m_mute` 处理。

**验收**：`multi_host` 下静音后拖音量，保持无声；取消静音后为新音量。

### R3. 观察项（本轮不改，只确认）
- GENA 仍在 loopTask 同步发送，最坏单次约 350ms。如实测拖进度条/音量仍卡，再单独评估第三节 P4 方案 B，**本轮不要动**。

### 第二轮汇报
- 改动文件与关键 diff
- 三个环境编译结果
- 需要实测的条目（R1、R2 的验收）
