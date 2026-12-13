# Android

pomar builds for Android 10 (API 29) and later, on arm64 phones and x86-64 emulators:

```
pomar run file.pmr --target android-x64              # on the device or emulator adb reaches
pomar test . --target android-x64                    # the same, one run per test
pomar build file.pmr --target android-arm64          # a command-line program, for adb shell
pomar build app.pmr --target android-arm64 --shared  # libapp.so, an app's code
```

## What it needs

The NDK, for its clang and its C library (bionic): zig has no C library for Android. pomar takes
`$ANDROID_NDK_HOME`, else the newest NDK in the SDK's `ndk/` folder; the SDK is `$ANDROID_HOME`, else
`~/Android/Sdk` (`~/Library/Android/sdk` on a Mac), where Android Studio puts it. `pomar run` and
`pomar test` also need `adb` (the SDK's platform tools), on PATH or in the SDK.

Without Android Studio, Google's command-line tools install the rest. They need Java 17 or later:

```
mkdir -p ~/Android/Sdk/cmdline-tools
unzip commandlinetools-linux-*_latest.zip -d /tmp/ct      # from developer.android.com/studio, "Command line tools only"
mv /tmp/ct/cmdline-tools ~/Android/Sdk/cmdline-tools/latest
sdkmanager=~/Android/Sdk/cmdline-tools/latest/bin/sdkmanager
yes | $sdkmanager --licenses
$sdkmanager "platform-tools" "ndk;30.0.16248370"           # sdkmanager --list shows the versions
$sdkmanager "emulator" "system-images;android-36;google_apis;x86_64"   # for an emulator
```

An emulator for `pomar run` and `pomar test` (KVM makes it fast on Linux):

```
avdmanager create avd -n pomar -k "system-images;android-36;google_apis;x86_64"
~/Android/Sdk/emulator/emulator -avd pomar -no-window -no-audio &
```

An x86-64 machine runs x86-64 images only, so arm64 programs build here and run on a phone.

## How it differs from Linux

Android is a Linux to pomar, as to Go and zig: `build::LINUX` is true there and `build::ANDROID` too, and
a module's `_linux` files are taken unless an `_android` file replaces one (with its `_test` file) (`std/process_android.pmr`
names errno's address as bionic does). `#library(..., only = linux)` covers Android, and the linux name
is used there unless an `android = "..."` one is given. Bionic has threads in its C library: there is
no `-lpthread`. There is no `/tmp`: the temporary folder is `$TMPDIR`, else `/data/local/tmp`.

`pomar run` copies the program to `/data/local/tmp` and runs it there; `adb` carries stdout and stderr
apart, so their order between the two is lost. `ANDROID_SERIAL` picks the device when there are several.
The test suite runs the same way: `FLAGS="--target android-x64" RUN=rt/android/adb-run.sh test/run.sh`.

## An app: --shared

An Android app is Java (or NativeActivity) loading a library. `--shared` builds one, `libname.so` unless
`-o` names it, on Linux too. The library has no `main`: its one export is

```c
int pomar_main(int argc, char **argv);   /* runs the program's fn main, returns 0 */
```

which the loader calls on a thread it made, with a stack it sized: the runtime does not raise the stack
limit as a program does. The program's own symbols are hidden, and so is the runtime's; `#c_source`
files keep their visibility, so a C file can export `ANativeActivity_onCreate` or JNI functions. A
panic prints its call chain, read from the library's file, and ends the process. The runtime's fault
handler hands a fault it does not own back to the handler before it, Android's runtime among them.

What an app needs past that (the activity, its window and input, the APK and its signing) belongs to
your Android host / UI layer.
