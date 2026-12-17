# Android 屏幕推流与 PC 触控优化方案

本文是待实施方案，仅针对 APP_H264 实时预览。保持本地录屏、相机、ADB 视频和 PNG 预览的现有行为。

## 先判断阻塞位置，再决定在哪里丢帧

**可以在解码前跳帧，但不能按单双帧或非关键帧标记直接丢。** H.264 后续画面可能依赖普通 P 帧。只知道某帧无需显示，无法判断后续解码是否需要它。

| 阻塞位置 | 建议处理 | 必须保留的状态 |
| --- | --- | --- |
| PC 绘制慢 | 继续解码，在复制 BGR 前检查空闲缓冲。已有待绘制帧时跳过新帧的显示拷贝 | 当前画面、待绘制帧、解码参考链 |
| PC 解码慢 | 先降源端分辨率或实际输出帧率。可验证 FFmpeg 的 [skip_frame=noref](https://ffmpeg.org/ffmpeg-codecs.html#Codec-Options)，让解码器识别并跳过非参考帧 | 配置和参考帧。全是参考帧时可能没有收益 |
| 网络写阻塞 | 先降低码率。持续积压且必须清队列时，按下节重新同步 | 完整帧边界、当前编码配置、会话身份 |

30 fps 输入每两帧显示一帧，显示上限为 15 fps，仍有解码成本。建议先按缓冲可用性跳过显示。若仍持续积压，可按绘制耗时和积压率从 30 降至 20、15 fps，持续恢复后逐档升回。限制显示帧率的判断放在复制前，避免单次抖动触发反复切档。

## 优先修复丢帧与断线恢复

[ScreenRecordService.send](../lib_debug_touch/src/main/java/com/newchar/debug/touch/ScreenRecordService.java#L1351) 拥塞时每三个非配置、非关键帧丢一个，可能丢掉参考帧。[AppStreamServer](../app_debug_pc_tools/src/jvmMain/kotlin/com/newchar/debug/pc/device/preview/AppStreamServer.kt#L126) 读过时间戳、旋转和标记后只转发裸流。现有标记不足以区分非参考帧。

1. **正常推流**。移除周期性丢压缩帧的逻辑。接收端在写入解码管道前保留帧头，校验长度并读完整帧。若拆分发送线程，使用有界队列，每个在途帧独占缓冲。部分写入后必须写完或断开连接，禁止拼入下一帧。
2. **失去同步**。新连接、切换链路、丢失参考帧或编码参数变化时，停止投递旧数据，清理旧管道和解码器，进入等待同步状态。按会话和连接代次隔离回调，旧连接的断开通知不得覆盖新连接。保留同一设备末帧并标记重连中，暂停输入，切换设备立即清屏。
3. **恢复显示**。发送端缓存当前编码配置的完整 SPS/PPS，重连或主动清队列后请求同步帧。接收端等到匹配的参数集和完整 [IDR 图像](https://www.rfc-editor.org/rfc/rfc6184.html#section-3) 后再恢复解码，跳过中间依赖旧画面的帧。首帧成功绘制后才恢复交互。超时走重连，不能因为收到了数据就判定画面已恢复。PC 主动请求关键帧需增加控制消息，当前可由 Android 在重连时发起。

## 减少像素拷贝

- **手机**。在 [ScreenRecordService](../lib_debug_touch/src/main/java/com/newchar/debug/touch/ScreenRecordService.java#L310) 增加短边上限，默认 720，设为 0 保留原尺寸。仅缩小超限画面，宽高取偶并满足编码器对齐要求，VirtualDisplay 和编码器使用相同尺寸。保留 Surface 直连。当前 H.264 目标 6 Mbps 约 0.75 MB/s，二次压缩不会减少 PC 解码后的像素量。
- **PC**。在 [H264FrameDecoder](../app_debug_pc_tools/src/jvmMain/kotlin/com/newchar/debug/pc/device/preview/H264FrameDecoder.kt#L75) 增加同步消费解码帧的路径。用 SwingPanel 嵌入 JPanel，直接绘制 BufferedImage，省去逐帧 ImageBitmap 转换。连续 BGR 批量复制，有填充按行复制，其他格式保留兼容转换。30 fps 下从 1080 × 1920 降至 720 × 1280，每帧复制一次的理论数据量从 187 降至 83 MB/s，约减 56%，CPU 收益需实测。
- **双缓冲**。解码线程只写空闲图像，Swing 绘制线程交换前后台后归还旧图像。复制失败释放占用。最小化期间停止显示拷贝，恢复时清除过期待绘制帧并接收新帧。换尺寸时重新分配，禁止覆盖正在绘制的图像。FFmpeg 会复用帧内存，不能直接交给异步绘制。后续可验证色彩转换直接写入空闲缓冲。
- **发送端**。测量写入耗时后再评估 SocketChannel 直接写编码器 ByteBuffer。写完才能释放编码器缓冲，慢网优先保证编码器及时归还缓冲。

## 触控边界与状态保护

[DevicePreviewWindow](../app_debug_pc_tools/src/jvmMain/kotlin/com/newchar/debug/pc/device/preview/DevicePreviewWindow.kt#L584) 当前忽略 onMove 返回的 Swipe，但采样起点已经更新，抬手可能只发送最后一段。容量为 1 的命令队列也可能覆盖前一次点击。

- **现有 ADB 模式**。按下记录起点和时间，移动只更新轨迹，抬起从原始起点提交一次完整 tap 或 swipe。记录是否曾越过拖动阈值，避免拖回起点被误判为点击。已完成手势按序执行，队列满时明确提示。此方案不能复现连续曲线或按住拖动。
- **后续连续触控**。参考 [remote-control 的事件合并](https://github.com/Peteroooooooo/remote-control/blob/67b2a23a70da6dcd183946df82d39a6fde32ec96/apps/rc-android/app/src/main/java/com/rc/android/ui/NativeTouchInput.kt#L128-L150)。需要支持连续输入的设备端通道。按触点 ID 跟踪，立即发送 DOWN，同一刷新周期仅保留最新 MOVE，UP 前补齐末点，CANCEL 清空待发移动并释放触点。视频跳帧不得丢弃输入状态转换。
- **坐标与中断**。Swing 使用同一坐标单位计算绘制区域和鼠标位置，按原设备尺寸、旋转和黑边映射，忽略黑边按下。移出后释放、失焦、旋转、切源、断线和关闭时取消未完成手势，清除旧会话队列。连续触控通道在设备侧断连时主动释放全部触点，禁止跨会话重放。错误提示放在 Swing 区域外。

## 验收

在 USB 和 Wi-Fi 下分别覆盖静止、滚动、慢绘制、弱网断连、横竖屏切换、最小化恢复和连续点击拖动。检查无花屏、旧帧回流、卡住的触点或跨设备误操作。分别记录接收、解码、绘制帧率，以及 CPU、GC、写入耗时 P95、首帧恢复时间和端到端延迟。