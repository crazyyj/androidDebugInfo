package com.newchar.debug.pc.device.preview

import androidx.compose.ui.graphics.ImageBitmap
import java.util.concurrent.atomic.AtomicReference

/**
 * 单槽「最新帧」缓冲：解码线程只覆盖最新一帧，UI 在显示帧边界取走。
 *
 * 解码速度快于渲染速度时，中间帧被直接丢弃而不是排队 —— 不会出现
 * 「解码越快、延迟越大」的积压，也不会让 UI 线程被解码线程牵着走。
 */
internal class LatestFrameSlot {
    private val latest = AtomicReference<ImageBitmap?>(null)

    /** 解码线程调用；覆盖尚未被取走的旧帧。 */
    fun offer(bitmap: ImageBitmap) {
        latest.set(bitmap)
    }

    /** UI 在帧边界调用；没有新帧时返回 null。 */
    fun take(): ImageBitmap? = latest.getAndSet(null)

    /** 会话切换或停止时丢弃残留帧，避免把上一路画面画进新会话。 */
    fun clear() {
        latest.set(null)
    }
}
