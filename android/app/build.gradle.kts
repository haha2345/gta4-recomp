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

    defaultConfig {
        applicationId = "com.gta4recomp"
        minSdk = 29
        targetSdk = 36
        versionCode = 2
        versionName = "2.1-phaseA-vault"

        // Lenovo Legion Y700 Gen5 (SM8850P / Adreno 840) is strictly arm64-v8a.
        ndk {
            abiFilters += listOf("arm64-v8a")
        }

        if (prebuiltJniLibsDir == null) {
            externalNativeBuild {
                cmake {
                    abiFilters("arm64-v8a")
                    arguments(
                        "-DANDROID_STL=c++_shared",
                        "-DANDROID_PLATFORM=android-29",
                        "-DGTA4_ENABLE_DXVK_NATIVE=ON",
                        "-DGTA4_ENABLE_OPENAL=ON",
                        "-DGTA4_ENABLE_SDL2=ON",
                        "-DGTA4_ENABLE_FFMPEG=ON",
                        "-DGTA4_ENABLE_ZLIB_NG=ON",
                        "-DGTA4_ENABLE_THINLTO=ON",
                        "-DGTA4_LINK_LIFTED_ARCHIVE=ON",
                        "-DGTA4_LINK_RUNTIME=ON"
                    )
                    cFlags("-O3", "-march=armv8.6-a+crypto+fp16+dotprod+rcpc+i8mm+bf16", "-mtune=cortex-x4")
                    cppFlags("-O3", "-std=c++20", "-march=armv8.6-a+crypto+fp16+dotprod+rcpc+i8mm+bf16", "-mtune=cortex-x4")
                }
            }
        }
    }

    signingConfigs {
        create("release") {
            val ksPropsFile = rootProject.file("keystore.properties")
            val ksProps = Properties()
            if (ksPropsFile.exists()) {
                ksPropsFile.inputStream().use { ksProps.load(it) }
            }
            val ksPath = System.getenv("GTA4_KEYSTORE_PATH")
                ?: ksProps.getProperty("storeFile")
                ?: rootProject.file("keystore/gta4_rp6_release.jks").absolutePath
            val ksFile = file(ksPath)
            if (ksFile.exists()) {
                storeFile = ksFile
                storePassword = System.getenv("GTA4_KEYSTORE_PASS")
                    ?: ksProps.getProperty("storePassword")
                    ?: "gta4recomp_rp6_release"
                keyAlias = System.getenv("GTA4_KEY_ALIAS")
                    ?: ksProps.getProperty("keyAlias")
                    ?: "gta4rp6"
                keyPassword = System.getenv("GTA4_KEY_PASS")
                    ?: ksProps.getProperty("keyPassword")
                    ?: storePassword
            }
        }
    }

    buildTypes {
        release {
            val relSign = signingConfigs.findByName("release")
            if (relSign?.storeFile != null) {
                signingConfig = relSign
            }
            isMinifyEnabled = false
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
        }
        debug {
            isDebuggable = true
            isJniDebuggable = true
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

    if (prebuiltJniLibsDir != null) {
        sourceSets {
            getByName("main") {
                jniLibs.srcDirs(file(prebuiltJniLibsDir))
            }
        }
    } else {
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
