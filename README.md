<img src="assets/icon.svg" width="64" height="64" alt="">

# AALC-Meow

Android app for AALC automation, running its privileged daemon as a Shizuku user service.

- **Display name**: `AALC-Meow`
- **Installed package (`applicationId`)**: `io.github.aalc.meow`
- **Java/Kotlin namespace**: `io.github.aalc.android.*` (unchanged, keeps JNI and AIDL symbols stable)

Launch from ADB:

```bash
adb shell am start -n io.github.aalc.meow/io.github.aalc.android.app.MainActivity
```

Created in [T3 Code](https://t3.codes).
