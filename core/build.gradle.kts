import org.jetbrains.kotlin.gradle.dsl.JvmTarget

// 純 Kotlin/JVM：韌體匯入與客體執行邏輯。
// 用 -Xjdk-release=1.8 編譯：Java 9+ 讓 ByteBuffer.position() 等改了回傳型別，
// 在 Android 7.1／8 上會 NoSuchMethodError。其餘 Android 沒有的 API（java.nio.file、
// Process.isAlive…）由 app 模組的 lint（checkDependencies）把關。
plugins {
    id("org.jetbrains.kotlin.jvm")
}

java {
    sourceCompatibility = JavaVersion.VERSION_1_8
    targetCompatibility = JavaVersion.VERSION_1_8
}

kotlin {
    compilerOptions {
        jvmTarget.set(JvmTarget.JVM_1_8)
        freeCompilerArgs.add("-Xjdk-release=1.8")
    }
}

dependencies {
    // payload.bin 的 REPLACE_BZ／REPLACE_XZ 解壓（Java 標準庫只有 deflate/gzip）。
    implementation("org.apache.commons:commons-compress:1.26.2")
    implementation("org.tukaani:xz:1.10")
}
