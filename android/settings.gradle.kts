git pull origin main
cat <<'EOF' > android/settings.gradle.kts
pluginManagement {
    repositories {
        google()
        maven { url = uri("https://maven-central.storage-download.googleapis.com/maven2") }
        mavenCentral()
        gradlePluginPortal()
    }
}
dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories {
        google()
        maven { url = uri("https://maven-central.storage-download.googleapis.com/maven2") }
        mavenCentral()
    }
}
rootProject.name = "AssassinsCreedRecomp"
include(":app")
EOF
git add android/settings.gradle.kts
git commit -m "ci: use Google Maven Central mirror to avoid HTTP 429 rate limits"
git push origin main