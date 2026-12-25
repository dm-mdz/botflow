import org.gradle.api.GradleException

plugins {
    id("com.android.application")
    id("kotlin-android")
    id("dev.flutter.flutter-gradle-plugin")
}

// Release signing: reads optional external keystore via process environment
// (BOTFLOW_ANDROID_KEYSTORE / BOTFLOW_ANDROID_STORE_PASSWORD / BOTFLOW_ANDROID_KEY_ALIAS /
// BOTFLOW_ANDROID_KEY_PASSWORD). When unset in local builds, reuses the host's debug.keystore
// to preserve identical signature for BF-197 hot-upgrade on test devices without wiping state.
// Never place or commit any .keystore file inside the repository tree.
val bfKsPath = providers.environmentVariable("BOTFLOW_ANDROID_KEYSTORE").orNull?.trim().orEmpty()
val bfKsStorePass = providers.environmentVariable("BOTFLOW_ANDROID_STORE_PASSWORD").orNull.orEmpty()
val bfKsAlias = providers.environmentVariable("BOTFLOW_ANDROID_KEY_ALIAS").orNull?.trim().orEmpty()
val bfKsKeyPass = providers.environmentVariable("BOTFLOW_ANDROID_KEY_PASSWORD").orNull.orEmpty()
val bfHasExternalKeystore = bfKsPath.isNotEmpty()
val bfRepoRootCanonical = rootProject.projectDir.parentFile.parentFile.parentFile.canonicalFile

fun resolveExternalKeystore(rawPath: String): File {
    val ksFile = File(rawPath).canonicalFile
    if (!ksFile.isFile) {
        throw GradleException("BOTFLOW_ANDROID_KEYSTORE does not point to an existing file.")
    }
    if (ksFile.path.startsWith(bfRepoRootCanonical.path + File.separator) ||
        ksFile == bfRepoRootCanonical
    ) {
        throw GradleException("BOTFLOW_ANDROID_KEYSTORE must be located outside the repository directory.")
    }
    return ksFile
}

android {
    namespace = "io.botflow.mobile"
    compileSdk = 36
    ndkVersion = "27.2.12479018"

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    defaultConfig {
        applicationId = "io.botflow.mobile"
        minSdk = 29
        targetSdk = 35
        versionCode = 3
        versionName = "3.0.0"

        ndk {
            abiFilters.clear()
        }

        buildConfigField("int", "BOTFLOW_ROLE_TIER", "1")
        buildConfigField("String", "BOTFLOW_CLIENT_OS", "\"android\"")
    }

    buildFeatures {
        buildConfig = true
    }

    signingConfigs {
        if (bfHasExternalKeystore) {
            create("release") {
                storeFile = resolveExternalKeystore(bfKsPath)
                storePassword = bfKsStorePass
                keyAlias = bfKsAlias.ifEmpty { "botflow" }
                keyPassword = bfKsKeyPass.ifEmpty { bfKsStorePass }
            }
        }
    }

    buildTypes {
        getByName("release") {
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
            signingConfig = if (bfHasExternalKeystore) {
                signingConfigs.getByName("release")
            } else {
                signingConfigs.getByName("debug")
            }
            ndk {
                abiFilters += listOf("arm64-v8a")
            }
        }
        getByName("debug") {
            ndk {
                abiFilters += listOf("arm64-v8a", "x86_64")
            }
        }
    }

    packaging {
        jniLibs {
            useLegacyPackaging = false
        }
        resources {
            excludes += setOf(
                "/META-INF/{AL2.0,LGPL2.1}",
                "META-INF/DEPENDENCIES"
            )
        }
    }

    lint {
        checkReleaseBuilds = false
        abortOnError = false
    }
}

kotlin {
    compilerOptions {
        jvmTarget = org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17
    }
}

flutter {
    source = "../.."
}

dependencies {
    implementation("androidx.core:core-ktx:1.13.1")
    // Pure Apache-2.0 CameraX + ZXing QR decoder (0% closed-source proprietary ML dependencies)
    implementation("androidx.camera:camera-core:1.4.1")
    implementation("androidx.camera:camera-camera2:1.4.1")
    implementation("androidx.camera:camera-lifecycle:1.4.1")
    implementation("androidx.camera:camera-view:1.4.1")
    implementation("com.google.zxing:core:3.5.3")
}
