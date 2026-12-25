allprojects {
    repositories {
        google()
        mavenCentral()
    }
}

val newBuildDir: Directory =
    rootProject.layout.buildDirectory
        .dir("../../build")
        .get()
rootProject.layout.buildDirectory.value(newBuildDir)

subprojects {
    val newSubprojectBuildDir: Directory = newBuildDir.dir(project.name)
    project.layout.buildDirectory.value(newSubprojectBuildDir)

    // Ensure third-party Flutter library plugins (e.g. file_picker compiled against SDK 34)
    // align compileSdk >= 36 with flutter_plugin_android_lifecycle / AGP 9 metadata checks.
    afterEvaluate {
        if (plugins.hasPlugin("com.android.library")) {
            val ext = extensions.findByName("android") ?: return@afterEvaluate
            val getSdk = ext.javaClass.methods.firstOrNull {
                it.name == "getCompileSdk" && it.parameterCount == 0
            }
            val cur = (getSdk?.invoke(ext) as? Number)?.toInt() ?: 0
            if (cur < 36) {
                val setSdk = ext.javaClass.methods.firstOrNull {
                    it.name == "setCompileSdk" && it.parameterCount == 1
                }
                if (setSdk != null) {
                    setSdk.invoke(ext, 36)
                } else {
                    val legacy = ext.javaClass.methods.firstOrNull {
                        it.name == "compileSdkVersion" &&
                            it.parameterCount == 1 &&
                            it.parameterTypes[0] == Int::class.javaPrimitiveType
                    }
                    legacy?.invoke(ext, 36)
                }
            }
            // Avoid AGP 9 lintVitalAnalyzeRelease JDK-21 List.removeLast() crash on JDK 17 hosts
            val getLint = ext.javaClass.methods.firstOrNull {
                it.name == "getLint" && it.parameterCount == 0
            }
            val lintExt = getLint?.invoke(ext)
            if (lintExt != null) {
                lintExt.javaClass.methods.firstOrNull {
                    it.name == "setCheckReleaseBuilds" && it.parameterCount == 1
                }?.invoke(lintExt, false)
                lintExt.javaClass.methods.firstOrNull {
                    it.name == "setAbortOnError" && it.parameterCount == 1
                }?.invoke(lintExt, false)
            }
        }
    }
}
subprojects {
    project.evaluationDependsOn(":app")
}

tasks.register<Delete>("clean") {
    delete(rootProject.layout.buildDirectory)
}
