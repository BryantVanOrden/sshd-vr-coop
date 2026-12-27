// sshd-quest Android app: Sky Recomp's runtime (../../CMakeLists.txt, target "main") with SDL3, shaderc and FFmpeg built
// from source by android/deps/build_deps.sh and build_ffmpeg.sh (android/deps/out, override with -PskyDeps=<folder>). The game code is NOT
// packaged: sshd/tools/push_android.sh puts skygame.so (+ .id) and the game files in the app's data folder.
plugins {
    id("com.android.application")
}

// skyDeps: -PskyDeps=<folder> or the SKY_ANDROID_DEPS environment variable; the default is android/deps/out
val deps: File = ((project.findProperty("skyDeps") as String?) ?: System.getenv("SKY_ANDROID_DEPS"))?.let { File(it) } ?: rootProject.file("deps/out")
val jniDeps = layout.buildDirectory.dir("jniDeps")

android {
    namespace = "com.sshdquest"
    compileSdk = 36
    ndkVersion = "30.0.16248370"

    defaultConfig {
        minSdk = 34  // (Vulkan 1.3 entry points; Quest 3/3S and the Red Magic run Android 14+)
        targetSdk = 36
        versionCode = 1
        versionName = "0.1.0"
        ndk { abiFilters += "arm64-v8a" }
        externalNativeBuild {
            cmake {
                arguments += listOf("-DANDROID_PLATFORM=android-34", "-DSKY_ANDROID_DEPS=${deps.absolutePath.replace('\\', '/')}")
                // at most 4 compile jobs at once: the big files need a lot of memory (-PskyJobs=<n> to change)
                val jobs = (project.findProperty("skyJobs") as String?) ?: "4"
                arguments += listOf("-DCMAKE_JOB_POOLS=skycompile=$jobs", "-DCMAKE_JOB_POOL_COMPILE=skycompile")
                targets += "main"
            }
        }
    }

    // Flavors, one package each so both install side by side: "flat" (phone / tablet, also the
    // phone-as-compute base later) and "quest" (Meta Quest 3 / 3S: an immersive OpenXR app, CMake SKY_XR, runtime/xr/;
    // first VR mode is Screen mode. src/quest/AndroidManifest.xml is its manifest overlay; LARECOMP_XR=0 forces flat).
    flavorDimensions += "package"
    productFlavors {
        create("flat") {
            dimension = "package"
            applicationId = "com.sshdquest.flat"
            manifestPlaceholders["appLabel"] = "Skyward Sword Quest"
        }
        create("quest") {
            dimension = "package"
            applicationId = "com.sshdquest.quest"
            versionNameSuffix = "-quest"
            manifestPlaceholders["appLabel"] = "Skyward Sword Quest VR"
            externalNativeBuild {
                cmake {
                    arguments += "-DSKY_XR=ON"
                }
            }
        }
    }

    // The Khronos OpenXR loader (quest flavor) comes as a prefab package: CMake's find_package(OpenXR CONFIG)
    buildFeatures {
        prefab = true
    }

    sourceSets["main"].java.srcDir(deps.resolve("java"))  // SDL's Java side (org.libsdl.app), matching libSDL3.so
    sourceSets["main"].jniLibs.srcDir(jniDeps)

    buildTypes {
        release { isMinifyEnabled = false }
        debug { isJniDebuggable = true }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    packaging { jniLibs { useLegacyPackaging = true } }
    externalNativeBuild {
        cmake {
            path = file("../../CMakeLists.txt")
            version = "3.30.4"
        }
    }
}

// The prebuilt dependency libraries libmain.so needs, into an ABI folder the APK packs
val copyJniDeps by tasks.registering(Copy::class) {
    from(deps.resolve("lib")) {
        include("libSDL3.so", "libshaderc_shared.so", "libavformat.so", "libavcodec.so", "libavutil.so", "libswscale.so")
    }
    into(jniDeps.map { it.dir("arm64-v8a") })
}
tasks.named("preBuild") { dependsOn(copyJniDeps) }

dependencies {
    // quest flavor only: the Khronos OpenXR loader for Android (libopenxr_loader.so + headers, prefab; MIT / Apache-2.0)
    "questImplementation"("org.khronos.openxr:openxr_loader_for_android:1.1.57")
}
