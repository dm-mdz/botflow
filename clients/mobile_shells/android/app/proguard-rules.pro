# BotFlow Phase 2 Unified Android Thin Native Shell R8 / ProGuard Rules
-keep class io.botflow.mobile.shell.MainActivity { *; }
-keep class io.botflow.mobile.shell.MainActivity$JsBridgeProxy {
    @android.webkit.JavascriptInterface <methods>;
}
-keep class io.botflow.mobile.shell.bridges.BfMicForegroundService { *; }
-keep class io.botflow.mobile.shell.bridges.AfarMobileNativeClient { *; }
-keepattributes SourceFile,LineNumberTable

# Tink compile-only annotations referenced by androidx.security:security-crypto
-dontwarn com.google.errorprone.annotations.**
-dontwarn javax.annotation.**
