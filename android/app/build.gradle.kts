import java.util.Properties

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.gta4recomp"
    compileSdk = 36
    ndkVersion = "28.2.13676358"

    val prebuiltJniLibsDir = providers.gradleProperty("gta4PrebuiltJniLibs").orNull
    val expQnnJniDir = providers.gradleProperty("gta4ExpQnnJniDir").orNull
        ?: System.getenv("GTA4_EXP_QNN_JNI_DIR")?.takeIf { it.isNotBlank() }
    val cpuIcSizeProp = providers.gradleProperty("gta4CpuIcSize").orNull
        ?: System.getenv("GTA4_CPU_IC_SIZE")?.takeIf { it.isNotBlank() }
    val pgoModeProp = providers.gradleProperty("gta4PgoMode").orNull
        ?: System.getenv("GTA4_PGO_MODE")?.takeIf { it.isNotBlank() }
        ?: System.getenv("PGO_MODE")?.takeIf { it.isNotBlank() }
    val pgoProfdataProp = providers.gradleProperty("gta4PgoProfdata").orNull
        ?: System.getenv("GTA4_PGO_PROFDATA")?.takeIf { it.isNotBlank() }
    val enableBoltProp = providers.gradleProperty("gta4EnableBolt").orNull
        ?: System.getenv("GTA4_ENABLE_BOLT")?.takeIf { it.isNotBlank() }

    defaultConfig {
        applicationId = "com.gta4recomp"
        minSdk = 29
        targetSdk = 36
        versionCode = 6
        versionName = "2.1-phaseE-pgo-bolt-90hz-sop"

        // Lenovo Legion Y700 Gen5 (SM8850P / Adreno 840) is strictly arm64-v8a.
        ndk {
            abiFilters += listOf("arm64-v8a")
        }

        if (prebuiltJniLibsDir == null) {
            externalNativeBuild {
                cmake {
                    abiFilters("arm64-v8a")
                    val cmakeArgs = mutableListOf(
                        "-DANDROID_STL=c++_shared",
                        "-DANDROID_PLATFORM=android-35",
                        "-DGTA4_ARM64_ISA_FLAGS=-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4",
                        "-DGTA4_CPU_IC_SIZE=${cpuIcSizeProp ?: "16384"}",
                        "-DGTA4_ENABLE_DXVK_NATIVE=ON",
                        "-DGTA4_ENABLE_OPENAL=ON",
                        "-DGTA4_ENABLE_SDL2=ON",
                        "-DGTA4_ENABLE_FFMPEG=ON",
                        "-DGTA4_ENABLE_ZLIB_NG=ON",
                        "-DGTA4_ENABLE_THINLTO=ON",
                        "-DGTA4_LINK_LIFTED_ARCHIVE=ON",
                        "-DGTA4_LINK_RUNTIME=ON"
                    )
                    if (pgoModeProp != null) {
                        cmakeArgs.add("-DGTA4_PGO_MODE=$pgoModeProp")
                    }
                    if (pgoProfdataProp != null) {
                        cmakeArgs.add("-DGTA4_PGO_PROFDATA=$pgoProfdataProp")
                    }
                    if (enableBoltProp != null) {
                        val boltFlag = if (enableBoltProp == "0" || enableBoltProp.equals("OFF", ignoreCase = true)) "OFF" else "ON"
                        cmakeArgs.add("-DGTA4_ENABLE_BOLT=$boltFlag")
                    }
                    arguments(*cmakeArgs.toTypedArray())
                    cFlags("-O3", "-ffixed-x28", "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve", "-mtune=cortex-x4")
                    cppFlags("-O3", "-std=c++20", "-ffixed-x28", "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve", "-mtune=cortex-x4")
                }
            }
        }
    }

    val ksPropsFile = rootProject.file("keystore.properties")
    val ksProps = Properties()
    if (ksPropsFile.exists()) {
        ksPropsFile.inputStream().use { ksProps.load(it) }
    }
    val releaseKsPath = System.getenv("GTA4_KEYSTORE_PATH")
        ?: ksProps.getProperty("storeFile")
    val releaseKsPass = System.getenv("GTA4_KEYSTORE_PASS")
        ?: ksProps.getProperty("storePassword")
    val releaseKeyAlias = System.getenv("GTA4_KEY_ALIAS")
        ?: ksProps.getProperty("keyAlias")
    val releaseKeyPass = System.getenv("GTA4_KEY_PASS")
        ?: ksProps.getProperty("keyPassword")
        ?: releaseKsPass
    val releaseKsFile = releaseKsPath?.takeIf { it.isNotBlank() }?.let { file(it) }
    val hasReleaseSigning = releaseKsFile != null &&
        releaseKsFile.exists() &&
        !releaseKsPass.isNullOrBlank() &&
        !releaseKeyAlias.isNullOrBlank() &&
        !releaseKeyPass.isNullOrBlank()

    signingConfigs {
        create("release") {
            if (hasReleaseSigning) {
                storeFile = releaseKsFile
                storePassword = releaseKsPass
                keyAlias = releaseKeyAlias
                keyPassword = releaseKeyPass
            }
        }
    }

    buildTypes {
        release {
            if (hasReleaseSigning) {
                signingConfig = signingConfigs.getByName("release")
            }
            isDebuggable = false
            isMinifyEnabled = false
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
        }
        create("y700VvlAudit") {
            initWith(getByName("release"))
            if (hasReleaseSigning) {
                signingConfig = signingConfigs.getByName("release")
            }
            isDebuggable = true
            isJniDebuggable = false
            matchingFallbacks += listOf("release")
        }
        debug {
            isDebuggable = true
            isJniDebuggable = true
        }
    }

    gradle.taskGraph.whenReady {
        val wantsRelease = allTasks.any {
            it.name.contains("release", ignoreCase = true) ||
                it.name.contains("y700VvlAudit", ignoreCase = true)
        }
        if (wantsRelease && !hasReleaseSigning) {
            throw org.gradle.api.GradleException(
                "Release signing credentials missing. Provide GTA4_KEYSTORE_PATH, GTA4_KEYSTORE_PASS, GTA4_KEY_ALIAS (and optional GTA4_KEY_PASS) via env vars or keystore.properties."
            )
        }
    }

    // CRITICAL for bylaws/libadrenotools:
    // libadrenotools loads hook libraries (libmain_hook.so, libhook_impl.so,
    // libfile_redirect_hook.so, libgsl_alloc_hook.so) from applicationInfo.nativeLibraryDir.
    packaging {
        jniLibs {
            useLegacyPackaging = true
        }
    }

    sourceSets {
        val khronosVvlJniDir = rootProject.file("../build/third_party/khronos_vvl")
        getByName("y700VvlAudit") {
            if (khronosVvlJniDir.exists()) {
                jniLibs.srcDirs(khronosVvlJniDir)
            }
        }
        if (prebuiltJniLibsDir != null) {
            getByName("main") {
                jniLibs.srcDirs(file(prebuiltJniLibsDir))
            }
        }
        if (expQnnJniDir != null && file(expQnnJniDir).isDirectory) {
            getByName("main") {
                jniLibs.srcDirs(file(expQnnJniDir))
            }
        }
    }

    if (prebuiltJniLibsDir == null) {
        externalNativeBuild {
            cmake {
                path = file("src/main/cpp/CMakeLists.txt")
                version = "3.22.1"
            }
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }
}

dependencies {
    // Pure Android framework UI (android.app.Activity + Theme.Material.NoActionBar.Fullscreen);
    // zero external AndroidX runtime dependencies required.
}
