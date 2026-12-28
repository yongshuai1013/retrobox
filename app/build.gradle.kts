import org.jetbrains.kotlin.gradle.dsl.JvmTarget

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "app.retrobox"
    compileSdk = 35
    buildToolsVersion = "36.0.0"

    defaultConfig {
        applicationId = "app.retrobox"
        minSdk = 25
        targetSdk = 34
        versionCode = 1
        versionName = "0.1"
        ndk { abiFilters += "arm64-v8a" }
    }

    signingConfigs {
        // 測試用金鑰，放在專案裡是為了讓每次建置的簽章一致（更新時不必解除安裝、
        // 不會遺失已匯入的韌體）。要正式發佈時請換成自己的私鑰。
        create("testkey") {
            storeFile = file("testkey.p12")
            storeType = "pkcs12"
            storePassword = "retrobox"
            keyAlias = "retrobox"
            keyPassword = "retrobox"
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName("testkey")
        }
        debug {
            signingConfig = signingConfigs.getByName("testkey")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_11
        targetCompatibility = JavaVersion.VERSION_11
    }

    packaging {
        jniLibs {
            // libqemu.so／libbinderd.so 是可執行檔，安裝時必須解壓到
            // nativeLibraryDir 才能 exec（Android 10 起不能執行 app 資料夾的檔案）。
            useLegacyPackaging = true
            keepDebugSymbols += "**/*.so"
        }
    }

    sourceSets {
        getByName("main") {
            // PortQuarry iOS 6 宿主（vendored，見 portquarry/README-RETROBOX.md）
            java.srcDir("../portquarry/android/src")
        }
    }

    lint {
        checkDependencies = true
        abortOnError = false
    }
}

kotlin {
    compilerOptions { jvmTarget.set(JvmTarget.JVM_11) }
}

dependencies {
    implementation(project(":core"))
}
