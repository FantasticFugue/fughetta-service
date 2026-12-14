pluginManagement {
    repositories {
        mavenCentral()
        gradlePluginPortal()
    }
}

rootProject.name = "fughetta-compilers"

include("fughetta-jvm", "fughetta-kotlin", "fughetta-scala")
project(":fughetta-jvm").projectDir = file("host")
project(":fughetta-kotlin").projectDir = file("kotlin")
project(":fughetta-scala").projectDir = file("scala")
