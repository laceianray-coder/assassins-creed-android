tasks.register("gitCommitAndPush") {
    doLast {
        exec {
            commandLine("git", "add", "android/settings.gradle.kts")
        }
        exec {
            commandLine("git", "commit", "-m", "ci: use Google Maven Central mirror to avoid HTTP 429 rate limits")
        }
        exec {
            commandLine("git", "push", "origin", "main")
        }
    }
}