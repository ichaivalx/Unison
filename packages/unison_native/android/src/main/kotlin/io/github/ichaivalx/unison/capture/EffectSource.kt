package io.github.ichaivalx.unison.capture

import android.content.Context
import android.media.AudioAttributes
import android.media.AudioDeviceCallback
import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.media.AudioPlaybackConfiguration
import android.media.audiofx.AudioEffect
import android.os.Binder
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.Parcel
import java.util.UUID
import kotlin.concurrent.thread
import kotlin.math.pow

internal class EffectSource {
    var onSessionsChanged: (() -> Unit)? = null
    /** 要采集的播放从无到有；在查询输出线程与挂载效果之前调用，在 handler 线程上 */
    var onPlaybackStarted: (() -> Unit)? = null
    /** 上次核对时是否有要采集的播放；只在 handler 线程上读写 */
    private var playing = false
    /**
     * [packageName]、[appName] 为播放应用的包名与显示名称，[outputIo]、[channel] 为按 dumpsys 核实的输出线程与
     * 通道，[delayUs] 为效果上生效的本机延迟；[io] 为采集包里的 io，只用于诊断与触发核实（会话迁移而效果
     * 复用时可能不更新）
     */
    private class Session(val uid: Int, val id: Int, val effect: AudioEffect, val packageName: String?, val appName: String?,
        var outputIo: Int?, var channel: String?, var delayUs: Long, var systemGain: Float, var clientMuted: Boolean) {
        @Volatile var io: Int? = null
    }
    /** 正在播放但挂载效果被拒的会话（典型是快速或直通通道）：声音没被采集，只上报给界面 */
    private class Uncaptured(val uid: Int, val id: Int, val packageName: String?, val appName: String?)
    private val lock = Any()
    private val sessions = linkedMapOf<Int, Session>()
    private val failed = linkedMapOf<Int, Uncaptured>()
    private var socket = -1
    private var factory: IBinder? = null
    private lateinit var manager: AudioManager
    private lateinit var packages: android.content.pm.PackageManager
    private val callbacks = HandlerThread("effect-sessions")
    private lateinit var handler: Handler
    private var excludeUid = -1
    @Volatile private var needsSessionLookup = false
    @Volatile private var unresolvedClients = emptySet<Pair<Int, Int>>()
    @Volatile private var playingSessions = emptySet<Int>()
    @Volatile private var delayUs = 0L
    /** 各输出通道在本机延迟上追加的延迟；不在其中的通道不追加 */
    @Volatile private var channelDelays = emptyMap<String, Long>()
    /** 已知的输出线程 io → 通道；io 在本次开机内不复用 */
    @Volatile private var outputChannels = emptyMap<Int, String>()
    @Volatile private var outputMuted = false
    /** 媒体流的系统音量增益（AudioFlinger 乘到会话上的系统部分）；无法确定时为 -1 */
    private var systemGain = -1f
    /** 各会话的播放配置是否报告应用自己静音（客户端音量或 VolumeShaper 为 0） */
    private var clientMuted = emptyMap<Int, Boolean>()
    @Volatile private var calibrationSession: Int? = null
    @Volatile private var calibrationLocal = true
    @Volatile private var deathReason: String? = null
    @Volatile private var closed = false
    private var healthThread: Thread? = null
    private val deathRecipient = IBinder.DeathRecipient { deathReason = "HAL effect factory binder died" }
    private val callback = object : AudioManager.AudioPlaybackCallback() {
        override fun onPlaybackConfigChanged(configs: MutableList<AudioPlaybackConfiguration>) {
            refresh(configs)
        }
    }
    private val devices = object : AudioDeviceCallback() {
        override fun onAudioDevicesAdded(added: Array<out AudioDeviceInfo>) = updateSystemGain()
        override fun onAudioDevicesRemoved(removed: Array<out AudioDeviceInfo>) = updateSystemGain()
    }
    /** 音量策略每次给某个音量组设定音量后的通知（IAudioVolumeChangeDispatcher，单向；Android 16 起） */
    private val volumeChanges = object : Binder() {
        override fun onTransact(code: Int, data: Parcel, reply: Parcel?, flags: Int): Boolean {
            if (code != FIRST_CALL_TRANSACTION) return super.onTransact(code, data, reply, flags)
            if (!closed) handler.post { updateSystemGain() }
            return true
        }
    }.apply { attachInterface(null, VOLUME_DISPATCHER) }
    private var volumeService: Any? = null
    private val mediaAttributes = AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).build()
    private val constructor = AudioEffect::class.java.getDeclaredConstructor(UUID::class.java, UUID::class.java,
        Int::class.javaPrimitiveType, Int::class.javaPrimitiveType).apply { isAccessible = true }
    private val setParameter = AudioEffect::class.java.getDeclaredMethod("setParameter", Int::class.javaPrimitiveType,
        ByteArray::class.java).apply { isAccessible = true }
    private val setInteger = AudioEffect::class.java.getDeclaredMethod("setParameter", Int::class.javaPrimitiveType,
        Int::class.javaPrimitiveType).apply { isAccessible = true }
    private val getParameter = AudioEffect::class.java.getDeclaredMethod("getParameter", Int::class.javaPrimitiveType,
        ByteArray::class.java).apply { isAccessible = true }
    private val getUid = AudioPlaybackConfiguration::class.java.getDeclaredMethod("getClientUid")
    private val getPid = AudioPlaybackConfiguration::class.java.getDeclaredMethod("getClientPid")
    private val getSession = AudioPlaybackConfiguration::class.java.getDeclaredMethod("getSessionId")
    private val isActive = AudioPlaybackConfiguration::class.java.getDeclaredMethod("isActive")
    private val getMutedBy = AudioPlaybackConfiguration::class.java.getDeclaredMethod("getMutedBy")
    private val captureUsages = intArrayOf(AudioAttributes.USAGE_MEDIA, AudioAttributes.USAGE_GAME, AudioAttributes.USAGE_UNKNOWN)
    private external fun openTap(): Int
    private external fun readTap(fd: Int): ByteArray?
    private external fun closeTap(fd: Int)

    fun start(appUid: Int, localDelayUs: Long, channelDelays: Map<String, Long>) {
        val context = RootContext.create()
        packages = context.packageManager
        excludeUid = appUid
        delayUs = localDelayUs
        this.channelDelays = channelDelays
        manager = AudioManager::class.java.getDeclaredConstructor(Context::class.java).newInstance(context)
        socket = openTap()
        val binder = Class.forName("android.os.ServiceManager").getDeclaredMethod("checkService", String::class.java)
            .invoke(null, "android.hardware.audio.effect.IFactory/default") as? IBinder
        check(binder != null) { "HAL effect factory is unavailable" }
        factory = binder
        binder.linkToDeath(deathRecipient, 0)
        callbacks.start()
        handler = Handler(callbacks.looper)
        manager.registerAudioPlaybackCallback(callback, handler)
        manager.registerAudioDeviceCallback(devices, handler)
        val service = AudioManager::class.java.getDeclaredMethod("getService").apply { isAccessible = true }.invoke(null)!!
        val dispatcher = Class.forName(VOLUME_DISPATCHER)
        service.javaClass.getMethod("registerAudioVolumeCallback", dispatcher).invoke(service,
            Class.forName("$VOLUME_DISPATCHER\$Stub").getMethod("asInterface", IBinder::class.java).invoke(null, volumeChanges))
        volumeService = service
        handler.post { updateSystemGain(); refresh() }
        // 探测不占采集线程；HAL 死亡后只退出，不重新创建效果。
        healthThread = thread(name = "effect-health", isDaemon = true) {
            while (!closed) {
                val snapshot = synchronized(lock) { sessions.values.toList() }
                for (session in snapshot) {
                    try {
                        check(session.effect.hasControl() && session.effect.enabled) { "lost control or disabled" }
                        val value = ByteArray(8)
                        check(getParameter.invoke(session.effect, 1, value) == 8) { "health getParameter failed" }
                    } catch (error: Exception) {
                        if (!closed && synchronized(lock) { sessions[session.id] === session }) {
                            deathReason = "AudioEffect invalid session=${session.id}: ${error.cause ?: error}"
                            return@thread
                        }
                    }
                }
                if (needsSessionLookup) handler.post { refresh() }
                try { Thread.sleep(1000) } catch (_: InterruptedException) { return@thread }
            }
        }
        println("INFO effect=Unison_Tap attach=active_sessions exclude_uid=$appUid local_delay_us=$localDelayUs channel_delays_us=$channelDelays")
    }

    private fun refresh(configs: List<AudioPlaybackConfiguration>? = null) {
        if (closed) return
        try { reconcile(configs ?: manager.activePlaybackConfigurations, recheck = configs != null) } catch (error: Exception) {
            if (!closed) deathReason = "Playback configuration failed: ${error.cause ?: error}"
        }
    }

    /** [recheck]：播放配置有变化，已挂载的会话也重新核对所在的输出线程（可能已换线程而采集包的 io 不变） */
    private fun reconcile(configs: List<AudioPlaybackConfiguration>, recheck: Boolean) {
        if (closed || deathReason != null) return
        val wanted = linkedMapOf<Int, Int>()
        val unknown = mutableSetOf<Pair<Int, Int>>()
        val muted = mutableMapOf<Int, Boolean>()
        for (config in configs) {
            val usage = config.audioAttributes.usage
            if (isActive.invoke(config) != true || usage !in captureUsages) continue
            val uid = getUid.invoke(config) as Int
            if (uid < 0 || uid == excludeUid) continue
            val session = getSession.invoke(config) as Int
            // 同一会话的播放器全部被应用自己静音才算静音
            if (session > 0) muted[session] = (muted[session] ?: true) && (getMutedBy.invoke(config) as Int) and CLIENT_MUTED != 0
            // session 0 是输出混音；AAudio 的 NONE(-1) 不等于底层 AudioTrack 没有会话。
            if (session > 0) wanted[session] = uid
            else if (session < 0) unknown.add(uid to (getPid.invoke(config) as Int))
        }
        val nowPlaying = wanted.isNotEmpty() || unknown.isNotEmpty()
        if (nowPlaying && !playing) onPlaybackStarted?.invoke()
        playing = nowPlaying
        calibrationSession?.let { wanted[it] = android.os.Process.myUid() }
        needsSessionLookup = unknown.isNotEmpty()
        val unresolved = unknown.toMutableSet()
        val (known, attached) = synchronized(lock) { (sessions.keys + failed.keys) to sessions.isNotEmpty() }
        // 新会话须在启用效果前确定所在通道，与缺失编号的客户端共用一次查询；不在会话锁内等待
        // dumpsys，采集不受影响。
        val outputs = if (unknown.isNotEmpty() || wanted.keys.any { it !in known } || (recheck && attached)) readOutputs() else null
        if (outputs != null) for (track in outputs.tracks) {
            if ((track.uid to track.pid) in unknown && track.active && track.session > 0 && track.usage in captureUsages) {
                wanted[track.session] = track.uid
                unresolved.remove(track.uid to track.pid)
            }
        }
        unresolvedClients = unresolved
        playingSessions = wanted.keys.toSet()
        synchronized(lock) {
            clientMuted = muted
            if (closed || deathReason != null) return@synchronized
            val before = sessions.keys.toSet()
            val failedBefore = failed.keys.toSet()
            for (id in sessions.keys.toList()) if (id !in wanted) {
                val session = sessions.remove(id)!!
                release(session)
                println("INFO effect_detached uid=${session.uid} session=$id io=${session.io ?: "pending"}")
            }
            failed.keys.retainAll(wanted.keys)
            for ((id, uid) in wanted) {
                if (id in sessions || id in failed) continue
                var instance: AudioEffect? = null
                try {
                    val io = outputs?.ioOf(id)
                    val channel = io?.let { outputChannels[it] }
                    val delay = delayFor(id, channel)
                    instance = constructor.newInstance(UUID.fromString("8e2581c2-3d9a-4e15-a77a-617f6f9e8201"),
                        UUID.fromString("8e2581c2-3d9a-4e15-a77a-617f6f9e8202"), 0, id)
                    check(setParameter.invoke(instance, 1, delayBytes(delay)) == AudioEffect.SUCCESS) { "Cannot set local delay" }
                    if (shouldMute(id)) check(setInteger.invoke(instance, 2, 1) == AudioEffect.SUCCESS) { "Cannot mute local effect" }
                    val gain = systemGain
                    val silenced = muted[id] == true
                    check(setParameter.invoke(instance, 3, floatBytes(gain)) == AudioEffect.SUCCESS) { "Cannot set system gain" }
                    check(setInteger.invoke(instance, 4, if (silenced) 1 else 0) == AudioEffect.SUCCESS) { "Cannot set client mute" }
                    check(instance.setEnabled(true) == AudioEffect.SUCCESS) { "Cannot enable effect" }
                    val (packageName, appName) = appOf(uid)
                    sessions[id] = Session(uid, id, instance, packageName, appName, io, channel, delay, gain, silenced)
                    println("INFO effect_attached uid=$uid session=$id io=${io ?: "unknown"} channel=${channel ?: "unknown"} local_delay_us=$delay")
                } catch (error: Exception) {
                    runCatching { instance?.release() }
                    val (packageName, appName) = appOf(uid)
                    failed[id] = Uncaptured(uid, id, packageName, appName)
                    // FAST/DIRECT 等拒绝挂载时保持播放器原路播放；不循环创建或改动其音量。
                    println("ERROR effect_attach uid=$uid session=$id error=${error.cause ?: error}")
                }
            }
            for (session in sessions.values) applyClientMuted(session)
            var moved = false
            if (outputs != null) for (session in sessions.values) {
                val io = outputs.ioOf(session.id) ?: continue
                if (moveTo(session, io, outputChannels[io])) moved = true
            }
            if (before != sessions.keys || failedBefore != failed.keys || moved) onSessionsChanged?.invoke()
        }
    }

    /** 应用的包名与显示名称；读不到时为 null */
    private fun appOf(uid: Int): Pair<String?, String?> {
        val packageName = runCatching { packages.getPackagesForUid(uid)?.firstOrNull() }.getOrNull()
        val appName = packageName?.let { name ->
            runCatching { packages.getApplicationInfo(name, 0).loadLabel(packages).toString().ifBlank { null } }.getOrNull()
        }
        return packageName to appName
    }

    private fun readOutputs(): AudioOutputs = AudioOutputs.read().also { outputChannels = outputChannels + it.channels }

    /** 会话应生效的本机延迟：本机延迟加所在通道的补偿；校准测试音按原样测量，不补偿 */
    private fun delayFor(id: Int, channel: String?): Long =
        delayUs + if (id == calibrationSession || channel == null) 0L else channelDelays[channel] ?: 0L

    private fun delayBytes(us: Long) = java.nio.ByteBuffer.allocate(8).order(java.nio.ByteOrder.LITTLE_ENDIAN).putLong(us).array()

    private fun floatBytes(value: Float) = java.nio.ByteBuffer.allocate(4).order(java.nio.ByteOrder.LITTLE_ENDIAN).putFloat(value).array()

    /**
     * 当前媒体输出设备上媒体流的系统音量增益：音量策略按音量曲线给出的 dB，与 AudioFlinger 乘到会话上的端口
     * 音量一致；静音或 0 时为 0，读不到设备时为 -1（效果按未知处理，tap 与本机一样随系统音量衰减）。
     * 主音量不计入（手机上恒为 1）。
     */
    private fun currentSystemGain(): Float {
        if (manager.isStreamMute(AudioManager.STREAM_MUSIC)) return 0f
        val device = manager.getAudioDevicesForAttributes(mediaAttributes).firstOrNull() ?: return -1f
        val db = runCatching {
            manager.getStreamVolumeDb(AudioManager.STREAM_MUSIC, manager.getStreamVolume(AudioManager.STREAM_MUSIC), device.type)
        }.getOrElse { return -1f }
        return if (db == Float.NEGATIVE_INFINITY) 0f else 10f.pow(db / 20f).coerceIn(0f, 1f)
    }

    /** 在 handler 线程上：系统音量、静音或输出设备可能有变化，重新计算并下发给各会话的效果 */
    private fun updateSystemGain() {
        if (closed || deathReason != null) return
        try {
            val gain = currentSystemGain()
            synchronized(lock) {
                if (closed || gain == systemGain) return
                systemGain = gain
                for (session in sessions.values) {
                    check(setParameter.invoke(session.effect, 3, floatBytes(gain)) == AudioEffect.SUCCESS) { "Cannot set system gain" }
                    session.systemGain = gain
                }
            }
            println("INFO system_gain value=$gain")
        } catch (error: Exception) {
            if (!closed) deathReason = "Cannot update system gain: ${error.cause ?: error}"
        }
    }

    /** 持有 [lock] 时调用 */
    private fun applyClientMuted(session: Session) {
        val muted = clientMuted[session.id] == true
        if (muted == session.clientMuted) return
        check(setInteger.invoke(session.effect, 4, if (muted) 1 else 0) == AudioEffect.SUCCESS) { "Cannot set client mute" }
        session.clientMuted = muted
    }

    /** 持有 [lock] 时调用 */
    private fun applyDelay(session: Session) {
        val delay = delayFor(session.id, session.channel)
        if (delay == session.delayUs) return
        check(setParameter.invoke(session.effect, 1, delayBytes(delay)) == AudioEffect.SUCCESS) { "Cannot set local delay" }
        session.delayUs = delay
    }

    /**
     * 采集包的 io 有变化：按当前 dumpsys 重新核实会话所在的输出线程并更新补偿；dumpsys 里查不到该会话的
     * 轨道时才按最新采集包的 io。与 reconcile 同在 handler 线程，核实总读当前 dumpsys，不会写回旧结果
     */
    private fun verifyOutput(id: Int) {
        if (closed || deathReason != null) return
        try {
            val outputs = readOutputs()
            val changed = synchronized(lock) {
                val session = sessions[id]
                if (closed || session == null) return
                val io = outputs.ioOf(id) ?: session.io ?: return
                moveTo(session, io, outputChannels[io])
            }
            if (changed) onSessionsChanged?.invoke()
        } catch (error: Exception) {
            if (!closed) deathReason = "Cannot update output channel delay: ${error.cause ?: error}"
        }
    }

    /** 持有 [lock] 时调用：会话现在位于输出线程 [io]、通道 [channel]（未能识别时为 null，不补偿）；有变化时返回 true */
    private fun moveTo(session: Session, io: Int, channel: String?): Boolean {
        if (io == session.outputIo && channel == session.channel) return false
        val previous = session.channel
        session.outputIo = io
        session.channel = channel
        applyDelay(session)
        println("INFO effect_channel session=${session.id} io=$io channel=${channel ?: "unknown"} previous=${previous ?: "unknown"} local_delay_us=${session.delayUs}")
        return true
    }

    fun setLocalDelay(us: Long) {
        require(us >= 0)
        synchronized(lock) {
            delayUs = us
            for (session in sessions.values) applyDelay(session)
        }
    }

    fun setChannelDelays(delays: Map<String, Long>) {
        require(delays.values.all { it >= 0 })
        synchronized(lock) {
            channelDelays = delays
            for (session in sessions.values) applyDelay(session)
        }
    }

    /** 会话所在的输出通道；未挂载或未能确定时为 null */
    fun channelOf(id: Int): String? = synchronized(lock) { sessions[id]?.channel }

    /** 设备原生输出采样率；读不到时为 null */
    fun outputSampleRate(): Int? = manager.getProperty(AudioManager.PROPERTY_OUTPUT_SAMPLE_RATE)?.toIntOrNull()

    /** 会话挂载效果被拒（例如拿到了快速轨道） */
    fun attachFailed(id: Int): Boolean = synchronized(lock) { id in failed }

    fun supportsUnprocessedMic(): Boolean = manager.getProperty(AudioManager.PROPERTY_SUPPORT_AUDIO_SOURCE_UNPROCESSED) == "true"

    fun setCalibrationSession(id: Int?) {
        calibrationSession = id
        if (!closed && ::handler.isInitialized) handler.post { refresh() }
    }

    fun setOutputMuted(muted: Boolean) = synchronized(lock) {
        outputMuted = muted
        if (closed || deathReason != null || factory?.isBinderAlive != true) return@synchronized
        try {
            for (session in sessions.values) check(setInteger.invoke(session.effect, 2, if (shouldMute(session.id)) 1 else 0) == AudioEffect.SUCCESS) {
                "Cannot change local mute session=${session.id}"
            }
        } catch (error: Exception) {
            // 恢复失败则结束音源，通过释放效果恢复原路播放，不能留下持续静音。
            if (!muted) deathReason = "Cannot restore local output: ${error.cause ?: error}"
            throw error
        }
    }

    private fun shouldMute(id: Int) = if (calibrationSession != null) id != calibrationSession || !calibrationLocal else outputMuted
    fun setCalibrationLocal(audible: Boolean) { calibrationLocal = audible; setOutputMuted(false) }
    fun sessionStatus(): org.json.JSONArray = synchronized(lock) {
        // 校准测试音不算作采集的播放
        org.json.JSONArray(sessions.values.filter { it.id != calibrationSession }.map { session -> org.json.JSONObject().put("uid", session.uid).put("sessionId", session.id)
            .put("packageName", session.packageName ?: org.json.JSONObject.NULL).put("appName", session.appName ?: org.json.JSONObject.NULL)
            .put("channel", session.channel ?: org.json.JSONObject.NULL).put("delayUs", session.delayUs) })
    }

    /** 正在播放但挂载失败、没被采集的会话；会话结束后不再列出 */
    fun uncapturedStatus(): org.json.JSONArray = synchronized(lock) {
        org.json.JSONArray(failed.values.filter { it.id != calibrationSession }.map { session -> org.json.JSONObject().put("uid", session.uid)
            .put("sessionId", session.id).put("packageName", session.packageName ?: org.json.JSONObject.NULL)
            .put("appName", session.appName ?: org.json.JSONObject.NULL) })
    }

    fun acceptStream(session: Int, io: Int): Boolean = synchronized(lock) {
        val entry = sessions[session] ?: return@synchronized false
        val previous = entry.io
        entry.io = io
        // 与上一包不同，或第一包与已核实的线程不同（含尚未确定）时核实一次
        if (io != previous && (previous != null || io != entry.outputIo)) handler.post { verifyOutput(session) }
        true
    }

    fun activeSessions(): Set<Int> = synchronized(lock) { sessions.keys.toSet() }

    fun hasOtherPlayback(except: Int? = null): Boolean = playingSessions.any { it != except } || unresolvedClients.isNotEmpty()

    fun status(): String = synchronized(lock) {
        "sessions=[${sessions.values.joinToString(",") { "${it.uid}/${it.id}/io:${it.io ?: "pending"}/${it.channel ?: "unknown"}/${it.delayUs}us" }}] " +
            "attach_failed=[${failed.keys.joinToString(",")}] " +
            "local_muted=$outputMuted " +
            "session_lookup_pending=[${unresolvedClients.joinToString(",") { "${it.first}/${it.second}" }}]"
    }

    fun read(): ByteArray? {
        checkAlive()
        val data = readTap(socket)
        checkAlive()
        return data
    }

    private fun checkAlive() {
        if (factory?.isBinderAlive != true) deathReason = deathReason ?: "HAL effect factory is dead"
        deathReason?.let { error(it) }
    }

    private fun release(session: Session) {
        if (deathReason == null && factory?.isBinderAlive == true) {
            if (shouldMute(session.id)) runCatching { setInteger.invoke(session.effect, 2, 0) }
            try { session.effect.setEnabled(false) } finally { session.effect.release() }
        }
    }

    private companion object {
        const val VOLUME_DISPATCHER = "android.media.audiopolicy.IAudioVolumeChangeDispatcher"
        /** AudioPlaybackConfiguration.MUTED_BY_CLIENT_VOLUME | MUTED_BY_VOLUME_SHAPER */
        const val CLIENT_MUTED = (1 shl 4) or (1 shl 5)
    }

    fun close() {
        closed = true
        healthThread?.interrupt()
        if (::handler.isInitialized) {
            manager.unregisterAudioPlaybackCallback(callback)
            manager.unregisterAudioDeviceCallback(devices)
        }
        volumeService?.let { service ->
            runCatching {
                service.javaClass.getMethod("unregisterAudioVolumeCallback", Class.forName(VOLUME_DISPATCHER)).invoke(service,
                    Class.forName("$VOLUME_DISPATCHER\$Stub").getMethod("asInterface", IBinder::class.java).invoke(null, volumeChanges))
            }
        }
        volumeService = null
        callbacks.quitSafely()
        synchronized(lock) {
            for (session in sessions.values) runCatching { release(session) }
                .onFailure { println("ERROR release_effect session=${session.id} error=$it") }
            sessions.clear()
        }
        runCatching { factory?.unlinkToDeath(deathRecipient, 0) }
        factory = null
        closeTap(socket)
        socket = -1
        joinThread(healthThread); joinThread(callbacks)
    }
}
