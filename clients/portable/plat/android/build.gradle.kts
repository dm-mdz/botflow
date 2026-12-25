// Top-level Gradle build configuration for BotFlow Phase 3 Portable Android host.
// Pure open-source stack: Flutter + CameraX + ZXing + AndroidKeyStore + MediaCodec.

allprojects {
    repositories {
        google()
        mavenCentral()
    }
}

tasks.register<Delete>("clean") {
    delete(rootProject.layout.buildDirectory)
}
