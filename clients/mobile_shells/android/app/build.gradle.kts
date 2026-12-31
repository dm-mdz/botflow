import org.gradle.api.GradleException

plugins {
    id("com.android.application")
}

// External release signing via environment variables ONLY (never store keystores in git).
// Local dev/PoC builds reuse the host debug.keystore when BOTFLOW_ANDROID_KEYSTORE is unset.
val bfKsPath = providers.environmentVariable("BOTFLOW_ANDROID_KEYSTORE").orNull?.trim().orEmpty()
val bfKsStorePass = providers.environmentVariable("BOTFLOW_ANDROID_STORE_PASSWORD").orNull.orEmpty()
val bfKsAlias = providers.environmentVariable("BOTFLOW_ANDROID_KEY_ALIAS").orNull?.trim().orEmpty()
val bfKsKeyPass = providers.environmentVariable("BOTFLOW_ANDROID_KEY_PASSWORD").orNull.orEmpty()
val bfHasExternalKeystore = bfKsPath.isNotEmpty()
val bfRepoRootCanonical = rootProject.projectDir.parentFile.parentFile.parentFile.canonicalFile

// Optional sideload applicationId override via Gradle properties (never mutates tracked files).
val bfCanonicalAppId = "io.botflow.mobile"
val bfOverrideAppId = providers.gradleProperty("botflowApplicationId").orNull?.trim().orEmpty()
val bfAppIdSuffix = providers.gradleProperty("botflowAppIdSuffix").orNull?.trim().orEmpty()
val bfAppIdRegex = Regex("^[a-z][a-z0-9_]*(\\.[a-z][a-z0-9_]*)+$")
val bfAppIdSuffixRegex = Regex("^\\.[a-z][a-z0-9_]*$")

if (bfOverrideAppId.isNotEmpty() && bfAppIdSuffix.isNotEmpty()) {
    throw GradleException(
        "Specify at most one of -PbotflowApplicationId or -PbotflowAppIdSuffix (got both)."
    )
}
if (bfOverrideAppId.isNotEmpty() && !bfAppIdRegex.matches(bfOverrideAppId)) {
    throw GradleException(
        "Invalid -PbotflowApplicationId='$bfOverrideAppId': must match ^[a-z][a-z0-9_]*(\\.[a-z][a-z0-9_]*)+$"
    )
}
if (bfAppIdSuffix.isNotEmpty() && !bfAppIdSuffixRegex.matches(bfAppIdSuffix)) {
    throw GradleException(
        "Invalid -PbotflowAppIdSuffix='$bfAppIdSuffix': must match ^\\.[a-z][a-z0-9_]*$"
    )
}
val bfEffectiveAppId = when {
    bfOverrideAppId.isNotEmpty() -> bfOverrideAppId
    bfAppIdSuffix.isNotEmpty() -> "$bfCanonicalAppId$bfAppIdSuffix"
    else -> bfCanonicalAppId
}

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
    namespace = "io.botflow.mobile.shell"
    compileSdk = 36
    ndkVersion = "27.2.12479018"

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    defaultConfig {
        // Canonical unified Android applicationId (in-place upgrade preserving user data);
        // optional sideload override via -PbotflowApplicationId or -PbotflowAppIdSuffix.
        applicationId = bfEffectiveAppId
        minSdk = 29
        targetSdk = 35
        versionCode = 30100
        versionName = "3.1.0"

        ndk {
            abiFilters += listOf("arm64-v8a")
        }
        externalNativeBuild {
            cmake {
                cFlags("-O2")
            }
        }

        buildConfigField("int", "BOTFLOW_ROLE_TIER", "1")
        buildConfigField("String", "BOTFLOW_CLIENT_OS", "\"android\"")
        buildConfigField("boolean", "BOTFLOW_IS_POC", "true")
    }

    buildFeatures {
        buildConfig = true
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
        }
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
        }
        getByName("debug") {
            isMinifyEnabled = false
        }
    }

    packaging {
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

    testOptions {
        unitTests.isReturnDefaultValues = true
    }
}

dependencies {
    implementation("androidx.core:core-ktx:1.15.0")
    implementation("androidx.appcompat:appcompat:1.7.0")
    implementation("androidx.activity:activity-ktx:1.9.3")
    implementation("androidx.webkit:webkit:1.12.1")
    implementation("androidx.security:security-crypto:1.1.0-alpha06")
    implementation("androidx.window:window:1.3.0")
    implementation("androidx.lifecycle:lifecycle-runtime-ktx:2.8.7")

    testImplementation("junit:junit:4.13.2")
    testImplementation("org.json:json:20240303")
}
