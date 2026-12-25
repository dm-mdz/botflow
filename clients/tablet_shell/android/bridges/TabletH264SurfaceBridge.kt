package dev.botflow.tabletshell.bridges

import android.app.Activity
import android.media.MediaCodec
import android.media.MediaFormat
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.widget.FrameLayout
import org.json.JSONObject
import java.io.DataInputStream
import java.io.OutputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.net.URL
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Android tablet native H.264 hardware decoder surface overlay (`MediaCodec` + `SurfaceView`)
 * reading `:41689` (`bf-media/1`) Annex-B frames.
 * Fails honestly (`false`, keeping `SurfaceView` unattached/hidden) whenever primary endpoint,
 * token, or `:41689` stream connection is unavailable so WebView 2D canvas fallback stays visible.
 */
class TabletH264SurfaceBridge(
  private val activity: Activity,
  private val secureStorage: TabletSecureStorageBridge,
) {
  companion object {
    const val MEDIA_CHANNEL_PORT = 41689
    const val MEDIA_SUBPROTOCOL = "bf-media/1"
    const val MIME_AVC = MediaFormat.MIMETYPE_VIDEO_AVC
    private const val CONNECT_TIMEOUT_MS = 2500
  }

  private var container: FrameLayout? = null
  private var surfaceView: SurfaceView? = null
  private var codec: MediaCodec? = null
  private var mediaSocket: Socket? = null
  private var readerThread: Thread? = null
  private val active = AtomicBoolean(false)
  private var attachedDeviceId: String? = null
  private var targetWidth = 1280
  private var targetHeight = 720

  fun attachContainer(root: FrameLayout) {
    container = root
  }

  /**
   * Validates paired primary endpoint + token and connects to `:41689` (`bf-media/1`).
   * Keeps `SurfaceView` invisible (`View.GONE`) until the first decoded frame is rendered,
   * and returns `false` without adding any opaque overlay if connection cannot start.
   */
  fun attach(targetDeviceId: String, x: Int, y: Int, width: Int, height: Int): Boolean {
    val trimmed = targetDeviceId.trim()
    val root = container ?: return false
    if (trimmed.isEmpty()) return false

    val endpoint = resolvePrimaryMediaEndpoint() ?: return false
    detach()

    val socket = runCatching {
      Socket().apply {
        connect(InetSocketAddress(endpoint.first, MEDIA_CHANNEL_PORT), CONNECT_TIMEOUT_MS)
        soTimeout = 5000
      }
    }.getOrNull() ?: return false

    // Send `bf-media/1` framing header (target_device_id + bearer token) before mounting surface.
    val handshakeOk = runCatching {
      val out: OutputStream = socket.getOutputStream()
      val header = "BF-MEDIA/1 $trimmed ${endpoint.second}\n".toByteArray(Charsets.UTF_8)
      out.write(header)
      out.flush()
      true
    }.getOrDefault(false)
    if (!handshakeOk) {
      runCatching { socket.close() }
      return false
    }

    mediaSocket = socket
    attachedDeviceId = trimmed
    targetWidth = width.coerceAtLeast(640)
    targetHeight = height.coerceAtLeast(360)
    active.set(true)

    activity.runOnUiThread {
      if (!active.get()) return@runOnUiThread
      val sv = SurfaceView(activity).apply {
        visibility = View.GONE
      }
      val lp = FrameLayout.LayoutParams(width.coerceAtLeast(1), height.coerceAtLeast(1)).apply {
        leftMargin = x
        topMargin = y
      }
      sv.holder.addCallback(object : SurfaceHolder.Callback {
        override fun surfaceCreated(holder: SurfaceHolder) {
          if (initDecoder(holder, targetWidth, targetHeight)) {
            startStreamReader(socket, sv)
          } else {
            detach()
          }
        }

        override fun surfaceChanged(holder: SurfaceHolder, format: Int, w: Int, h: Int) {}

        override fun surfaceDestroyed(holder: SurfaceHolder) {
          releaseCodec()
        }
      })
      root.addView(sv, lp)
      surfaceView = sv
    }
    return true
  }

  fun updateBounds(x: Int, y: Int, width: Int, height: Int) {
    activity.runOnUiThread {
      val sv = surfaceView ?: return@runOnUiThread
      val lp = (sv.layoutParams as? FrameLayout.LayoutParams) ?: FrameLayout.LayoutParams(width, height)
      lp.width = width.coerceAtLeast(1)
      lp.height = height.coerceAtLeast(1)
      lp.leftMargin = x
      lp.topMargin = y
      sv.layoutParams = lp
    }
  }

  fun detach() {
    active.set(false)
    attachedDeviceId = null
    runCatching { mediaSocket?.close() }
    mediaSocket = null
    runCatching { readerThread?.join(200) }
    readerThread = null
    releaseCodec()
    activity.runOnUiThread {
      val sv = surfaceView ?: return@runOnUiThread
      sv.visibility = View.GONE
      container?.removeView(sv)
      surfaceView = null
    }
  }

  private fun resolvePrimaryMediaEndpoint(): Pair<String, String>? {
    val rawMeta = secureStorage.readString("bf_paired_primary_v1") ?: return null
    val token = secureStorage.readString("bf_auth_token")?.trim().orEmpty()
    if (token.isEmpty()) return null
    val host = runCatching {
      val apiBase = JSONObject(rawMeta).optString("apiBaseUrl", "")
      URL(apiBase).host
    }.getOrNull()?.trim().orEmpty()
    if (host.isEmpty()) return null
    return Pair(host, token)
  }

  private fun initDecoder(holder: SurfaceHolder, width: Int, height: Int): Boolean {
    releaseCodec()
    return runCatching {
      val format = MediaFormat.createVideoFormat(MIME_AVC, width, height)
      val decoder = MediaCodec.createDecoderByType(MIME_AVC)
      decoder.configure(format, holder.surface, null, 0)
      decoder.start()
      codec = decoder
      true
    }.getOrDefault(false)
  }

  private fun startStreamReader(socket: Socket, sv: SurfaceView) {
    readerThread = Thread {
      val info = MediaCodec.BufferInfo()
      var revealed = false
      try {
        val input = DataInputStream(socket.getInputStream())
        while (active.get()) {
          val frameLen = input.readInt()
          if (frameLen <= 0 || frameLen > 8 * 1024 * 1024) break
          val nalu = ByteArray(frameLen)
          input.readFully(nalu)
          val decoder = codec ?: break
          val inIdx = decoder.dequeueInputBuffer(10_000)
          if (inIdx >= 0) {
            val buf = decoder.getInputBuffer(inIdx)
            buf?.clear()
            buf?.put(nalu)
            decoder.queueInputBuffer(inIdx, 0, nalu.size, System.nanoTime() / 1000L, 0)
          }
          val outIdx = decoder.dequeueOutputBuffer(info, 10_000)
          if (outIdx >= 0) {
            decoder.releaseOutputBuffer(outIdx, true)
            if (!revealed) {
              revealed = true
              activity.runOnUiThread {
                if (active.get()) sv.visibility = View.VISIBLE
              }
            }
          }
        }
      } catch (_: Exception) {
        // Stream terminated or failed: detach overlay so 2D canvas fallback stays visible.
      } finally {
        if (active.get()) detach()
      }
    }.apply {
      name = "bf-tablet-h264-reader"
      start()
    }
  }

  private fun releaseCodec() {
    val activeCodec = codec ?: return
    codec = null
    runCatching { activeCodec.stop() }
    runCatching { activeCodec.release() }
  }
}
