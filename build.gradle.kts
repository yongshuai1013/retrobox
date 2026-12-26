plugins {
    id("com.android.application") version "8.13.2" apply false
    id("org.jetbrains.kotlin.android") version "2.2.21" apply false
    id("org.jetbrains.kotlin.jvm") version "2.2.21" apply false
}

// 建置輸出可放到較快的磁碟：RB_BUILD_DIR=/path gradle ...
System.getenv("RB_BUILD_DIR")?.let { base ->
    allprojects {
        layout.buildDirectory.set(File("$base/${project.name}"))
    }
}
