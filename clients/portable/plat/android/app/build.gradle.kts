plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// BotFlow Phase 3 Android Portable Client (Phone + Tablet unified binary, role_tier = 1)
// Open-source compliance (BF-ARCH-11): QR decoding uses CameraX + Apache-2.0 ZXing core only.

android {
    namespace = "dev.botflow.portable"
    compileSdk = 34

    defaultConfig {
        applicationId = "dev.botflow.portable"
        minSdk = 26
        targetSdk = 34
        versionCode = 1
        versionName = "3.0.0"

        ndk {
            abiFilters += listOf("arm64-v8a", "armeabi-v7a")
        }

        buildConfigField("int", "BOTFLOW_ROLE_TIER", "1")
        buildConfigField("String", "BOTFLOW_CLIENT_OS", "\"android\"")
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    buildFeatures {
        buildConfig = true
    }

    signingConfigs {
        create("release") {
            val ksPath = System.getenv("BOTFLOW_ANDROID_KEYSTORE")
            if (!ksPath.isNullOrBlank()) {
                storeFile = file(ksPath)
                storePassword = System.getenv("BOTFLOW_ANDROID_STORE_PASSWORD") ?: ""
                keyAlias = System.getenv("BOTFLOW_ANDROID_KEY_ALIAS") ?: "botflow"
                keyPassword = System.getenv("BOTFLOW_ANDROID_KEY_PASSWORD") ?: ""
            }
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
            val ksPath = System.getenv("BOTFLOW_ANDROID_KEYSTORE")
            if (!ksPath.isNullOrBlank()) {
                signingConfig = signingConfigs.getByName("release")
            }
        }
        debug {
            applicationIdSuffix = ".debug"
            isMinifyEnabled = false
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
}

val cameraxVersion = "1.3.4"
val lifecycleVersion = "2.8.4"
val zxingCoreVersion = "3.5.3"

dependencies {
    implementation("androidx.core:core-ktx:1.13.1")
    implementation("androidx.fragment:fragment-ktx:1.8.2")
    implementation("androidx.annotation:annotation:1.8.2")

    // Process lifecycle observer for privacy blur & background grace window
    implementation("androidx.lifecycle:lifecycle-process:$lifecycleVersion")
    implementation("androidx.lifecycle:lifecycle-runtime-ktx:$lifecycleVersion")

    // Open-source QR code scanning stack: CameraX + ZXing (Apache-2.0)
    implementation("androidx.camera:camera-core:$cameraxVersion")
    implementation("androidx.camera:camera-camera2:$cameraxVersion")
    implementation("androidx.camera:camera-lifecycle:$cameraxVersion")
    implementation("androidx.camera:camera-view:$cameraxVersion")
    implementation("com.google.zxing:core:$zxingCoreVersion")
}
