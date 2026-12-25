# ==============================================================================
# BotFlow Portable Android Release R8 / ProGuard Rules (Phase 3)
# Protects native bridge entrypoints, Flutter embedding & CameraX.
# ==============================================================================

# 1. General fail-safe for all native JNI declarations under io.botflow.mobile
-keepclasseswithmembernames,includedescriptorclasses class io.botflow.mobile.** {
    native <methods>;
}

# 3. AndroidManifest Activity entrypoints & Flutter embedding classes
-keep class io.botflow.mobile.MainActivity { *; }
-keep class io.botflow.mobile.BfQrScannerActivity { *; }
-keep class io.flutter.app.** { *; }
-keep class io.flutter.plugin.** { *; }
-keep class io.flutter.util.** { *; }
-keep class io.flutter.view.** { *; }
-keep class io.flutter.embedding.** { *; }

# 4. CameraX Camera2 default provider reflection safety
-keep class androidx.camera.camera2.Camera2Config$DefaultProvider { *; }

# 5. Retain source file & line numbers in stack traces for real-device diagnostics
-keepattributes SourceFile,LineNumberTable

# 6. Flutter embedding references optional Play Store deferred components not bundled in BotFlow
-dontwarn com.google.android.play.core.**
