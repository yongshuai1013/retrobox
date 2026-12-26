// 在 x86_64 Linux 上跑 app 的核心邏輯（匯入韌體、開機、截圖、觸控），
// 用來在沒有手機時驗證。需要本機編出的 x86_64 qemu-arm 與 binderd。
plugins {
    id("org.jetbrains.kotlin.jvm")
    application
}

java {
    sourceCompatibility = JavaVersion.VERSION_17
    targetCompatibility = JavaVersion.VERSION_17
}

kotlin {
    compilerOptions { jvmTarget.set(org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17) }
}

dependencies {
    implementation(project(":core"))
}

application {
    mainClass.set("app.retrobox.desktop.MainKt")
}
