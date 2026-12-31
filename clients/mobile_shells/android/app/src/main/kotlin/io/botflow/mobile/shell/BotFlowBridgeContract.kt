package io.botflow.mobile.shell

import org.json.JSONObject
import java.net.URL
import java.util.Base64

/**
 * Pure JVM-testable security & protocol contract for the Android Unified Thin Native Shell,
 * aligned 100% with sealed `S3_LLD_TRAIN2_0D_3SHELL_POC_AND_1TO1.md` (`R1225-090022-2`)
 * and QA R1->R2 (`R1225-093200` R-3 / R-5c).
 */
object BotFlowBridgeContract {
    const val APP_HOST = "appassets.androidplatform.net"
    const val APP_ORIGIN = "http://$APP_HOST"
    const val APP_PREFIX = "$APP_ORIGIN/desktop_ui/"
    const val ROLE_TIER = 1
    const val DEFAULT_HTTP_PORT = 41689
    const val DISCOVERY_UDP_PORT = 45889
    const val MEDIA_CHANNEL_PORT = 41689
    const val DEV_CLUSTER_ENROLL_LINK_ID = 6421
    const val MAX_DOWNLOAD_BYTES = 50L * 1024L * 1024L
    const val MAX_INLINE_BYTES = 16L * 1024L * 1024L
    const val IME_RESIZE_MODE_ADJUST_NOTHING = "adjustNothing"
    const val DELIVERY_TARGET_PRIMARY_HTTP = "primary_http"
    const val DELIVERY_TARGET_INLINE_BASE64 = "inline_base64"
    const val ERR_ATTACH_REMOTE_LIMIT_16M = "BF_ATTACH_REMOTE_LIMIT_16M"
    const val OPAQUE_BG_DARK = 0xFF0A0A0B.toInt()
    const val OPAQUE_BG_LIGHT = 0xFFF5F5F7.toInt()
    const val TRANSPARENT_BG = 0x00000000

    val ALLOWED_SECURE_KEYS: Set<String> = setOf(
        "bf_paired_primary_v1",
        "bf_tablet_device_id",
        "bf_auth_token",
        "bf_accounts_vault_v2",
    )

    val ALLOWED_HAPTIC_STYLES: Set<String> = setOf(
        "light",
        "medium",
        "heavy",
        "soft",
        "rigid",
        "selection",
        "success",
        "warning",
        "error",
    )

    val ALLOWED_PREVIEW_PRESENTATIONS: Set<String> = setOf(
        "sheet",
        "split",
        "modal",
    )

    val ALLOWED_REMOTE_INPUT_MODES: Set<String> = setOf(
        "human_exclusive",
        "shared_yield",
        "view_only",
    )

    val SUPPORTED_METHODS: Set<String> = setOf(
        "pair.primary",
        "pair.login",
        "pair.discover_lan",
        "rpc.http",
        "secure_storage.get",
        "secure_storage.set",
        "mic.start",
        "mic.stop",
        "h264.attach",
        "h264.update_bounds",
        "h264.detach",
        "host.set_window_theme",
        "host.clipboard_write",
        "host.open_external",
        "host.download_file",
        "host.haptic",
        "host.haptic_impact",
        "preview.open",
        "preview.close",
        "preview.verify_isolation",
        "remote_desk.open",
        "remote_desk.update_bounds",
        "remote_desk.set_input_mode",
        "remote_desk.set_audio",
        "remote_desk.release_all",
        "remote_desk.close",
        "qr.scan",
        "media.pickAndUpload",
        "system.share",
        "notif.local",
        "system.networkType",
        "lifecycle.state",
    )

    private val SHA256_HEX_RE = Regex("^[0-9a-f]{64}$")
    private val SIG128_HEX_RE = Regex("^[0-9a-fA-F]{128}$")
    private val SCHEME_PREFIX_RE = Regex("^([a-zA-Z][a-zA-Z0-9+.-]*):")
    private val META_CSP_RE = Regex(
        """<meta\s+http-equiv\s*=\s*["']Content-Security-Policy["'][^>]*>""",
        setOf(RegexOption.IGNORE_CASE, RegexOption.DOT_MATCHES_ALL),
    )
    private val FORBIDDEN_CONTROL_ONLY_BODY_RE = Regex(
        """(?i)("method"\s*:\s*"(?:tool\.cu\.lease\.release|tool\.browser\.autofill)"|"(?:code|rpc|link_id|linkId|rpc_id|rpcId)"\s*:\s*"?(?:5665|5652)"?\b)""",
    )
    private val FORBIDDEN_CONTROL_ONLY_URL_RE = Regex(
        """(?i)(?:/(?:5665|5652)(?:\b|[/?#])|tool\.cu\.lease\.release|tool\.browser\.autofill)""",
    )

    private const val MOBILE_CSP_ANDROID_BASE =
        "default-src 'self' http://appassets.androidplatform.net botflow:; " +
            "script-src 'self' http://appassets.androidplatform.net; " +
            "worker-src 'self' http://appassets.androidplatform.net blob:; " +
            "style-src 'self' http://appassets.androidplatform.net 'unsafe-inline'; " +
            "img-src 'self' http://appassets.androidplatform.net botflow: data: blob: http: https:; " +
            "media-src 'self' http://appassets.androidplatform.net botflow: data: blob: http: https:; " +
            "connect-src 'self' http://appassets.androidplatform.net botflow: http: https: ws: wss:; " +
            "frame-src 'self' bfplugin: http: https:; " +
            "font-src 'self' http://appassets.androidplatform.net botflow: data:; " +
            "object-src 'none'; base-uri 'self';"

    /**
     * Scopes AndroidX `WebViewAssetLoader` stripped paths (`""`, `"index.html"`, `"assets/app.js"`)
     * strictly inside `assets/desktop_ui/` while failing closed on path traversal (`..`),
     * backslashes (`\`), or ASCII control characters.
     */
    fun resolveDesktopUiAssetPath(relativePath: String?): String? {
        val raw = relativePath ?: return null
        if (raw.any { it.code < 0x20 || it.code == 0x7F || it == '\\' }) {
            return null
        }
        val noQuery = raw.substringBefore('?').substringBefore('#')
        val trimmed = noQuery.trimStart('/')
        val normalized = if (trimmed.isEmpty() || trimmed.endsWith("/")) {
            "${trimmed}index.html"
        } else {
            trimmed
        }
        if (normalized.contains("..")) {
            return null
        }
        val segments = normalized.split('/')
        if (segments.any { it.isEmpty() || it == "." || it == ".." }) {
            return null
        }
        return "desktop_ui/$normalized"
    }

    fun mobileCspHeader(allowInlineScript: Boolean = false): String {
        return if (allowInlineScript) {
            MOBILE_CSP_ANDROID_BASE.replace(
                "script-src 'self' http://appassets.androidplatform.net;",
                "script-src 'self' http://appassets.androidplatform.net 'unsafe-inline';",
            )
        } else {
            MOBILE_CSP_ANDROID_BASE
        }
    }

    /**
     * Rewrites Electron's loopback-only `<meta http-equiv="Content-Security-Policy" ...>` in
     * bundled `desktop_ui/index.html` to allow mobile LAN `http:`/`https:`/`ws:`/`wss:` origins
     * (matching iOS `MobileSchemeHandler.swift`) and ensures `viewport-fit=cover`.
     */
    fun rewriteHtmlForMobileCsp(html: String, allowInlineScript: Boolean = false): String {
        val csp = mobileCspHeader(allowInlineScript)
        val replacement = """<meta http-equiv="Content-Security-Policy" content="$csp" />"""
        var out = META_CSP_RE.replace(html) { replacement }
        if (!out.contains("viewport-fit=cover", ignoreCase = true)) {
            out = out.replace(
                "width=device-width, initial-scale=1.0",
                "width=device-width, initial-scale=1.0, viewport-fit=cover",
            )
        }
        return out
    }

    data class PreviewUrlDecision(
        val allowed: Boolean,
        val rejectedScheme: String? = null,
    )

    data class DecodedHttpBody(
        val bytes: ByteArray,
        val text: String,
        val invalidBase64: Boolean = false,
    )

    data class ParsedHostPort(
        val scheme: String,
        val host: String,
        val port: Int,
    )

    data class ParsedPairingQrUri(
        val qrUri: String,
        val host: String,
        val port: Int,
        val spkiFingerprint: String,
        val accountHint: String,
        val expiresAtMs: Long,
    )

    fun parsePairingQrUri(rawQr: String?): ParsedPairingQrUri? {
        val trimmed = rawQr?.trim().orEmpty()
        if (trimmed.isEmpty() || trimmed.startsWith("{")) return null
        val qIdx = trimmed.indexOf('?')
        if (qIdx <= 0 || qIdx >= trimmed.length - 1) return null
        val head = trimmed.substring(0, qIdx).lowercase()
        val isSupported = head == "botflow://account-pair" ||
            head == "botflow://enroll/v1" ||
            head == "enroll/v1"
        if (!isSupported) return null

        val query = HashMap<String, String>()
        for (pair in trimmed.substring(qIdx + 1).split('&')) {
            val eq = pair.indexOf('=')
            if (eq <= 0) continue
            val k = java.net.URLDecoder.decode(pair.substring(0, eq), "UTF-8")
            val v = java.net.URLDecoder.decode(pair.substring(eq + 1), "UTF-8")
            query[k] = v
        }
        val sig = query["sig"]?.trim().orEmpty()
        if (!SIG128_HEX_RE.matches(sig)) return null

        fun parseEpochMs(s: String?): Long {
            val v = s?.trim()?.toLongOrNull() ?: return 0L
            if (v <= 0L) return 0L
            return if (v < 100_000_000_000L) v * 1000L else v
        }
        val expMs = parseEpochMs(query["exp"])
        val tsMs = parseEpochMs(query["ts"] ?: query["iat"])
        val effectiveExp = if (expMs > 0L) expMs else if (tsMs > 0L) tsMs + 300_000L else 0L
        if (effectiveExp <= 0L) return null

        val host = (query["host"] ?: query["ep"]).orEmpty().trim()
        val port = query["port"]?.trim()?.toIntOrNull()?.takeIf { it in 1..65535 } ?: 0
        val spki = query["spki"].orEmpty().trim().lowercase()
        val acct = (query["account"] ?: query["acct"] ?: query["account_id"]).orEmpty().trim()
        return ParsedPairingQrUri(trimmed, host, port, spki, acct, effectiveExp)
    }

    /**
     * Strict fail-closed `qr.scan` payload validator (`v3:201` B1):
     * enforces supported pairing URI, 128-hex Ed25519 signature, and `<= 300s` expiry.
     */
    fun validateQrPayloadStrict(rawQr: String?, nowMs: Long = System.currentTimeMillis()): JSONObject {
        val trimmed = rawQr?.trim().orEmpty()
        if (trimmed.isEmpty()) {
            return JSONObject().put("ok", false).put("error", "qr_invalid_format")
        }
        val parsed = parsePairingQrUri(trimmed)
        if (parsed == null) {
            val lower = trimmed.lowercase()
            val hasValidRoute = lower.startsWith("botflow://account-pair?") ||
                lower.startsWith("botflow://enroll/v1?") ||
                lower.startsWith("enroll/v1?")
            val err = if (hasValidRoute) "qr_invalid_signature" else "qr_invalid_format"
            return JSONObject().put("ok", false).put("error", err)
        }
        val remaining = parsed.expiresAtMs - nowMs
        if (remaining <= 0L || remaining > 300_000L) {
            return JSONObject().put("ok", false).put("error", "qr_expired")
        }
        return JSONObject()
            .put("ok", true)
            .put("payload", parsed.qrUri)
            .put("expiresAtMs", parsed.expiresAtMs)
            .put("accountHint", parsed.accountHint)
    }

    fun isTrustedAppUrl(url: String?): Boolean {
        if (url.isNullOrBlank()) return false
        return url.startsWith(APP_PREFIX)
    }

    /**
     * Extracts C11 `dev.cluster.enroll` (`6421`) session token: prefers `result.session_token`,
     * falls back to legacy `result.auth_token`, then top-level `session_token`.
     */
    fun extractEnrollSessionToken(parsedResp: JSONObject?): String {
        if (parsedResp == null) return ""
        val result = parsedResp.optJSONObject("result")
        val fromResultSession = result?.optString("session_token", "")?.trim().orEmpty()
        if (fromResultSession.isNotEmpty()) return fromResultSession
        val fromResultAuth = result?.optString("auth_token", "")?.trim().orEmpty()
        if (fromResultAuth.isNotEmpty()) return fromResultAuth
        return parsedResp.optString("session_token", "").trim()
    }

    fun isAllowedSecureKey(key: String?): Boolean {
        return key != null && ALLOWED_SECURE_KEYS.contains(key)
    }

    fun isValidSpkiSha256(fingerprint: String?): Boolean {
        if (fingerprint.isNullOrBlank()) return false
        return SHA256_HEX_RE.matches(fingerprint.trim().lowercase())
    }

    fun extractUrlScheme(rawUrl: String?): String? {
        if (rawUrl.isNullOrBlank()) return null
        val match = SCHEME_PREFIX_RE.find(rawUrl.trim()) ?: return null
        return match.groupValues[1].lowercase()
    }

    fun isSafeHttpUrl(rawUrl: String?): Boolean {
        if (rawUrl.isNullOrBlank()) return false
        val trimmed = rawUrl.trim()
        val scheme = extractUrlScheme(trimmed) ?: return false
        if (scheme != "http" && scheme != "https") return false
        val parsed = runCatching { URL(trimmed) }.getOrNull() ?: return false
        return !parsed.host.isNullOrBlank()
    }

    fun validatePreviewUrl(rawUrl: String?): PreviewUrlDecision {
        if (isSafeHttpUrl(rawUrl)) {
            return PreviewUrlDecision(allowed = true, rejectedScheme = null)
        }
        val scheme = extractUrlScheme(rawUrl) ?: "invalid"
        return PreviewUrlDecision(allowed = false, rejectedScheme = scheme)
    }

    fun normalizePreviewPresentation(raw: String?): String {
        val candidate = raw?.trim()?.lowercase().orEmpty()
        return if (ALLOWED_PREVIEW_PRESENTATIONS.contains(candidate)) candidate else "sheet"
    }

    fun buildPreviewIsolationJson(
        bfHostUndefined: Boolean,
        nonPersistentStore: Boolean,
        bridgeAbsent: Boolean,
        rejectedScheme: String? = null,
    ): JSONObject {
        val ok = bfHostUndefined && nonPersistentStore && bridgeAbsent
        val obj = JSONObject()
            .put("ok", ok)
            .put("bfHostUndefined", bfHostUndefined)
            .put("nonPersistentStore", nonPersistentStore)
            .put("bridgeAbsent", bridgeAbsent)
        if (!rejectedScheme.isNullOrBlank()) {
            obj.put("rejectedScheme", rejectedScheme)
        }
        return obj
    }

    /**
     * Fail-closed Z2 runtime isolation evaluator:
     * - Unmounted Z2, missing/malformed JS probe, defined `window.bfHost`, leaked native bridge,
     *   or non-ephemeral settings all fail closed (`ok == false`).
     */
    fun evaluatePreviewIsolation(
        mounted: Boolean,
        nonPersistentStore: Boolean,
        bridgeRegistered: Boolean,
        rawJsProbe: String?,
        rejectedScheme: String? = null,
    ): JSONObject {
        if (!mounted) {
            return buildPreviewIsolationJson(
                bfHostUndefined = false,
                nonPersistentStore = false,
                bridgeAbsent = false,
                rejectedScheme = rejectedScheme,
            )
        }
        val (bfHostUndefined, probedBridgeAbsent) = parsePreviewIsolationProbe(rawJsProbe)
        val bridgeAbsent = !bridgeRegistered && probedBridgeAbsent
        return buildPreviewIsolationJson(
            bfHostUndefined = bfHostUndefined,
            nonPersistentStore = nonPersistentStore,
            bridgeAbsent = bridgeAbsent,
            rejectedScheme = rejectedScheme,
        )
    }

    fun parsePreviewIsolationProbe(rawJsProbe: String?): Pair<Boolean, Boolean> {
        val trimmed = rawJsProbe?.trim().orEmpty()
        if (trimmed.isEmpty() || trimmed == "null") return Pair(false, false)
        val jsonText = if (trimmed.startsWith("\"") && trimmed.endsWith("\"")) {
            runCatching { JSONObject("{\"v\":$trimmed}").getString("v") }.getOrNull().orEmpty()
        } else {
            trimmed
        }
        if (jsonText.isEmpty()) return Pair(false, false)
        return runCatching {
            val parsed = JSONObject(jsonText)
            Pair(parsed.optBoolean("bf", false), parsed.optBoolean("bridgeAbsent", false))
        }.getOrDefault(Pair(false, false))
    }

    fun isSameCoreHost(targetUrl: String?, pairedApiBaseUrl: String?): Boolean {
        if (!isSafeHttpUrl(targetUrl) || !isSafeHttpUrl(pairedApiBaseUrl)) return false
        val target = URL(targetUrl!!.trim())
        val paired = URL(pairedApiBaseUrl!!.trim())
        val targetPort = if (target.port > 0) target.port else target.defaultPort
        val pairedPort = if (paired.port > 0) paired.port else paired.defaultPort
        return target.protocol.equals(paired.protocol, ignoreCase = true) &&
            target.host.equals(paired.host, ignoreCase = true) &&
            targetPort == pairedPort
    }

    /**
     * Resolves canonical `rpc.http` request payload (`bodyBase64` -> `bodyText` -> `body`).
     * Decodes Base64 strictly via standard Java 8 `Base64` (JVM-testable without android.util stub).
     */
    fun decodeHttpRequestBody(params: JSONObject): DecodedHttpBody {
        val rawB64 = params.optString("bodyBase64", "").trim()
        if (rawB64.isNotEmpty()) {
            return runCatching {
                val decoded = Base64.getMimeDecoder().decode(rawB64)
                DecodedHttpBody(bytes = decoded, text = String(decoded, Charsets.UTF_8))
            }.getOrElse {
                DecodedHttpBody(bytes = ByteArray(0), text = "", invalidBase64 = true)
            }
        }
        val bodyText = params.optString("bodyText", "")
        if (bodyText.isNotEmpty()) {
            return DecodedHttpBody(bytes = bodyText.toByteArray(Charsets.UTF_8), text = bodyText)
        }
        val legacyBody = params.optString("body", "")
        if (legacyBody.isNotEmpty()) {
            return DecodedHttpBody(bytes = legacyBody.toByteArray(Charsets.UTF_8), text = legacyBody)
        }
        return DecodedHttpBody(bytes = ByteArray(0), text = "")
    }

    /**
     * Control-only security guard (`BF-ARCH-09` / `BF-ARCH-13`): blocks BOTH `5665`
     * (`tool.cu.lease.release`) AND `5652` (`tool.browser.autofill`) across ALL key spellings
     * (`method`, `code`, `rpc`, `link_id`, `linkId`, `rpc_id`, `rpcId`) and URL forms,
     * inspecting decoded body text after Base64 decoding.
     */
    fun isForbiddenControlOnlyRpc(decodedBodyText: String?, rawUrl: String? = null): Boolean {
        if (!rawUrl.isNullOrBlank() && FORBIDDEN_CONTROL_ONLY_URL_RE.containsMatchIn(rawUrl)) {
            return true
        }
        if (decodedBodyText.isNullOrBlank()) return false
        return FORBIDDEN_CONTROL_ONLY_BODY_RE.containsMatchIn(decodedBodyText)
    }

    fun parseHostInput(rawHost: String, defaultPort: Int = DEFAULT_HTTP_PORT): ParsedHostPort {
        val trimmed = rawHost.trim()
        if (trimmed.isEmpty()) return ParsedHostPort("http", "", defaultPort)
        val hasScheme = trimmed.startsWith("http://", true) || trimmed.startsWith("https://", true)
        val candidate = if (hasScheme) trimmed else "http://$trimmed"
        val parsed = runCatching { URL(candidate) }.getOrNull()
            ?: return ParsedHostPort("http", "", defaultPort)
        val scheme = if (parsed.protocol.equals("https", true)) "https" else "http"
        val port = if (parsed.port > 0) parsed.port else if (hasScheme) parsed.defaultPort else defaultPort
        return ParsedHostPort(scheme = scheme, host = parsed.host.orEmpty(), port = port)
    }

    fun clampedTimeoutMs(params: JSONObject, defaultMs: Int = 10000): Int {
        val raw = params.optInt("timeoutMs", defaultMs)
        return raw.coerceIn(3000, 60000)
    }

    fun normalizeHapticStyle(raw: String?): String {
        val candidate = raw?.trim()?.lowercase().orEmpty()
        return if (ALLOWED_HAPTIC_STYLES.contains(candidate)) candidate else "medium"
    }

    fun resolveFormFactor(widthDp: Int, heightDp: Int, hasFoldFeature: Boolean): String {
        if (hasFoldFeature) return "foldable"
        val shortest = minOf(widthDp, heightDp)
        return if (shortest >= 600) "tablet" else "phone"
    }

    fun resolveSizeClass(widthDp: Int): String {
        return if (widthDp < 600) "compact" else "regular"
    }

    fun normalizePosture(isHalfOpened: Boolean): String {
        return if (isHalfOpened) "half-opened" else "flat"
    }

    fun resolveMediaDeliveryTarget(params: JSONObject): String =
        if (params.optString("deliveryTarget", "").trim().lowercase() == DELIVERY_TARGET_INLINE_BASE64) DELIVERY_TARGET_INLINE_BASE64 else DELIVERY_TARGET_PRIMARY_HTTP

    fun resolveMaxInlineBytes(params: JSONObject): Long =
        params.optLong("maxInlineBytes", MAX_INLINE_BYTES).let { if (it <= 0L) MAX_INLINE_BYTES else minOf(it, MAX_INLINE_BYTES) }

    fun buildViewportMetricsDedupKey(
        widthDp: Int,
        heightDp: Int,
        hasFoldFeature: Boolean,
        isHalfOpened: Boolean,
        folded: Boolean,
        safeAreaTop: Int,
        safeAreaBottom: Int,
        safeAreaLeft: Int,
        safeAreaRight: Int,
        keyboardHeight: Int,
        imeResizeMode: String = IME_RESIZE_MODE_ADJUST_NOTHING,
    ): String {
        val w = widthDp.coerceAtLeast(0)
        val h = heightDp.coerceAtLeast(0)
        return "$w|$h|$hasFoldFeature|$isHalfOpened|$folded|" +
            "${safeAreaTop.coerceAtLeast(0)}|${safeAreaBottom.coerceAtLeast(0)}|" +
            "${safeAreaLeft.coerceAtLeast(0)}|${safeAreaRight.coerceAtLeast(0)}|" +
            "${keyboardHeight.coerceAtLeast(0)}|$imeResizeMode"
    }

    fun buildViewportMetricsJson(
        widthDp: Int,
        heightDp: Int,
        hasFoldFeature: Boolean,
        isHalfOpened: Boolean,
        folded: Boolean,
        safeAreaTop: Int,
        safeAreaBottom: Int,
        safeAreaLeft: Int,
        safeAreaRight: Int,
        keyboardHeight: Int,
        imeResizeMode: String = IME_RESIZE_MODE_ADJUST_NOTHING,
    ): JSONObject {
        val w = widthDp.coerceAtLeast(0)
        val h = heightDp.coerceAtLeast(0)
        return JSONObject()
            .put("width", w)
            .put("height", h)
            .put("formFactor", resolveFormFactor(w, h, hasFoldFeature))
            .put("sizeClass", resolveSizeClass(w))
            .put("orientation", if (h >= w) "portrait" else "landscape")
            .put("posture", normalizePosture(isHalfOpened))
            .put("folded", folded)
            .put("safeAreaTop", safeAreaTop.coerceAtLeast(0))
            .put("safeAreaBottom", safeAreaBottom.coerceAtLeast(0))
            .put("safeAreaLeft", safeAreaLeft.coerceAtLeast(0))
            .put("safeAreaRight", safeAreaRight.coerceAtLeast(0))
            .put("keyboardHeight", keyboardHeight.coerceAtLeast(0))
            .put("imeResizeMode", imeResizeMode)
    }

    fun mapTrimMemoryToPressure(level: Int): String? {
        return when {
            level >= 15 -> "critical" // TRIM_MEMORY_RUNNING_CRITICAL / COMPLETE / MODERATE
            level >= 10 -> "warning"  // TRIM_MEMORY_RUNNING_LOW
            else -> null
        }
    }

    fun resolveRootBackgroundColor(isDarkTheme: Boolean): Int {
        return if (isDarkTheme) OPAQUE_BG_DARK else OPAQUE_BG_LIGHT
    }

    /**
     * WebView stays opaque by default to prevent Android HWUI/SurfaceFlinger backbuffer
     * ghosting; only switches transparent while a Z1 surface (H.264 or Remote Desk) is active.
     */
    fun resolveWebViewBackgroundColor(isDarkTheme: Boolean, z1SurfaceActive: Boolean): Int {
        return if (z1SurfaceActive) TRANSPARENT_BG else resolveRootBackgroundColor(isDarkTheme)
    }

    /**
     * Seeds `window.__bfInitialViewportMetrics` and `--bf-safe-*`/`--bf-kb-*` CSS vars before
     * Svelte mounts so edge-to-edge cold starts never collide with system bars at 0px.
     */
    fun buildInitialViewportScript(metrics: JSONObject): String {
        val top = metrics.optInt("safeAreaTop", 0).coerceAtLeast(0)
        val bottom = metrics.optInt("safeAreaBottom", 0).coerceAtLeast(0)
        val left = metrics.optInt("safeAreaLeft", 0).coerceAtLeast(0)
        val right = metrics.optInt("safeAreaRight", 0).coerceAtLeast(0)
        val kb = metrics.optInt("keyboardHeight", 0).coerceAtLeast(0)
        return "window.__bfInitialViewportMetrics = $metrics;\n" +
            "(function(){function a(){var r=document&&document.documentElement;" +
            "if(!r)return;var s=r.style;" +
            "s.setProperty('--bf-safe-top','${top}px');" +
            "s.setProperty('--bf-safe-bottom','${bottom}px');" +
            "s.setProperty('--bf-safe-left','${left}px');" +
            "s.setProperty('--bf-safe-right','${right}px');" +
            "s.setProperty('--bf-kb-inset','${kb}px');" +
            "s.setProperty('--bf-kb-height','${kb}px');" +
            "if(r.dataset){r.dataset.bfNativeKbOwner='1';}}" +
            "a();if(typeof document!=='undefined'&&!document.documentElement&&document.addEventListener)" +
            "{document.addEventListener('DOMContentLoaded',a,{once:true});}})();"
    }

    /**
     * BF-1200: Single atomic runtime viewport/keyboard JS update.
     * Invokes `window.__bfHostViewportMetrics(metrics)` ONCE (updating `--bf-safe-*`,
     * `--bf-kb-inset`, `--bf-kb-height`, `data-kb-open`, and dispatching `bf-keyboard-inset`
     * + `bf-viewport-metrics` once), falling back to `buildInitialViewportScript` only before
     * the mobile shim is installed. Eliminates 3x `:root` var writes and stale-keyboard events.
     */
    fun buildViewportMetricsUpdateScript(metrics: JSONObject): String {
        val fallback = buildInitialViewportScript(metrics)
        return "if(typeof window.__bfHostViewportMetrics==='function'){" +
            "window.__bfInitialViewportMetrics=$metrics;" +
            "window.__bfHostViewportMetrics($metrics);" +
            "}else{$fallback}"
    }

    /**
     * BF-1200: Resolves the single settled target IME height at `onApplyWindowInsets` / `onStart` / `onEnd`
     * without emitting 30-40 intermediate `onProgress` frames into Blink. When `imeVisible == false`,
     * always settles to `0` immediately so dismiss never bounces `0 -> 294 -> ... -> 0`.
     */
    fun resolveImeAnimationTargetDp(
        imeVisible: Boolean,
        imeBottomPx: Int,
        upperBoundPx: Int,
        previousKeyboardHeightDp: Int,
        density: Float,
    ): Int {
        if (!imeVisible) return 0
        return resolveImeHeightDp(
            imeVisible = true,
            imeBottomPx = imeBottomPx,
            fallbackImeBottomPx = upperBoundPx,
            previousKeyboardHeightDp = previousKeyboardHeightDp,
            density = density,
        )
    }

    data class SafeAreaInsetsDp(
        val top: Int,
        val bottom: Int,
        val left: Int,
        val right: Int,
    )

    fun pxToInsetDpCeil(px: Int, density: Float): Int {
        if (px <= 0) return 0
        val d = density.coerceAtLeast(1f)
        return kotlin.math.ceil(px / d.toDouble()).toInt().coerceAtLeast(0)
    }

    /**
     * Resolves reliable IME height in dp for Android `SOFT_INPUT_ADJUST_NOTHING` across
     * `OnApplyWindowInsetsListener` and `WindowInsetsAnimationCompat.Callback` (OriginOS / Android 15-17):
     * - Always uses positive reported `imeBottomPx` (handles show, hide interpolation, and 9-key <-> 26-key resize).
     * - Never collapses to 0dp while `imeVisible == true` if a fallback/upper-bound/previous height exists.
     */
    fun resolveImeHeightDp(
        imeVisible: Boolean,
        imeBottomPx: Int,
        fallbackImeBottomPx: Int,
        previousKeyboardHeightDp: Int,
        density: Float,
    ): Int {
        val directDp = pxToInsetDpCeil(imeBottomPx, density)
        if (directDp > 0) return directDp
        if (!imeVisible) return 0
        val fallbackDp = pxToInsetDpCeil(fallbackImeBottomPx, density)
        if (fallbackDp > 0) return fallbackDp
        return previousKeyboardHeightDp.coerceAtLeast(0)
    }

    /**
     * Unions `systemBars()` and `displayCutout()` insets per edge (`max(sys, cutout)`) and
     * rounds UP (`ceil`) to dp so TopBar/BottomDock always clear punch-hole cutouts (`BF-772`).
     */
    fun mergeSystemBarAndCutoutInsetsDp(
        sysTopPx: Int,
        sysBottomPx: Int,
        sysLeftPx: Int,
        sysRightPx: Int,
        cutTopPx: Int,
        cutBottomPx: Int,
        cutLeftPx: Int,
        cutRightPx: Int,
        density: Float,
    ): SafeAreaInsetsDp {
        return SafeAreaInsetsDp(
            top = pxToInsetDpCeil(maxOf(sysTopPx, cutTopPx), density),
            bottom = pxToInsetDpCeil(maxOf(sysBottomPx, cutBottomPx), density),
            left = pxToInsetDpCeil(maxOf(sysLeftPx, cutLeftPx), density),
            right = pxToInsetDpCeil(maxOf(sysRightPx, cutRightPx), density),
        )
    }

    fun isAppFaviconRequest(scheme: String?, host: String?, path: String?): Boolean {
        return scheme.equals("http", ignoreCase = true) &&
            host.equals(APP_HOST, ignoreCase = true) &&
            path == "/favicon.ico"
    }

    data class LocalNotificationMeta(
        val id: String,
        val approvalId: String,
        val todoId: String,
        val route: String,
        val routeHint: String,
    )

    fun resolveLocalNotificationMeta(
        params: JSONObject,
        nowMs: Long = System.currentTimeMillis(),
    ): LocalNotificationMeta {
        val rawApproval = params.optString("approvalId", "").trim()
        val rawTodo = params.optString("todoId", "").trim()
        val rawId = params.optString("id", "").trim()
        val approvalId = when {
            rawApproval.isNotEmpty() -> rawApproval
            rawTodo.isNotEmpty() -> rawTodo
            else -> rawId
        }
        val notifId = when {
            rawId.isNotEmpty() -> rawId
            approvalId.isNotEmpty() -> approvalId
            else -> "bf_$nowMs"
        }
        val todoId = if (rawTodo.isNotEmpty()) rawTodo else approvalId
        val rawRouteHint = params.optString("routeHint", "").trim()
        val rawRoute = params.optString("route", "").trim()
        val route = when {
            rawRouteHint.isNotEmpty() -> rawRouteHint
            rawRoute.isNotEmpty() -> rawRoute
            else -> "/approvals"
        }
        return LocalNotificationMeta(
            id = notifId,
            approvalId = approvalId,
            todoId = todoId,
            route = route,
            routeHint = route,
        )
    }

    fun buildNotificationTapPayload(
        id: String?,
        approvalId: String?,
        todoId: String?,
        route: String?,
        routeHint: String?,
    ): JSONObject? {
        val cleanApproval = approvalId?.trim().orEmpty()
        val cleanTodo = todoId?.trim().orEmpty()
        val cleanId = id?.trim().orEmpty()
        val resolvedApproval = when {
            cleanApproval.isNotEmpty() -> cleanApproval
            cleanTodo.isNotEmpty() -> cleanTodo
            else -> cleanId
        }
        val resolvedRoute = when {
            !routeHint.isNullOrBlank() -> routeHint.trim()
            !route.isNullOrBlank() -> route.trim()
            else -> ""
        }
        if (resolvedApproval.isEmpty() && resolvedRoute.isEmpty()) return null
        val finalId = if (cleanId.isNotEmpty()) cleanId else resolvedApproval
        val finalTodo = if (cleanTodo.isNotEmpty()) cleanTodo else resolvedApproval
        val finalRoute = if (resolvedRoute.isNotEmpty()) resolvedRoute else "/approvals"
        return JSONObject()
            .put("id", finalId)
            .put("approvalId", resolvedApproval)
            .put("todoId", finalTodo)
            .put("route", finalRoute)
            .put("routeHint", finalRoute)
    }

    /**
     * Buffers cold-launch notification tap payloads until the WebView signals `onPageFinished`,
     * while delivering warm `onNewIntent` taps immediately without losing approval IDs.
     */
    class NotificationTapBuffer {
        private var pageReady: Boolean = false
        private var pending: JSONObject? = null

        @Synchronized
        fun enqueueOrDispatch(payload: JSONObject, deliver: (JSONObject) -> Unit): Boolean {
            if (!pageReady) {
                pending = payload
                return false
            }
            deliver(payload)
            return true
        }

        @Synchronized
        fun markPageReadyAndFlush(deliver: (JSONObject) -> Unit): JSONObject? {
            pageReady = true
            val buffered = pending
            pending = null
            if (buffered != null) {
                deliver(buffered)
            }
            return buffered
        }

        @Synchronized
        fun resetForColdStart() {
            pageReady = false
            pending = null
        }
    }
}
