package dev.botflow.portable.plugins

import android.Manifest
import android.app.Activity
import android.app.Dialog
import android.content.pm.PackageManager
import android.graphics.Color
import android.view.Gravity
import android.view.ViewGroup
import android.widget.Button
import android.widget.FrameLayout
import android.widget.TextView
import androidx.camera.core.CameraSelector
import androidx.camera.core.ImageAnalysis
import androidx.camera.core.ImageProxy
import androidx.camera.core.Preview
import androidx.camera.lifecycle.ProcessCameraProvider
import androidx.camera.view.PreviewView
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat
import androidx.lifecycle.LifecycleOwner
import com.google.zxing.BarcodeFormat
import com.google.zxing.BinaryBitmap
import com.google.zxing.DecodeHintType
import com.google.zxing.MultiFormatReader
import com.google.zxing.NotFoundException
import com.google.zxing.PlanarYUVLuminanceSource
import com.google.zxing.common.HybridBinarizer
import io.flutter.embedding.engine.plugins.FlutterPlugin
import io.flutter.embedding.engine.plugins.activity.ActivityAware
import io.flutter.embedding.engine.plugins.activity.ActivityPluginBinding
import io.flutter.plugin.common.MethodCall
import io.flutter.plugin.common.MethodChannel
import io.flutter.plugin.common.PluginRegistry
import java.util.EnumMap
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Native QR code scanner channel (`botflow.native/qr_scanner`).
 *
 * Uses 100% open-source CameraX + ZXing (`com.google.zxing:core`).
 * Aligns with `clients/portable/lib/plat/qr_scanner_channel.dart`:
 *   - Method: `scanQrCode()` -> `String?` (`null` on user cancel)
 *   - Error:  `ERR_PERM_DENIED` when camera permission is denied
 */
class QrScannerPlugin :
    FlutterPlugin,
    MethodChannel.MethodCallHandler,
    ActivityAware,
    PluginRegistry.RequestPermissionsResultListener {

    companion object {
        const val CHANNEL_NAME = "botflow.native/qr_scanner"
        private const val METHOD_SCAN_QR_CODE = "scanQrCode"
        private const val ERR_PERM_DENIED = "ERR_PERM_DENIED"
        private const val ERR_NO_ACTIVITY = "ERR_NO_ACTIVITY"
        private const val ERR_SCAN_IN_PROGRESS = "ERR_SCAN_IN_PROGRESS"
        private const val ERR_CAMERA_INIT = "ERR_CAMERA_INIT"
        private const val CAMERA_PERM_REQUEST_CODE = 0xBF11
    }

    private var channel: MethodChannel? = null
    private var activityBinding: ActivityPluginBinding? = null
    private var activity: Activity? = null

    private var pendingResult: MethodChannel.Result? = null
    private var activeDialog: Dialog? = null
    private var cameraProvider: ProcessCameraProvider? = null
    private var analysisExecutor: ExecutorService? = null
    private val scanFinished = AtomicBoolean(false)

    private val qrReader: MultiFormatReader by lazy {
        MultiFormatReader().apply {
            val hints = EnumMap<DecodeHintType, Any>(DecodeHintType::class.java)
            hints[DecodeHintType.POSSIBLE_FORMATS] = listOf(BarcodeFormat.QR_CODE)
            hints[DecodeHintType.TRY_HARDER] = true
            setHints(hints)
        }
    }

    override fun onAttachedToEngine(binding: FlutterPlugin.FlutterPluginBinding) {
        channel = MethodChannel(binding.binaryMessenger, CHANNEL_NAME).also {
            it.setMethodCallHandler(this)
        }
    }

    override fun onDetachedFromEngine(binding: FlutterPlugin.FlutterPluginBinding) {
        cleanupScanner(deliverCancel = true)
        channel?.setMethodCallHandler(null)
        channel = null
    }

    override fun onAttachedToActivity(binding: ActivityPluginBinding) {
        activityBinding = binding
        activity = binding.activity
        binding.addRequestPermissionsResultListener(this)
    }

    override fun onDetachedFromActivityForConfigChanges() {
        detachActivity(cancelScan = false)
    }

    override fun onReattachedToActivityForConfigChanges(binding: ActivityPluginBinding) {
        onAttachedToActivity(binding)
    }

    override fun onDetachedFromActivity() {
        detachActivity(cancelScan = true)
    }

    private fun detachActivity(cancelScan: Boolean) {
        activityBinding?.removeRequestPermissionsResultListener(this)
        activityBinding = null
        if (cancelScan) {
            cleanupScanner(deliverCancel = true)
        }
        activity = null
    }

    override fun onMethodCall(call: MethodCall, result: MethodChannel.Result) {
        if (call.method != METHOD_SCAN_QR_CODE) {
            result.notImplemented()
            return
        }
        val act = activity
        if (act == null || act.isFinishing || act.isDestroyed) {
            result.error(ERR_NO_ACTIVITY, "无法启动扫码：当前无可用界面", null)
            return
        }
        if (pendingResult != null) {
            result.error(ERR_SCAN_IN_PROGRESS, "扫码窗口已打开，请先完成当前扫码", null)
            return
        }

        pendingResult = result
        scanFinished.set(false)

        val hasPermission = ContextCompat.checkSelfPermission(
            act,
            Manifest.permission.CAMERA
        ) == PackageManager.PERMISSION_GRANTED

        if (hasPermission) {
            launchCameraScanner(act)
        } else {
            ActivityCompat.requestPermissions(
                act,
                arrayOf(Manifest.permission.CAMERA),
                CAMERA_PERM_REQUEST_CODE
            )
        }
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<out String>,
        grantResults: IntArray
    ): Boolean {
        if (requestCode != CAMERA_PERM_REQUEST_CODE) {
            return false
        }
        val granted = grantResults.isNotEmpty() &&
            grantResults[0] == PackageManager.PERMISSION_GRANTED
        val act = activity
        if (granted && act != null && !act.isFinishing && !act.isDestroyed) {
            launchCameraScanner(act)
        } else {
            deliverError(ERR_PERM_DENIED, "未授予相机权限")
        }
        return true
    }

    private fun launchCameraScanner(act: Activity) {
        val lifecycleOwner = act as? LifecycleOwner
        if (lifecycleOwner == null) {
            deliverError(ERR_CAMERA_INIT, "当前 Activity 未实现 LifecycleOwner，无法绑定 CameraX")
            return
        }

        act.runOnUiThread {
            val previewView = PreviewView(act).apply {
                layoutParams = FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT
                )
            }

            val hintLabel = TextView(act).apply {
                text = "将电脑端配对二维码置于取景框内"
                setTextColor(Color.WHITE)
                textSize = 15f
                gravity = Gravity.CENTER
                setPadding(32, 24, 32, 24)
                setBackgroundColor(Color.argb(150, 0, 0, 0))
                layoutParams = FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    Gravity.TOP
                )
            }

            val cancelButton = Button(act).apply {
                text = "取消"
                setOnClickListener { cleanupScanner(deliverCancel = true) }
                layoutParams = FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL
                ).apply {
                    bottomMargin = 64
                }
            }

            val root = FrameLayout(act).apply {
                setBackgroundColor(Color.BLACK)
                addView(previewView)
                addView(hintLabel)
                addView(cancelButton)
            }

            val dialog = Dialog(act, android.R.style.Theme_Black_NoTitleBar_Fullscreen).apply {
                setContentView(root)
                setCancelable(true)
                setOnCancelListener { cleanupScanner(deliverCancel = true) }
                show()
            }
            activeDialog = dialog

            val providerFuture = ProcessCameraProvider.getInstance(act)
            providerFuture.addListener(
                {
                    try {
                        val provider = providerFuture.get()
                        cameraProvider = provider

                        val preview = Preview.Builder().build().also {
                            it.setSurfaceProvider(previewView.surfaceProvider)
                        }

                        val executor = Executors.newSingleThreadExecutor().also {
                            analysisExecutor = it
                        }

                        val analysis = ImageAnalysis.Builder()
                            .setBackpressureStrategy(ImageAnalysis.STRATEGY_KEEP_ONLY_LATEST)
                            .setOutputImageFormat(ImageAnalysis.OUTPUT_IMAGE_FORMAT_YUV_420_888)
                            .build()

                        analysis.setAnalyzer(executor) { imageProxy ->
                            analyzeFrame(act, imageProxy)
                        }

                        val selector = if (provider.hasCamera(CameraSelector.DEFAULT_BACK_CAMERA)) {
                            CameraSelector.DEFAULT_BACK_CAMERA
                        } else {
                            CameraSelector.DEFAULT_FRONT_CAMERA
                        }

                        provider.unbindAll()
                        provider.bindToLifecycle(lifecycleOwner, selector, preview, analysis)
                    } catch (e: Exception) {
                        deliverError(ERR_CAMERA_INIT, "相机初始化失败: ${e.message ?: "unknown"}")
                    }
                },
                ContextCompat.getMainExecutor(act)
            )
        }
    }

    private fun analyzeFrame(act: Activity, imageProxy: ImageProxy) {
        try {
            if (scanFinished.get()) {
                return
            }
            val yPlane = imageProxy.planes.firstOrNull() ?: return
            val width = imageProxy.width
            val height = imageProxy.height
            if (width <= 0 || height <= 0) {
                return
            }

            val lumaData = extractCompactLuma(
                buffer = yPlane.buffer,
                width = width,
                height = height,
                rowStride = yPlane.rowStride,
                pixelStride = yPlane.pixelStride
            )

            val source = PlanarYUVLuminanceSource(
                lumaData,
                width,
                height,
                0,
                0,
                width,
                height,
                false
            )
            val bitmap = BinaryBitmap(HybridBinarizer(source))
            val decoded = try {
                qrReader.decodeWithState(bitmap)
            } catch (_: NotFoundException) {
                null
            } finally {
                qrReader.reset()
            }

            val rawText = decoded?.text
            if (!rawText.isNullOrEmpty() && scanFinished.compareAndSet(false, true)) {
                act.runOnUiThread {
                    val res = pendingResult
                    pendingResult = null
                    releaseCameraAndDialog()
                    res?.success(rawText)
                }
            }
        } catch (_: Exception) {
            // Ignore malformed single frame; continue scanning next frame.
        } finally {
            imageProxy.close()
        }
    }

    private fun extractCompactLuma(
        buffer: java.nio.ByteBuffer,
        width: Int,
        height: Int,
        rowStride: Int,
        pixelStride: Int
    ): ByteArray {
        val dup = buffer.duplicate()
        dup.rewind()
        val out = ByteArray(width * height)
        if (pixelStride == 1 && rowStride == width) {
            dup.get(out, 0, out.size)
            return out
        }
        val rowBuf = ByteArray(rowStride)
        var dstPos = 0
        for (y in 0 until height) {
            val remaining = dup.remaining()
            if (remaining <= 0) break
            val toRead = minOf(rowStride, remaining)
            dup.get(rowBuf, 0, toRead)
            if (pixelStride == 1) {
                System.arraycopy(rowBuf, 0, out, dstPos, minOf(width, toRead))
                dstPos += width
            } else {
                var col = 0
                while (col < width && col * pixelStride < toRead) {
                    out[dstPos++] = rowBuf[col * pixelStride]
                    col++
                }
            }
        }
        return out
    }

    private fun deliverError(code: String, message: String) {
        if (!scanFinished.compareAndSet(false, true)) {
            return
        }
        val act = activity
        val runBlock = {
            val res = pendingResult
            pendingResult = null
            releaseCameraAndDialog()
            res?.error(code, message, null)
        }
        if (act != null) {
            act.runOnUiThread(runBlock)
        } else {
            runBlock()
        }
    }

    private fun cleanupScanner(deliverCancel: Boolean) {
        val shouldDeliver = deliverCancel && scanFinished.compareAndSet(false, true)
        val res = if (shouldDeliver) {
            pendingResult.also { pendingResult = null }
        } else {
            null
        }
        val act = activity
        val teardown = {
            releaseCameraAndDialog()
            res?.success(null)
        }
        if (act != null) {
            act.runOnUiThread(teardown)
        } else {
            teardown()
        }
    }

    private fun releaseCameraAndDialog() {
        try {
            cameraProvider?.unbindAll()
        } catch (_: Exception) {
            // Ignore teardown exceptions.
        }
        cameraProvider = null

        analysisExecutor?.shutdownNow()
        analysisExecutor = null

        try {
            activeDialog?.dismiss()
        } catch (_: Exception) {
            // Ignore dialog dismiss exceptions.
        }
        activeDialog = null
    }
}
