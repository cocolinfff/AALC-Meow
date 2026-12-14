# Windows + ADB Real-Device Debugging Playbook (for Subagents)

When debugging `AALC-Meow` (`io.github.aalc.meow`) on the connected USB Android 15 phone (`vivo V2338A`, `10CE1N08MF000CH`):

1. **ADB binary**: `C:/Users/16049/AppData/Local/Android/Sdk/platform-tools/adb.exe`
2. **Git-Bash / MSYS path mangling**: ALWAYS prefix bash commands with:
   ```bash
   export MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*'
   ```
   Otherwise `/sdcard/...` and `/data/local/tmp/...` get corrupted to `C:/Program Files/Git/...`.
3. **NEVER use `adb shell cat file.png > local.png`** — Windows CRLF conversion corrupts binary PNGs! Always use:
   ```bash
   "$ADB" shell screencap -p /sdcard/shot.png && "$ADB" pull /sdcard/shot.png local.png
   ```
4. **Read results from `logcat`, NOT by endlessly scrolling Compose UI**:
   - Use `"$ADB" logcat -c` before triggering an action, wait 2–5s, then read `"$ADB" logcat -d -s AalcDaemon:V AalcDisplay:V AalcInput:V AalcCapture:V aalc-core:V AndroidRuntime:E`.
   - Use `uiautomator dump /sdcard/ui.xml && "$ADB" pull /sdcard/ui.xml ui.xml` ONLY when you need button coordinates once.
5. **Memory check (shell UID 2000 daemon)**:
   ```bash
   "$ADB" shell 'p=$(pidof io.github.aalc.meow:daemon); dumpsys meminfo $p | grep -E "Native Heap|Dalvik Heap|TOTAL PSS|TOTAL RSS"'
   ```
6. **Avoid `adb push dir/ remote/dir` nesting**: if pushing a directory onto an existing remote directory, `rm -rf` the remote target first or push `dir/.` so adb doesn't nest `dir/dir`.
7. **Screen lock check before `adb install`**: if `dumpsys window | grep mDreamingLockscreen=true`, ask the coordinator/user to unlock the phone before installing.
8. **Launch the app**: the installed package is `io.github.aalc.meow`, while the application class keeps the `io.github.aalc.android.app` Java namespace:
   ```bash
   "$ADB" shell am start -n io.github.aalc.meow/io.github.aalc.android.app.MainActivity
   ```
