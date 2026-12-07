plugins {
    id("java")
    id("org.jetbrains.intellij") version "1.17.4"
}

group = "dev.kirn"
version = "0.1.0"

repositories { mavenCentral() }

intellij {
    version.set("2022.3.3")
    type.set("IC")
    plugins.set(listOf("com.intellij.java", "org.jetbrains.idea.devkit"))
}

tasks {
    patchPluginXml {
        sinceBuild.set("223")
        untilBuild.set(provider { null })
    }
    java { sourceCompatibility = JavaVersion.VERSION_17 }
}
